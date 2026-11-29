// ACP: any agent speaking the Agent Client Protocol v1 (JSON-RPC 2.0 over stdio), one process per
// session. Permission requests become approval decisions; `fs/*` and `terminal/*` requests are
// served by `Host` inside the session cwd. Catalog rows pick the agent (opencode, gemini).

#include <format>

#include "host.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/log.hpp"
#include "mapper.hpp"

namespace loa::harness::acp {

namespace json = runtime::json;
using json::Array;
using json::Object;

namespace {

constexpr std::string_view HARNESS = "acp", LOG = "loa::harness::acp";
constexpr std::int64_t PROTOCOL_VERSION = 1;

struct Agent {
    std::string_view name;
    std::vector<std::string> args;
};
const Agent AGENTS[] = {{"opencode", {"acp"}}, {"gemini", {"--experimental-acp"}}};

// `exe` (with a known agent's arguments when its stem matches), else the first known agent on PATH.
std::pair<std::filesystem::path, std::vector<std::string>> agent_launch(const std::optional<std::filesystem::path>& exe) {
    if (exe) {
        for (const auto& a : AGENTS)
            if (exe->stem() == a.name) return {*exe, a.args};
        return {*exe, {}};
    }
    for (const auto& a : AGENTS)
        if (auto found = runtime::exec::which(std::filesystem::path(a.name))) return {*found, a.args};
    return {std::filesystem::path(AGENTS[0].name), AGENTS[0].args};
}

std::string file_uri(const std::filesystem::path& path) {
    std::string uri = "file://";
    for (const char c : path.native()) {
        const auto b = static_cast<unsigned char>(c);
        if (std::isalnum(b) || std::string_view("-._~/").contains(c)) uri.push_back(c);
        else uri += std::format("%{:02X}", b);
    }
    return uri;
}

Array prompt_blocks(const contracts::Prompt& prompt) {
    Array blocks{Object{{"type", "text"}, {"text", prompt.text}}};
    for (const auto& a : prompt.attachments) {
        const auto file = a.path.filename();
        Object block{{"type", "resource_link"}, {"name", file.empty() ? a.path.string() : file.string()}, {"uri", file_uri(a.path)}};
        if (a.mime) block.emplace_back("mimeType", *a.mime);
        blocks.emplace_back(std::move(block));
    }
    return blocks;
}

// MCP servers in ACP's shape; HTTP needs the agent's `mcpCapabilities.http`.
Result<Array> mcp_servers(const contracts::SessionConfig& config, bool http) {
    auto pairs = [](const std::map<std::string, std::string>& map) {
        Array out;
        for (const auto& [name, value] : map) out.emplace_back(Object{{"name", name}, {"value", value}});
        return out;
    };
    Array out;
    for (const auto& server : config.mcp_servers) {
        if (const auto* stdio = std::get_if<contracts::McpStdio>(&server.transport))
            out.emplace_back(Object{{"name", server.name}, {"command", stdio->command},
                                    {"args", Array(stdio->args.begin(), stdio->args.end())}, {"env", pairs(stdio->env)}});
        else if (http) {
            const auto& h = std::get<contracts::McpHttp>(server.transport);
            out.emplace_back(Object{{"type", "http"}, {"name", server.name}, {"url", h.url}, {"headers", pairs(h.headers)}});
        } else {
            return kit::unsupported(HARNESS, "HTTP MCP servers");
        }
    }
    return out;
}

struct State {
    std::optional<AcpMapper> mapper;
    std::shared_ptr<Host> host;
    std::string session_id;
    std::vector<std::string> modes;
    std::optional<std::string> initial_mode;
    std::optional<std::vector<contracts::HarnessModel>> models;
    std::uint64_t next = 1;
};

Result<> reply(Engine& e, State& s, Reply r) {
    if (auto* respond = std::get_if<reply::Respond>(&r)) return e.respond(respond->id, std::move(respond->result));
    if (auto* reject = std::get_if<reply::Reject>(&r))
        return e.write(Object{{"jsonrpc", "2.0"}, {"id", reject->id}, {"error", Object{{"code", -32602}, {"message", reject->message}}}});
    return e.notify("session/cancel", Object{{"sessionId", s.session_id}});
}

Result<> feed(Engine& e, State& s, Input in) {
    LOA_BIND(replies, s.mapper->apply(std::move(in), e.writer()));
    for (auto& r : *replies) LOA_CHECK(reply(e, s, std::move(r)));
    return {};
}

void report(const Result<>& r) {
    if (!r) runtime::log::error(LOG, "ACP event handling failed: " + r.error().msg);
}

Result<> switch_to(Engine& e, State& s, std::string_view method, std::string_view key, const std::string& value) {
    LOA_CHECK(e.request(method, Object{{"sessionId", s.session_id}, {std::string(key), value}}));
    return key == "modeId" ? s.mapper->mode_changed(e.writer(), value) : s.mapper->model_changed(e.writer(), value);
}

std::optional<std::string> mode_id(const State& s, core::SessionMode mode) {
    auto has = [&](std::string_view id) { return std::ranges::find(s.modes, id) != s.modes.end(); };
    if (mode == core::SessionMode::Plan) return has("plan") ? std::optional<std::string>("plan") : std::nullopt;
    if (has("default")) return "default";
    if (s.initial_mode && *s.initial_mode != "plan") return s.initial_mode;
    for (const auto& m : s.modes)
        if (m != "plan") return m;
    return std::nullopt;
}

// The models and modes of a `session/new` or `session/load` response.
Result<> adopt(Engine& e, State& s, const Json& opened) {
    const auto& config = e.config();
    const Json* models = opened.find("models");
    const Json* modes = opened.find("modes");
    auto current_model = models ? kit::jx::opt(*models, "/currentModelId") : std::nullopt;
    auto current_mode = modes ? kit::jx::opt(*modes, "/currentModeId") : std::nullopt;
    if ((models && !models->is_null() && !current_model) || (modes && !modes->is_null() && !current_mode))
        return kit::protocol("malformed response: models or modes without a current id");
    if (current_model) {
        s.models.emplace();
        for (const Json& m : kit::jx::items(*models, "/availableModels")) {
            auto id = kit::jx::opt(m, "/modelId");
            if (!id) return kit::protocol("malformed response: a model without modelId");
            auto name = kit::jx::str_or(m, "/name");
            s.models->push_back({*id, name.empty() ? *id : name, std::string(HARNESS), {}});
        }
        const bool wanted = config.model && *config.model != *current_model;
        if (wanted && std::ranges::none_of(*s.models, [&](const auto& m) { return m.id == *config.model; }))
            return kit::protocol(std::format("the agent doesn't offer model {}", *config.model));
        if (wanted) LOA_CHECK(switch_to(e, s, "session/set_model", "modelId", *config.model));
        else LOA_CHECK(s.mapper->model_changed(e.writer(), *current_model));
    }
    if (!current_mode) return {};
    s.modes.clear();
    for (const Json& m : kit::jx::items(*modes, "/availableModes"))
        if (auto id = kit::jx::opt(m, "/id")) s.modes.push_back(std::move(*id));
        else return kit::protocol("malformed response: a mode without id");
    s.initial_mode = current_mode;
    LOA_CHECK(s.mapper->mode_changed(e.writer(), *current_mode));
    if (!config.mode) return {};
    auto target = mode_id(s, *config.mode);
    if (!target) return kit::unsupported(HARNESS, "the configured mode");
    if (*target != *current_mode) return switch_to(e, s, "session/set_mode", "modeId", *target);
    return {};
}

Result<> open(Engine& e, State& s, contracts::Mode mode, const core::Dom& dom) {
    const auto& config = e.config();
    if (mode == contracts::Mode::fork) return kit::unsupported(HARNESS, "fork");
    LOA_BIND(host, Host::create(config.cwd));
    s.host = std::move(*host);
    std::optional<std::string> native;
    if (mode == contracts::Mode::start) {
        LOA_BIND(root, kit::insert_root(e.writer(), HARNESS, config));
        s.mapper.emplace(*root, config.model);
    } else {
        auto id = dom.root() ? dom.root()->str_attr(core::attr::NATIVE_ID) : std::nullopt;
        if (!id) return kit::format("the session has no native_id");
        native = std::string(*id);
        auto model = config.model;
        if (auto m = dom.root()->str_attr(core::attr::MODEL); !model && m) model = std::string(*m);
        s.mapper.emplace(dom.root()->id, std::move(model));
        s.mapper->adopt(dom);
    }
    LOA_BIND(raw, e.request("initialize", Object{{"protocolVersion", PROTOCOL_VERSION},
                                                 {"clientCapabilities", Object{{"fs", Object{{"readTextFile", true}, {"writeTextFile", true}}},
                                                                               {"terminal", true}}},
                                                 {"clientInfo", Object{{"name", "loa"}, {"version", "0.1.0"}}}}));
    const Json* version = raw->find("protocolVersion");
    if (!version || !version->as_u64()) return kit::protocol("malformed response: no protocolVersion");
    if (*version->as_u64() != PROTOCOL_VERSION)
        return fail(Errc::unsupported, std::format("the agent speaks ACP version {}, this client speaks {}", *version->as_u64(), PROTOCOL_VERSION));
    if (auto name = kit::jx::opt(*raw, "/agentInfo/name")) {
        auto version_text = kit::jx::opt(*raw, "/agentInfo/version");
        LOA_CHECK(e.writer().set(s.mapper->root(), X_AGENT, version_text ? *name + " " + *version_text : *name));
    }
    if (native && !kit::jx::flag(*raw, "/agentCapabilities/loadSession")) return kit::unsupported(HARNESS, "resume");
    LOA_BIND(servers, mcp_servers(config, kit::jx::flag(*raw, "/agentCapabilities/mcpCapabilities/http")));
    Object params{{"cwd", s.host->root().string()}, {"mcpServers", std::move(*servers)}};
    if (native) {
        params.emplace(params.begin(), "sessionId", *native);
        s.mapper->adopt_native(*native);
        s.session_id = *native;
        // Replayed history arrives as updates before the response; the mapper drops it.
        LOA_CHECK(feed(e, s, input::Load{e.next_request_id()}));
        LOA_BIND(loaded, e.request("session/load", std::move(params)));
        if (loaded->is_null()) return {};
        return adopt(e, s, *loaded);
    }
    LOA_BIND(created, e.request("session/new", std::move(params)));
    auto id = kit::jx::opt(*created, "/sessionId");
    if (!id) return kit::protocol("malformed response: no sessionId");
    LOA_CHECK(s.mapper->set_native(e.writer(), *id));
    s.session_id = *id;
    return adopt(e, s, *created);
}

Result<> send(Engine& e, State& s, const contracts::Command& cmd) {
    return std::visit(
        [&](const auto& c) -> Result<> {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, contracts::Prompt>) {
                const std::string id = "p" + std::to_string(s.next++);
                LOA_CHECK(feed(e, s, input::Prompt{id, c}));
                // The response ends the turn through the mapper (decoded like any frame).
                return e.write(Object{{"jsonrpc", "2.0"}, {"id", id}, {"method", "session/prompt"},
                                      {"params", Object{{"sessionId", s.session_id}, {"prompt", prompt_blocks(c)}}}});
            } else if constexpr (std::is_same_v<T, contracts::Interrupt>) {
                return feed(e, s, input::Interrupt{});
            } else if constexpr (std::is_same_v<T, contracts::Answer>) {
                LOA_BIND(r, s.mapper->answer(c.decision, c, e.writer()));
                return *r ? reply(e, s, std::move(**r)) : Result<>{};
            } else if constexpr (std::is_same_v<T, contracts::SetMode>) {
                auto id = mode_id(s, c.mode);
                if (!id) return kit::unsupported(HARNESS, "set_mode");
                if (s.mapper->mode_id() == std::optional<std::string_view>(*id)) return {};
                return switch_to(e, s, "session/set_mode", "modeId", *id);
            } else if constexpr (std::is_same_v<T, contracts::SetModel>) {
                if (!s.models) return kit::unsupported(HARNESS, "set_model");
                if (c.role) return kit::unsupported(HARNESS, "model roles");
                if (std::ranges::none_of(*s.models, [&](const auto& m) { return m.id == c.model; }))
                    return kit::protocol(std::format("the agent doesn't offer model {}", c.model));
                return switch_to(e, s, "session/set_model", "modelId", c.model);
            } else {
                return kit::unsupported(HARNESS, "this command");
            }
        },
        cmd);
}

void decode(Engine& e, State& s, Json frame) {
    if (!s.mapper) return;
    const auto method = std::string(kit::jx::str_at(&frame, "method").value_or(""));
    const Json* id = frame.find("id");
    Json params = frame.find("params") ? *frame.find("params") : Json();
    if (method.empty() && id) { // the response to a frame written by `send`
        const Json* error = frame.find("error");
        std::expected<Json, std::string> outcome = error ? std::unexpected(std::string(kit::jx::str_at(error, "message").value_or("error")))
                                                         : std::expected<Json, std::string>(frame.find("result") ? *frame.find("result") : Json());
        return report(feed(e, s, input::Response{kit::id_key(*id), std::move(outcome)}));
    }
    if (method == "session/update") return report(feed(e, s, input::Update{std::move(params)}));
    if (!id) return;
    if (method == "session/request_permission") return report(feed(e, s, input::Permission{*id, std::move(params)}));
    e.spawn([&e, host = s.host, id = *id, method, params = std::move(params)] {
        auto result = host->serve(method, params);
        if (result) (void)e.respond(id, std::move(*result));
        else (void)e.write(Object{{"jsonrpc", "2.0"}, {"id", id}, {"error", Object{{"code", result.error().code}, {"message", result.error().message}}}});
    });
}

Dialect dialect() {
    auto s = std::make_shared<State>();
    Dialect d;
    d.launch = [](const contracts::SessionConfig& c, contracts::Mode, const core::Dom&) -> Result<contracts::Launch> {
        if (!c.host_tools.empty()) return kit::unsupported(HARNESS, "host tools");
        auto [program, args] = agent_launch(c.executable);
        return contracts::Launch{{.program = program, .args = std::move(args), .env = {c.env.begin(), c.env.end()}, .cwd = c.cwd},
                                 contracts::Wire::json_rpc};
    };
    d.open = [s](Engine& e, contracts::Mode mode, const core::Dom& dom) { return open(e, *s, mode, dom); };
    d.send = [s](Engine& e, const contracts::Command& c) { return send(e, *s, c); };
    d.decode = [s](Engine& e, Json frame) { decode(e, *s, std::move(frame)); };
    d.closed = [s](Engine& e, const Error&) {
        if (s->mapper) report(feed(e, *s, input::Closed{false}));
        if (s->host) s->host->release_all();
    };
    d.state = [s] { return s->mapper ? s->mapper->ledger().state() : contracts::SessionState::Idle; };
    d.models = [s](Engine&) -> Result<std::vector<contracts::HarnessModel>> {
        if (!s->models) return kit::unsupported(HARNESS, "listing models");
        return *s->models;
    };
    d.framing.forward_responses = true;
    d.caps = {.set_model = true, .set_mode = true, .list_models = true, .plan_mode = true, .mcp_servers = true};
    return d;
}

} // namespace

Harness acp_row() {
    static constexpr contracts::HarnessMeta meta{HARNESS, "ACP", "harness.acp", "ACP agent (opencode or gemini from PATH)", {}};
    auto account = [](std::optional<std::filesystem::path> exe) {
        contracts::AccountOps ops;
        ops.availability = [exe] {
            auto [program, args] = agent_launch(exe);
            if (!runtime::exec::which(program))
                return contracts::Availability{contracts::AvailabilityStatus::NotInstalled,
                                               exe ? "`" + program.string() + "` not found" : "no ACP agent on PATH (looked for opencode, gemini)",
                                               {}, {}};
            return contracts::Availability{contracts::AvailabilityStatus::Ready, program.stem().string(), program, {}};
        };
        return ops;
    };
    return {meta, dialect, account, std::nullopt};
}

} // namespace loa::harness::acp
