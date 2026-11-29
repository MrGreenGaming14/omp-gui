// opencode: a running `opencode serve` (HTTP + server-sent events) at a URL; the harness's
// program setting is that URL.

#include "ids.hpp"
#include "loa/core/base64.hpp"
#include "mapper.hpp"
#include "native.hpp"

namespace loa::harness::opencode {

namespace json = runtime::json;
using json::Array;
using json::Object;
using kit::jx::str_at;

namespace {

constexpr std::string_view DEFAULT_URL = "http://127.0.0.1:4096";

std::optional<Json> provider_model(std::string_view model) {
    auto split = kit::split_model(model);
    if (!split) return std::nullopt;
    return Json(Object{{"providerID", split->first}, {"modelID", split->second}});
}

std::string base_url(const contracts::SessionConfig& c) {
    std::string base = c.executable ? c.executable->string() : std::string(DEFAULT_URL);
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

struct State {
    std::optional<Mapper> mapper;
    core::SessionMode mode = core::SessionMode::Normal;
};

Result<Json> post(Engine& e, const std::string& path, Json body) { return e.http("POST", path, &body); }

Json mcp_transport(const contracts::McpServerSpec& server) {
    if (auto* http = std::get_if<contracts::McpHttp>(&server.transport))
        return Object{{"type", "remote"}, {"url", http->url}, {"headers", Object(http->headers.begin(), http->headers.end())}};
    const auto& stdio = std::get<contracts::McpStdio>(server.transport);
    Array command{Json(stdio.command)};
    command.insert(command.end(), stdio.args.begin(), stdio.args.end());
    return Object{{"type", "local"}, {"command", std::move(command)}, {"environment", Object(stdio.env.begin(), stdio.env.end())}};
}

Result<> open(Engine& e, State& s, contracts::Mode mode, const core::Dom& dom) {
    const auto& config = e.config();
    s.mode = config.mode.value_or(core::SessionMode::Normal);
    e.listen("/event");
    const auto w = e.writer();
    if (mode == contracts::Mode::start) {
        LOA_BIND(native, post(e, "/session", Object{}));
        for (const auto& server : config.mcp_servers)
            LOA_CHECK(post(e, "/mcp", Object{{"name", server.name}, {"config", mcp_transport(server)}}));
        RootInfo root{config.session_id, config.node, config.cwd.string(), config.project, config.model, config.model_role,
                      config.effort, config.mode, std::move(*native)};
        LOA_BIND(m, Mapper::start(w, std::move(root)));
        s.mapper.emplace(std::move(*m));
        if (config.parent_session) {
            LOA_CHECK(w.set(s.mapper->root(), core::attr::PARENT_SESSION, *config.parent_session));
            LOA_CHECK(w.set(s.mapper->root(), core::attr::FORKED_AT, static_cast<std::int64_t>(config.forked_at)));
        }
        return {};
    }
    LOA_BIND(m, Mapper::from_dom(dom));
    if (m->native_id().empty()) return kit::format("session has no OpenCode native_id");
    const std::string path = "/session/" + m->native_id();
    if (mode == contracts::Mode::fork) {
        LOA_BIND(forked, post(e, path + "/fork", Object{}));
        auto id = str_at(&*forked, "id");
        if (!id) return kit::protocol("fork response has no id");
        LOA_CHECK(m->set_native_id(w, *id));
    } else {
        LOA_CHECK(e.http("GET", path));
    }
    LOA_CHECK(m->cancel_turn(w));
    s.mapper.emplace(std::move(*m));
    return {};
}

Result<> prompt(Engine& e, State& s, const contracts::Prompt& p) {
    const auto message_id = ids::ascending("msg", core::now_ms());
    Array parts{Object{{"type", "text"}, {"text", p.text}}};
    for (const auto& a : p.attachments) {
        if (!a.path.is_absolute()) return kit::format("attachment requires an absolute file path");
        parts.push_back(Object{{"type", "file"}, {"url", "file://" + a.path.generic_string()}, {"filename", a.path.filename().string()},
                               {"mime", a.mime.value_or("application/octet-stream")}});
    }
    Json body = Object{{"messageID", message_id}, {"parts", std::move(parts)}};
    if (auto model = s.mapper->model()) {
        auto selector = provider_model(*model);
        if (!selector) return kit::format("model must be provider/model");
        body.set("model", std::move(*selector));
    }
    if (e.config().context) body.set("system", *e.config().context);
    if (s.mode == core::SessionMode::Plan) body.set("agent", "plan");
    LOA_BIND(turn, s.mapper->begin_turn(e.writer(), message_id, p.text, p.by));
    auto sent = post(e, "/session/" + s.mapper->native_id() + "/prompt_async", std::move(body));
    if (!sent) {
        LOA_CHECK(s.mapper->fail_turn(e.writer(), *turn, sent.error().msg));
        return std::unexpected(sent.error());
    }
    return {};
}

Result<> send(Engine& e, State& s, const contracts::Command& cmd) {
    const auto w = e.writer();
    return std::visit(
        [&](const auto& c) -> Result<> {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, contracts::Prompt>) return prompt(e, s, c);
            else if constexpr (std::is_same_v<T, contracts::Interrupt>) {
                if (s.mapper->state() == contracts::SessionState::Idle) return {};
                LOA_CHECK(post(e, "/session/" + s.mapper->native_id() + "/abort", Object{}));
                return s.mapper->cancel_turn(w);
            } else if constexpr (std::is_same_v<T, contracts::Answer>) {
                LOA_BIND(reply, s.mapper->plan_reply(c.decision, c));
                if (*reply && !(*reply)->path.empty())
                    LOA_CHECK(e.http("POST", (*reply)->path, (*reply)->body ? &*(*reply)->body : nullptr));
                return s.mapper->record_answer(w, c.decision, c);
            } else if constexpr (std::is_same_v<T, contracts::SetModel>) {
                if (c.role) return kit::unsupported("opencode", "model roles");
                if (!kit::split_model(c.model)) return kit::format("model must be provider/model");
                if (s.mapper->state() != contracts::SessionState::Idle) return kit::busy();
                return s.mapper->set_model(w, c.model);
            } else if constexpr (std::is_same_v<T, contracts::SetMode>) {
                if (s.mapper->state() != contracts::SessionState::Idle) return kit::busy();
                s.mode = c.mode;
                return w.set(s.mapper->root(), core::attr::MODE, c.mode);
            } else if constexpr (std::is_same_v<T, contracts::Compact>) {
                if (c.instructions) return kit::unsupported("opencode", "custom compaction instructions");
                auto selector = provider_model(s.mapper->model().value_or(""));
                if (!selector) return kit::format("no provider/model is selected");
                return post(e, "/session/" + s.mapper->native_id() + "/summarize", std::move(*selector)).transform([](auto&&) {});
            } else {
                return kit::unsupported("opencode", "this command");
            }
        },
        cmd);
}

Result<std::vector<contracts::HarnessModel>> models(Engine& e) {
    LOA_BIND(providers, e.http("GET", "/config/providers"));
    std::vector<contracts::HarnessModel> out;
    const Json* list = providers->find("providers");
    for (const auto& provider : list && list->as_array() ? *list->as_array() : Array{}) {
        auto id = str_at(&provider, "id");
        const Json* models = provider.find("models");
        if (!id || !models || !models->as_object()) continue;
        for (const auto& [key, model] : *models->as_object()) {
            const std::string model_id(str_at(&model, "id").value_or(key));
            out.push_back({std::string(*id) + "/" + model_id, std::string(str_at(&model, "name").value_or(model_id)), std::string(*id), {}});
        }
    }
    return out;
}

Dialect dialect() {
    auto s = std::make_shared<State>();
    Dialect d;
    d.launch = [](const contracts::SessionConfig& c, contracts::Mode, const core::Dom&) -> Result<contracts::Launch> {
        if (!c.host_tools.empty() || !c.disabled_tools.empty()) return kit::unsupported("opencode", "host tools or disabled tools");
        contracts::Launch launch{{}, contracts::Wire::http_sse, base_url(c), {{"x-opencode-directory", c.cwd.string()}}};
        if (const char* password = std::getenv("OPENCODE_SERVER_PASSWORD"); password && *password) {
            const char* user = std::getenv("OPENCODE_SERVER_USERNAME");
            const std::string pair = std::string(user && *user ? user : "opencode") + ":" + password;
            launch.headers.emplace_back("Authorization",
                                        "Basic " + core::base64::encode({reinterpret_cast<const std::uint8_t*>(pair.data()), pair.size()}));
        }
        return launch;
    };
    d.open = [s](Engine& e, contracts::Mode mode, const core::Dom& dom) { return open(e, *s, mode, dom); };
    d.send = [s](Engine& e, const contracts::Command& c) { return send(e, *s, c); };
    d.decode = [s](Engine& e, Json frame) {
        if (!s->mapper) return;
        if (auto event = parse_event(frame)) (void)s->mapper->apply_event(e.writer(), *event);
    };
    d.state = [s] { return s->mapper ? s->mapper->state() : contracts::SessionState::Idle; };
    d.models = [](Engine& e) { return models(e); };
    d.caps = {.set_model = true, .set_mode = true, .compact = true, .list_models = true, .fork = true, .plan_mode = true,
              .mcp_servers = true};
    return d;
}

} // namespace

Harness opencode_row() {
    static constexpr contracts::HarnessMeta meta{"opencode", "OpenCode", "harness.opencode", DEFAULT_URL, {{}, false, true}};
    auto account = [](std::optional<std::filesystem::path> exe) {
        contracts::AccountOps ops;
        const std::string base = exe ? exe->string() : std::string(DEFAULT_URL);
        ops.availability = [base]() -> contracts::Availability {
            contracts::SessionConfig config;
            config.executable = base;
            std::error_code ec;
            config.cwd = std::filesystem::current_path(ec);
            core::MemorySink sink;
            Harness probe{meta, [] {
                              Dialect d = dialect();
                              d.open = [](Engine&, contracts::Mode, const core::Dom&) -> Result<> { return {}; };
                              return d;
                          }, {}, std::nullopt};
            auto e = Engine::start(probe, config, contracts::Mode::start, sink);
            auto health = e ? (*e)->http("GET", "/global/health") : Result<Json>(std::unexpected(e.error()));
            if (!health) health = e ? (*e)->http("GET", "/config/providers") : health;
            if (!health)
                return {health.error().code == Errc::rejected ? contracts::AvailabilityStatus::Incompatible
                                                              : contracts::AvailabilityStatus::Unreachable,
                        "no OpenCode server at " + base + "; start `opencode serve`", {}, {}};
            auto version = str_at(&*health, "version");
            return {contracts::AvailabilityStatus::Ready, std::string(version.value_or(base)), {},
                    version ? std::optional(std::string(*version)) : std::nullopt};
        };
        return ops;
    };
    return {meta, dialect, account, contracts::NativeOps{{}, import, export_}};
}

} // namespace loa::harness::opencode
