// Claude Code: the `claude --print` stream-json driver with its control protocol, the in-process
// MCP server that serves host tools, the CLI account and the transcript files.

#include <algorithm>
#include <format>

#include "../engine/account.hpp"
#include "claude.hpp"
#include "loa/runtime/text.hpp"
#include "mapper.hpp"

namespace loa::harness::claude {

namespace json = runtime::json;
using json::Array;
using json::Object;
using kit::jx::str_at;

namespace {

constexpr std::string_view HOST_SERVER = "loa-host";
constexpr std::string_view EFFORTS[] = {"low", "medium", "high", "xhigh"};

std::string str(const Json* v) { return std::string(kit::jx::str_of(v).value_or("")); }

std::vector<std::string> command_args(const contracts::SessionConfig& config, const std::vector<std::string>& resume) {
    std::vector<std::string> args{"--print", "--output-format", "stream-json", "--verbose", "--input-format", "stream-json",
                                  "--forward-subagent-text", "--include-partial-messages", "--permission-prompt-tool", "stdio"};
    auto flag = [&](std::string key, std::string value) {
        args.push_back(std::move(key));
        args.push_back(std::move(value));
    };
    if (config.model) flag("--model", *config.model);
    if (config.effort) flag("--effort", *config.effort);
    if (config.mode == core::SessionMode::Plan) flag("--permission-mode", "plan");
    if (config.context && !config.context->empty()) flag("--append-system-prompt", *config.context);
    if (!config.disabled_tools.empty()) {
        std::string disabled;
        for (const auto& tool : config.disabled_tools) disabled += (disabled.empty() ? "" : ",") + tool;
        flag("--disallowedTools", std::move(disabled));
    }
    Object servers;
    for (const auto& server : config.mcp_servers) {
        if (auto* stdio = std::get_if<contracts::McpStdio>(&server.transport)) {
            Object env(stdio->env.begin(), stdio->env.end());
            servers.emplace_back(server.name, Object{{"args", Array(stdio->args.begin(), stdio->args.end())},
                                                     {"command", stdio->command}, {"env", std::move(env)}, {"type", "stdio"}});
        } else {
            const auto& http = std::get<contracts::McpHttp>(server.transport);
            servers.emplace_back(server.name, Object{{"headers", Object(http.headers.begin(), http.headers.end())},
                                                     {"type", "http"}, {"url", http.url}});
        }
    }
    if (!config.host_tools.empty())
        servers.emplace_back(std::string(HOST_SERVER), Object{{"name", std::string(HOST_SERVER)}, {"type", "sdk"}});
    if (!servers.empty()) {
        std::ranges::sort(servers, {}, &std::pair<std::string, Json>::first);
        flag("--mcp-config", json::dump(Object{{"mcpServers", std::move(servers)}}));
    }
    args.insert(args.end(), resume.begin(), resume.end());
    return args;
}

// The newest message/call uuid, where a fork resumes.
std::optional<std::string> fork_point(const core::Dom& dom) {
    std::optional<std::string> latest;
    core::NodeId last{};
    for (const auto& n : dom.iter()) {
        std::optional<std::string_view> id;
        if (n.kind == core::ElementKind::Message) id = n.str_attr(core::attr::ID);
        else if (n.kind == core::ElementKind::Call || n.kind == core::ElementKind::Result) id = n.str_attr(UUID_ATTR);
        if (id && (!latest || n.id > last)) last = n.id, latest = std::string(*id);
    }
    return latest;
}

Result<std::vector<std::string>> resume_args(const core::Dom& dom, bool fork) {
    auto id = dom.root() ? dom.root()->str_attr(core::attr::NATIVE_ID) : std::nullopt;
    if (!id) return kit::format("the session has no Claude Code session id");
    std::vector<std::string> args{"--resume=" + std::string(*id)};
    if (fork) {
        args.push_back("--fork-session");
        if (auto at = fork_point(dom)) args.push_back("--resume-session-at=" + *at);
    }
    return args;
}

// The SDK MCP server for host tools; notifications still get a result (the control protocol acks).
Json mcp_handle(const Engine& e, const Json& message) {
    const auto method = str(message.find("method"));
    const Json* params = message.find("params");
    const Json id = message.find("id") ? *message.find("id") : Json();
    auto result = [&](Json r) { return Json(Object{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(r)}}); };
    if (method == "initialize") {
        auto version = str_at(params, "protocolVersion");
        return result(Object{{"protocolVersion", std::string(version.value_or("2025-06-18"))},
                             {"capabilities", Object{{"tools", Object{{"listChanged", false}}}}},
                             {"serverInfo", Object{{"name", HOST_SERVER}, {"version", "0.1.0"}}}});
    }
    if (method == "ping" || method.starts_with("notifications/")) return result(Object{});
    if (method == "tools/list") {
        Array listed;
        for (const auto& tool : e.config().host_tools) {
            auto schema = json::parse(tool.input_schema);
            listed.emplace_back(Object{{"name", tool.name}, {"description", tool.description},
                                       {"inputSchema", schema && schema->is_object() ? std::move(*schema) : Json(Object{{"type", "object"}})}});
        }
        return result(Object{{"tools", std::move(listed)}});
    }
    if (method == "tools/call") {
        const Json* args = params ? params->find("arguments") : nullptr;
        auto out = kit::host_tool(e, str_at(params, "name").value_or(""), args ? json::dump(*args) : "{}");
        return result(Object{{"content", Array{Object{{"type", "text"}, {"text", out ? out->joined_text() : out.error().msg}}}},
                             {"isError", !out}});
    }
    return Object{{"jsonrpc", "2.0"}, {"id", id}, {"error", Object{{"code", -32601}, {"message", "method `" + method + "` not found"}}}};
}

struct State {
    std::optional<Mapper> mapper;
    std::optional<std::vector<contracts::HarnessModel>> models;
    std::uint64_t next = 1;
};

Result<Json> control(Engine& e, std::string_view subtype, Json request) { return e.request(subtype, std::move(request)); }

Framing framing() {
    Framing f;
    f.request = [](const Json& id, std::string_view method, Json params) {
        params.set("subtype", std::string(method));
        if (auto* object = params.as_object()) std::ranges::sort(*object, {}, &std::pair<std::string, Json>::first);
        return Json(Object{{"request", std::move(params)}, {"request_id", "loa_" + kit::id_key(id)}, {"type", "control_request"}});
    };
    f.response = [](const Json& msg) -> std::optional<std::pair<std::string, Result<Json>>> {
        if (str(msg.find("type")) != "control_response") return std::nullopt;
        const Json* response = msg.find("response");
        auto id = str_at(response, "request_id").value_or("");
        if (id.starts_with("loa_")) id.remove_prefix(4);
        if (str_at(response, "subtype") == "error") {
            auto error = str(response->find("error"));
            return std::pair{std::string(id), fail(Errc::rejected, error.empty() ? "control request failed" : error)};
        }
        const Json* value = response ? response->find("response") : nullptr;
        return std::pair{std::string(id), Result<Json>(value ? *value : Json())};
    };
    return f;
}

Result<> open(Engine& e, State& s, contracts::Mode mode, const core::Dom& dom) {
    if (mode == contracts::Mode::start) {
        LOA_BIND(m, Mapper::create(&e.sink(), e.config()));
        s.mapper.emplace(std::move(*m));
    } else {
        LOA_BIND(m, Mapper::attach(&e.sink(), dom));
        s.mapper.emplace(std::move(*m));
    }
    LOA_BIND(init, control(e, "initialize", Object{{"hooks", nullptr}}));
    if (const Json* list = init->find("models"); list && list->as_array()) {
        s.models.emplace();
        for (const auto& item : *list->as_array()) {
            auto id = str_at(&item, "value");
            if (!id) continue;
            contracts::HarnessModel model{std::string(*id), str(item.find("displayName")), "anthropic", {}};
            if (model.name.empty()) model.name = model.id;
            if (const Json* levels = item.find("supportedEffortLevels"); levels && levels->as_array())
                for (const auto& level : *levels->as_array())
                    if (level.as_string()) model.efforts.push_back(*level.as_string());
            s.models->push_back(std::move(model));
        }
    }
    return {};
}

Result<Json> prompt_content(const contracts::Prompt& prompt) {
    if (prompt.attachments.empty()) return Json(prompt.text);
    Array blocks{Object{{"type", "text"}, {"text", prompt.text}}};
    for (const auto& a : prompt.attachments) {
        std::string mime = a.mime.value_or(std::string(runtime::text::mime_of(a.path).value_or("")));
        if (mime.starts_with("image/") && mime != "image/svg+xml") {
            auto encoded = kit::read_base64(a.path);
            if (!encoded) return fail(Errc::io, "reading attachment " + a.path.string() + " failed");
            blocks.emplace_back(Object{{"type", "image"},
                                       {"source", Object{{"type", "base64"}, {"media_type", mime}, {"data", std::move(*encoded)}}}});
        } else {
            blocks.emplace_back(Object{{"type", "text"}, {"text", "Attached file: " + a.path.string()}});
        }
    }
    return Json(std::move(blocks));
}

Result<> prompt(Engine& e, State& s, const contracts::Prompt& p) {
    LOA_BIND(content, prompt_content(p));
    const auto id = runtime::text::uuid_v4();
    LOA_CHECK(s.mapper->open_turn(p.text, p.by, id));
    return e.write(Object{{"type", "user"}, {"message", Object{{"role", "user"}, {"content", std::move(*content)}}},
                          {"parent_tool_use_id", nullptr}, {"session_id", s.mapper->native_id().value_or("default")}, {"uuid", id}});
}

Result<> send(Engine& e, State& s, const contracts::Command& command) {
    return std::visit(
        [&](const auto& c) -> Result<> {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, contracts::Prompt>) return prompt(e, s, c);
            else if constexpr (std::is_same_v<T, contracts::Interrupt>) {
                if (!s.mapper->turn_open()) return {};
                LOA_CHECK(control(e, "interrupt", Object{}));
                return s.mapper->interrupt();
            } else if constexpr (std::is_same_v<T, contracts::Answer>) {
                LOA_BIND(reply, s.mapper->answer(c.decision, c));
                return *reply ? e.write(**reply) : Result<>{};
            } else if constexpr (std::is_same_v<T, contracts::SetModel>) {
                if (c.role) return kit::unsupported(HARNESS, "model roles");
                LOA_CHECK(control(e, "set_model", Object{{"model", c.model}}));
                return s.mapper->record_model(c.model);
            } else if constexpr (std::is_same_v<T, contracts::SetMode>) {
                LOA_CHECK(control(e, "set_permission_mode", Object{{"mode", c.mode == core::SessionMode::Plan ? "plan" : "default"}}));
                return s.mapper->record_mode(c.mode);
            } else if constexpr (std::is_same_v<T, contracts::Compact>) {
                return prompt(e, s, {c.instructions ? "/compact " + *c.instructions : "/compact", {}, ""});
            } else {
                return kit::unsupported(HARNESS, "this command");
            }
        },
        command);
}

