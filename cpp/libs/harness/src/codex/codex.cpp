// Codex: `codex app-server` over JSON-RPC (without the `jsonrpc` member), the CLI account and
// rollout files.

#include <fstream>

#include "../engine/account.hpp"
#include "codex.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/text.hpp"
#include "mapper.hpp"

namespace loa::harness::codex {

namespace json = runtime::json;
using json::Array;
using json::Object;
using kit::jx::str_at;

namespace {

constexpr std::string_view EFFORTS[] = {"none", "minimal", "low", "medium", "high", "xhigh"};

std::string toml_table(const std::map<std::string, std::string>& entries) {
    std::string out = "{";
    for (const auto& [key, value] : entries) {
        if (out.size() > 1) out += ',';
        out += json::dump(Json(key)) + '=' + json::dump(Json(value));
    }
    return out + '}';
}

// `-c mcp_servers.<name>.…` overrides for the session's MCP servers.
std::vector<std::string> mcp_overrides(const contracts::SessionConfig& config) {
    std::vector<std::string> out;
    auto add = [&](std::string value) {
        out.emplace_back("-c");
        out.emplace_back(std::move(value));
    };
    for (const auto& server : config.mcp_servers) {
        std::string name = server.name;
        for (char& c : name)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') c = '_';
        const std::string key = "mcp_servers." + name;
        if (const auto* stdio = std::get_if<contracts::McpStdio>(&server.transport)) {
            add(key + ".command=" + json::dump(Json(stdio->command)));
            Array args(stdio->args.begin(), stdio->args.end());
            add(key + ".args=" + json::dump(Json(std::move(args))));
            if (!stdio->env.empty()) add(key + ".env=" + toml_table(stdio->env));
        } else if (const auto* http = std::get_if<contracts::McpHttp>(&server.transport)) {
            add(key + ".url=" + json::dump(Json(http->url)));
            if (!http->headers.empty()) add(key + ".http_headers=" + toml_table(http->headers));
        }
    }
    return out;
}

Json turn_input(const contracts::Prompt& prompt) {
    auto text = [](std::string value) -> Json { return Object{{"type", "text"}, {"text", std::move(value)}, {"text_elements", Array{}}}; };
    Array input{text(prompt.text)};
    for (const auto& a : prompt.attachments) {
        const auto mime = a.mime ? std::optional<std::string_view>(*a.mime) : runtime::text::mime_of(a.path);
        if (mime && mime->starts_with("image/")) input.emplace_back(Object{{"type", "localImage"}, {"path", a.path.string()}});
        else input.push_back(text("Attached file: " + a.path.string()));
    }
    return input;
}

Json tool_result(Result<contracts::ToolOutput> r) {
    const bool ok = r.has_value();
    std::string text = ok ? r->joined_text() : r.error().msg;
    return Object{{"contentItems", Array{Object{{"type", "inputText"}, {"text", std::move(text)}}}}, {"success", ok}};
}

std::optional<contracts::HarnessModel> listed_model(const Json& entry) {
    if (const auto* hidden = entry.find("hidden"); hidden && hidden->as_bool() && *hidden->as_bool()) return std::nullopt;
    auto id = str_at(&entry, "model");
    if (!id) id = str_at(&entry, "id");
    if (!id) return std::nullopt;
    contracts::HarnessModel model{std::string(*id), std::string(str_at(&entry, "displayName").value_or(*id)), "openai", {}};
    if (const auto* levels = entry.find("supportedReasoningEfforts"); levels && levels->as_array())
        for (const auto& level : *levels->as_array()) {
            const auto* effort = level.find("reasoningEffort");
            if (const auto* name = (effort ? effort : &level)->as_string()) model.efforts.push_back(*name);
        }
    return model;
}

struct State {
    std::optional<Mapper> mapper;
    std::string thread;
    std::optional<std::string> model, effort;
    std::optional<core::SessionMode> mode;
};

// Sends a reply the mapper produced; host tool calls run on their own thread.
void dispatch(Engine& e, Reply reply) {
    if (reply.kind == Reply::Kind::HostTool) {
        e.spawn([&e, reply = std::move(reply)] { (void)e.respond(reply.id, tool_result(kit::host_tool(e, reply.tool, reply.arguments))); });
        return;
    }
    Json frame = Object{{"id", reply.id}};
    if (reply.kind == Reply::Kind::Result) frame.set("result", std::move(reply.result));
    else frame.set("error", Object{{"code", reply.code}, {"message", reply.message}});
    if (auto ok = e.write(frame); !ok) runtime::log::warn("codex", "couldn't answer a request: " + ok.error().msg);
}

Json open_params(const contracts::SessionConfig& config, contracts::Mode mode, const core::Dom& dom, std::string& method) {
    Json params = Object{{"cwd", config.cwd.string()}};
    if (config.model) params.set("model", *config.model);
    if (config.context) params.set("developerInstructions", *config.context);
    if (mode == contracts::Mode::start) {
        method = "thread/start";
        params.set("approvalPolicy", "on-request");
        params.set("sandbox", "workspace-write");
        Array tools;
        for (const auto& tool : config.host_tools) {
            auto schema = json::parse(tool.input_schema);
            tools.emplace_back(Object{{"type", "function"}, {"name", tool.name}, {"description", tool.description},
                                      {"inputSchema", schema ? std::move(*schema) : Json(Object{{"type", "object"}})}});
        }
        if (!tools.empty()) params.set("dynamicTools", std::move(tools));
        return params;
    }
    method = mode == contracts::Mode::resume ? "thread/resume" : "thread/fork";
    params.set("threadId", std::string(dom.root()->str_attr(core::attr::NATIVE_ID).value_or("")));
    params.set("excludeTurns", true);
    if (mode == contracts::Mode::fork) {
        std::optional<std::string> last;
        for (const auto* turn : dom.children_of_kind(dom.root()->id, core::ElementKind::Turn))
            if (auto id = turn->str_attr(core::attr::ID)) last = std::string(*id);
        if (last) params.set("lastTurnId", *last);
    }
    return params;
}

Result<> open(Engine& e, State& s, contracts::Mode mode, const core::Dom& dom) {
    const auto& config = e.config();
    if (mode != contracts::Mode::start && !(dom.root() && dom.root()->str_attr(core::attr::NATIVE_ID)))
        return kit::format("the session has no Codex thread id (`native_id`)");
    Json client = Object{{"clientInfo", Object{{"name", "loa"}, {"title", "loa"}, {"version", "1"}}},
                         {"capabilities", Object{{"experimentalApi", true}}}};
    LOA_CHECK(e.request("initialize", std::move(client)));
    LOA_CHECK(e.notify("initialized", Json()));
    std::string method;
    auto params = open_params(config, mode, dom, method);
    LOA_BIND(opened, e.request(method, std::move(params)));
    const auto* thread = opened->find("thread");
    auto id = str_at(thread, "id");
    if (!id) return kit::protocol(method + " returned no thread id");
    s.thread = std::string(*id);
    const auto w = e.writer();
    if (mode == contracts::Mode::start) {
        LOA_BIND(m, Mapper::start(config, s.thread, str_at(&*opened, "model"), w));
        s.mapper.emplace(std::move(*m));
    } else {
        if (mode == contracts::Mode::fork) LOA_CHECK(w.set(dom.root()->id, core::attr::NATIVE_ID, s.thread));
        LOA_BIND(m, Mapper::attach(dom, w));
        s.mapper.emplace(std::move(*m));
    }
    if (auto model = s.mapper->model()) s.model = std::string(*model);
    s.effort = config.effort;
    s.mode = config.mode;
    return {};
}

Result<> prompt(Engine& e, State& s, const contracts::Prompt& p) {
    const auto w = e.writer();
    LOA_CHECK(s.mapper->begin_turn(p, w));
    Json params = Object{{"threadId", s.thread}, {"input", turn_input(p)}};
    if (s.model) params.set("model", *s.model);
    if (s.effort) params.set("effort", *s.effort);
    if (s.mode && s.model)
        params.set("collaborationMode",
                   Object{{"mode", *s.mode == core::SessionMode::Plan ? "plan" : "default"},
                          {"settings", Object{{"model", *s.model}, {"reasoning_effort", s.effort ? Json(*s.effort) : Json()},
                                              {"developer_instructions", Json()}}}});
    auto out = e.request("turn/start", std::move(params));
    if (!out) {
        LOA_CHECK(s.mapper->turn_rejected(out.error().msg, w));
        return std::unexpected(out.error());
    }
    if (auto id = str_at(out->find("turn"), "id")) return s.mapper->turn_accepted(*id, w);
    return {};
}

Result<> send(Engine& e, State& s, const contracts::Command& command) {
    const auto w = e.writer();
    return std::visit(
        [&](const auto& c) -> Result<> {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, contracts::Prompt>) return prompt(e, s, c);
            else if constexpr (std::is_same_v<T, contracts::Interrupt>) {
                auto turn = s.mapper->turn_id();
                if (!turn) return {};
                return e.request("turn/interrupt", Object{{"threadId", s.thread}, {"turnId", std::string(*turn)}}).transform([](auto&&) {});
            } else if constexpr (std::is_same_v<T, contracts::Answer>) {
                LOA_BIND(reply, s.mapper->answer(c.decision, c, w));
                if (*reply) dispatch(e, std::move(**reply));
                return {};
            } else if constexpr (std::is_same_v<T, contracts::SetModel>) {
                if (c.role) return kit::unsupported(HARNESS, "model roles");
                s.model = c.model;
                return s.mapper->set_model(c.model, w);
            } else if constexpr (std::is_same_v<T, contracts::SetMode>) {
                s.mode = c.mode;
                return s.mapper->set_mode(c.mode, w);
            } else if constexpr (std::is_same_v<T, contracts::SetEffort>) {
                s.effort = c.effort;
                return s.mapper->set_effort(c.effort, w);
            } else if constexpr (std::is_same_v<T, contracts::Compact>) {
                if (c.instructions) return kit::unsupported(HARNESS, "compaction instructions");
                return e.request("thread/compact/start", Object{{"threadId", s.thread}}).transform([](auto&&) {});
            } else {
                return kit::unsupported(HARNESS, "messaging subagents");
            }
        },
        command);
}

void decode(Engine& e, State& s, Json frame) {
    if (!s.mapper) return;
    std::optional<Json> id;
    if (const Json* found = frame.find("id"); found && !found->is_null()) id = *found;
    const auto method = std::string(str_at(&frame, "method").value_or(""));
    const Json* params = frame.find("params");
    auto reply = s.mapper->handle(id, method, params ? *params : Json(), e.writer());
    if (!reply && id) {
        Reply error{Reply::Kind::Error, *id};
        error.code = -32602;
        error.message = reply.error().msg;
        dispatch(e, std::move(error));
    } else if (!reply) {
        runtime::log::warn("codex", "couldn't record an event: " + reply.error().msg);
    } else if (*reply) {
        dispatch(e, std::move(**reply));
    }
}

Result<std::vector<contracts::HarnessModel>> models(Engine& e) {
    std::vector<contracts::HarnessModel> out;
    std::optional<std::string> cursor;
    for (;;) {
        LOA_BIND(page, e.request("model/list", cursor ? Json(Object{{"cursor", *cursor}}) : Json(Object{})));
        const auto* data = page->find("data");
        if (!data || !data->as_array()) return kit::protocol("model/list returned no data");
        for (const auto& entry : *data->as_array())
            if (auto model = listed_model(entry)) out.push_back(std::move(*model));
        auto next = str_at(&*page, "nextCursor");
        if (!next || cursor == *next) return out;
        cursor = std::string(*next);
    }
}

Dialect dialect() {
    auto s = std::make_shared<State>();
    Dialect d;
    d.launch = [](const contracts::SessionConfig& config, contracts::Mode, const core::Dom&) -> Result<contracts::Launch> {
        auto args = mcp_overrides(config);
        for (const char* a : {"app-server", "--listen", "stdio://"}) args.emplace_back(a);
        return contracts::Launch{{.program = config.executable.value_or("codex"), .args = std::move(args),
                                  .env = {config.env.begin(), config.env.end()}, .cwd = config.cwd},
                                 contracts::Wire::json_rpc};
    };
    d.open = [s](Engine& e, contracts::Mode mode, const core::Dom& dom) { return open(e, *s, mode, dom); };
    d.send = [s](Engine& e, const contracts::Command& c) { return send(e, *s, c); };
    d.decode = [s](Engine& e, Json frame) { decode(e, *s, std::move(frame)); };
    d.closed = [s](Engine& e, const Error&) {
        if (s->mapper) (void)s->mapper->process_exited("codex exited", e.writer());
    };
    d.state = [s] { return s->mapper ? s->mapper->state() : contracts::SessionState::Idle; };
    d.models = [](Engine& e) { return models(e); };
    d.framing.jsonrpc_header = false;
    d.caps = {.set_model = true, .set_mode = true, .set_effort = true, .compact = true, .subagents = false,
              .list_models = true, .fork = true, .plan_mode = true, .host_tools = true, .mcp_servers = true};
    return d;
}

contracts::SignInState sign_in(const std::filesystem::path& program) {
    auto out = account::run_cli(program, {"login", "status"});
    if (!out) return contracts::SignInUnknown{"codex login status could not run"};
    if (out->status.code == 1) return contracts::SignedOut{};
    if (!out->status.ok()) return contracts::SignInUnknown{"codex login status did not complete successfully"};
    std::string text = out->out;
    std::ranges::transform(text, text.begin(), [](unsigned char c) { return std::tolower(c); });
    contracts::SignInMethod method;
    if (text.find("chatgpt") != std::string::npos) method.kind = contracts::SignInMethod::Kind::Subscription;
    else if (text.find("api key") != std::string::npos) method.kind = contracts::SignInMethod::Kind::ApiKey;
    else method.other = "unknown";
    return contracts::SignedIn{std::move(method)};
}

contracts::AccountOps account_ops(std::optional<std::filesystem::path> exe) {
    const std::filesystem::path program = exe.value_or("codex");
    const auto config = kit::config_dir("CODEX_HOME", ".codex") / "config.toml";
    using account::TomlDoc;
    contracts::AccountOps ops;
    ops.status = [program] { return sign_in(program); };
    ops.login = [program](contracts::LoginKind kind, contracts::LoginChannel& channel) {
        static constexpr account::CliLoginArgs table[] = {{contracts::LoginKind::Browser, "login"},
                                                          {contracts::LoginKind::DeviceCode, "login --device-auth"}};
        return account::cli_login(program, table, kind, "Codex supports browser and device-code login", channel);
    };
    ops.logout = [program]() -> Result<> {
        LOA_BIND(out, account::run_cli(program, {"logout"}));
        if (!out->status.ok()) return fail(Errc::io, "codex logout " + out->status.to_string());
        return {};
    };
    ops.efforts = EFFORTS;
    ops.config_path = [config] { return std::optional(config); };
    ops.read_model = [config]() -> Result<contracts::ModelSettings> {
        LOA_BIND(text, account::read_text(config));
        LOA_BIND(doc, TomlDoc::parse(*text, config.string()));
        auto effort = doc->get({"model_reasoning_effort"});
        if (effort && std::ranges::find(EFFORTS, *effort) == std::end(EFFORTS)) effort.reset();
        return contracts::ModelSettings{doc->get({"model"}), effort};
    };
    ops.write_model = [config](const contracts::ModelSettings& m) -> Result<> {
        if (m.model) LOA_CHECK(account::validate_model_name("model", *m.model));
        if (m.effort && std::ranges::find(EFFORTS, *m.effort) == std::end(EFFORTS))
            return fail(Errc::invalid_argument, "model_reasoning_effort: unknown effort");
        return account::edit_path<TomlDoc>(config, [&](TomlDoc& doc) -> Result<> {
            LOA_CHECK(doc.set({"model"}, m.model ? std::optional<std::string_view>(*m.model) : std::nullopt));
            return doc.set({"model_reasoning_effort"}, m.effort ? std::optional<std::string_view>(*m.effort) : std::nullopt);
        });
    };
    ops.availability = [program] { return contracts::Availability::probe(program); };
    return ops;
}

std::vector<contracts::NativeSession> discover(const std::filesystem::path& home) {
    const char* env = std::getenv("CODEX_HOME");
    const std::filesystem::path root = env && *env ? std::filesystem::path(env) : home / ".codex";
    std::vector<contracts::NativeSession> out;
    for (auto& path : kit::walk(root / "sessions", 3, [](std::string_view n) { return n.starts_with("rollout-") && n.ends_with(".jsonl"); }))
        if (auto s = kit::native_at(HARNESS, std::move(path), std::nullopt, std::nullopt)) out.push_back(std::move(*s));
    return out;
}

} // namespace

Harness codex_row() {
    static constexpr contracts::HarnessMeta meta{HARNESS, "Codex", "harness.codex", "codex (from PATH)", {}};
    contracts::NativeOps native;
    native.list = discover;
    native.import = [](const std::filesystem::path& file, core::PatchSink& sink) -> Result<> {
        std::ifstream in(file, std::ios::binary);
        if (!in) return fail(Errc::io, "couldn't open Codex rollout: " + file.string());
        return rollout::import(in, sink, "");
    };
    native.export_ = [](const core::Dom& dom, const std::filesystem::path& out) -> Result<> {
        std::ofstream file(out, std::ios::binary | std::ios::trunc);
        if (!file) return fail(Errc::io, "couldn't create Codex rollout: " + out.string());
        LOA_CHECK(rollout::export_(dom, file));
        if (!file.flush()) return fail(Errc::io, "couldn't write Codex rollout: " + out.string());
        return {};
    };
    return {meta, dialect, account_ops, native};
}

} // namespace loa::harness::codex