void decode(Engine& e, State& s, Json frame) {
    auto out = s.mapper->handle(std::move(frame));
    if (!out || !*out) return;
    if (auto* write = std::get_if<Write>(&**out)) {
        (void)e.write(write->value);
    } else if (auto* call = std::get_if<Mcp>(&**out)) {
        e.spawn([&e, request = std::move(*call)] {
            Json reply = request.server == HOST_SERVER
                             ? mcp_handle(e, request.message)
                             : Json(Object{{"jsonrpc", "2.0"}, {"id", request.message.find("id") ? *request.message.find("id") : Json()},
                                           {"error", Object{{"code", -32601}, {"message", "server `" + request.server + "` not found"}}}});
            (void)e.write(control_response(request.request_id, Json(Object{{"mcp_response", std::move(reply)}})));
        });
    }
}

Dialect dialect() {
    auto s = std::make_shared<State>();
    Dialect d;
    d.launch = [](const contracts::SessionConfig& config, contracts::Mode mode, const core::Dom& dom) -> Result<contracts::Launch> {
        std::vector<std::string> resume;
        if (mode != contracts::Mode::start) {
            LOA_BIND(args, resume_args(dom, mode == contracts::Mode::fork));
            resume = std::move(*args);
        }
        runtime::ProcSpec proc{.program = config.executable.value_or("claude"), .args = command_args(config, resume), .cwd = config.cwd};
        for (const auto& [k, v] : config.env)
            if (k != "CLAUDECODE") proc.env.emplace_back(k, v);
        proc.env_remove.push_back("CLAUDECODE"); // a nested Claude Code shell must not leak its marker
        return contracts::Launch{std::move(proc), contracts::Wire::json_lines};
    };
    d.open = [s](Engine& e, contracts::Mode mode, const core::Dom& dom) { return open(e, *s, mode, dom); };
    d.send = [s](Engine& e, const contracts::Command& c) { return send(e, *s, c); };
    d.decode = [s](Engine& e, Json frame) { decode(e, *s, std::move(frame)); };
    d.closed = [s](Engine&, const Error&) {
        if (s->mapper) (void)s->mapper->exited();
    };
    d.stop = [s](Engine&) {
        if (s->mapper) (void)s->mapper->interrupt();
    };
    d.state = [s] { return s->mapper ? s->mapper->state() : contracts::SessionState::Idle; };
    d.models = [s](Engine&) -> Result<std::vector<contracts::HarnessModel>> {
        if (s->models) return *s->models;
        return kit::unsupported(HARNESS, "listing models with this claude version");
    };
    d.framing = framing();
    d.caps = {.set_model = true, .set_mode = true, .compact = true, .subagents = false, .list_models = true, .fork = true,
              .plan_mode = true, .host_tools = true, .mcp_servers = true};
    return d;
}

contracts::SignInState parse_auth_status(const runtime::ProcOutput& out) {
    using K = contracts::SignInMethod::Kind;
    static constexpr std::pair<std::string_view, K> methods[]{{"claude.ai", K::Subscription}, {"api_key", K::ApiKey},
                                                              {"api_key_helper", K::ApiKeyHelper}, {"oauth_token", K::OAuthToken},
                                                              {"third_party", K::ThirdParty}};
    if (out.status.code == 1) return contracts::SignedOut{};
    if (!out.status.ok()) return contracts::SignInUnknown{"claude auth status " + out.status.to_string()};
    auto status = json::parse(out.out);
    if (!status || !status->is_object()) return contracts::SignInUnknown{"claude auth status printed unexpected output"};
    if (const Json* in = status->find("loggedIn"); in && in->as_bool() && !*in->as_bool()) return contracts::SignedOut{};
    const auto method = str_at(&*status, "authMethod");
    if (method == "none") return contracts::SignedOut{};
    contracts::SignInMethod parsed;
    auto known = std::ranges::find_if(methods, [&](const auto& m) { return method == m.first; });
    const bool safe = method && method->size() <= 32 && std::ranges::all_of(*method, [](unsigned char c) {
        return std::isalnum(c) || c == '.' || c == '_' || c == '-';
    });
    if (known != std::end(methods)) parsed.kind = known->second;
    else parsed.other = safe && !method->empty() ? std::string(*method) : "unknown";
    return contracts::SignedIn{std::move(parsed)};
}

contracts::AccountOps account_ops(std::optional<std::filesystem::path> exe) {
    const std::filesystem::path program = exe.value_or("claude");
    const auto settings = kit::config_dir("CLAUDE_CONFIG_DIR", ".claude") / "settings.json";
    using account::JsonDoc;
    contracts::AccountOps ops;
    ops.status = [program]() -> contracts::SignInState {
        auto out = account::run_cli(program, {"auth", "status"});
        if (!out) return contracts::SignInUnknown{std::format("cannot run {}: {}", program.string(), out.error().msg)};
        return parse_auth_status(*out);
    };
    ops.login = [program](contracts::LoginKind kind, contracts::LoginChannel& channel) {
        static constexpr account::CliLoginArgs table[] = {{contracts::LoginKind::Browser, "auth login"},
                                                          {contracts::LoginKind::Console, "auth login --console"},
                                                          {contracts::LoginKind::Sso, "auth login --sso"}};
        return account::cli_login(program, table, kind, "Claude Code has no device code login", channel);
    };
    ops.logout = [program]() -> Result<> {
        LOA_BIND(out, account::run_cli(program, {"auth", "logout"}));
        if (!out->status.ok()) return fail(Errc::io, "claude auth logout " + out->status.to_string());
        return {};
    };
    ops.efforts = EFFORTS;
    ops.config_path = [settings] { return std::optional(settings); };
    ops.read_model = [settings]() -> Result<contracts::ModelSettings> {
        LOA_BIND(text, account::read_text(settings));
        LOA_BIND(doc, JsonDoc::parse(*text, settings.string()));
        contracts::ModelSettings out{doc->get({"model"}), doc->get({"effortLevel"})};
        if (out.model == "default") out.model.reset();
        if (out.effort && std::ranges::find(EFFORTS, *out.effort) == std::end(EFFORTS)) out.effort.reset();
        return out;
    };
    ops.write_model = [settings](const contracts::ModelSettings& m) -> Result<> {
        auto model = m.model == "default" ? std::nullopt : m.model;
        if (model) LOA_CHECK(account::validate_model_name("model", *model));
        if (m.effort && std::ranges::find(EFFORTS, *m.effort) == std::end(EFFORTS))
            return fail(Errc::invalid_argument, std::format("effortLevel: \"{}\" is not one of low, medium, high, xhigh", *m.effort));
        return account::edit_path<JsonDoc>(settings, [&](JsonDoc& doc) -> Result<> {
            LOA_CHECK(doc.set({"model"}, model ? std::optional<std::string_view>(*model) : std::nullopt));
            return doc.set({"effortLevel"}, m.effort ? std::optional<std::string_view>(*m.effort) : std::nullopt);
        });
    };
    ops.availability = [program] { return contracts::Availability::probe(program); };
    return ops;
}

std::vector<contracts::NativeSession> discover(const std::filesystem::path& home) {
    std::vector<contracts::NativeSession> out;
    for (auto& path : kit::walk(home / ".claude/projects", 1, [](std::string_view n) { return n.ends_with(".jsonl"); })) {
        auto project = kit::parent_name(path);
        if (auto s = kit::native_at(HARNESS, std::move(path), std::move(project), std::nullopt)) out.push_back(std::move(*s));
    }
    return out;
}

} // namespace

Harness claude_row() {
    static constexpr contracts::HarnessMeta meta{HARNESS, "Claude Code", "harness.claude", "claude (from PATH)", {}};
    return {meta, dialect, account_ops, contracts::NativeOps{discover, native::import, native::export_}};
}

} // namespace loa::harness::claude
