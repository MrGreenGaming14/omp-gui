// omp2: `omp --mode rpc` RPC v1, one child per session; `patch@1` notifications drive the DOM.

#include <format>

#include "loa/runtime/log.hpp"
#include "loa/runtime/text.hpp"
#include "mapper.hpp"

namespace loa::harness::omp2 {

namespace json = runtime::json;
using json::Array;
using json::Object;
using kit::jx::str_at;

namespace {

constexpr std::string_view HARNESS = "omp2";
constexpr std::string_view THINKING_LEVELS[] = {"off", "minimal", "low", "medium", "high", "xhigh"};

Framing framing() {
    Framing f;
    f.request = [](const Json& id, std::string_view method, Json params) {
        Object frame = params.is_object() ? std::move(*params.as_object()) : Object{};
        if (std::ranges::none_of(frame, [](const auto& kv) { return kv.first == "type"; })) frame.emplace_back("type", method);
        frame.emplace_back("id", id);
        return Json(std::move(frame));
    };
    f.response = [](const Json& msg) -> std::optional<std::pair<std::string, Result<Json>>> {
        if (str_at(&msg, "type") != "response") return std::nullopt;
        const Json* id = msg.find("id");
        const Json* ok = msg.find("success");
        const std::string key = kit::id_key(id ? *id : Json());
        if (ok && ok->as_bool() && *ok->as_bool()) return std::pair{key, Result<Json>(msg.find("data") ? *msg.find("data") : Json())};
        const auto code = str_at(&msg, "code");
        return std::pair{key, fail(code == "session_busy" ? Errc::busy : Errc::rejected,
                                   std::string(str_at(&msg, "command").value_or("")) + ": " + std::string(str_at(&msg, "error").value_or("")))};
    };
    return f;
}

struct State {
    std::optional<Omp2Mapper> mapper;
};

void keep(Engine& e, State& s, const Json& msg, std::string_view kind, std::string_view detail) {
    core::Attrs attrs{{std::string(core::attr::HARNESS), std::string(HARNESS)}, {std::string(core::attr::TYPE), std::string(kind)},
                      {"x-error", std::string(detail)}};
    (void)e.writer().insert(s.mapper->ledger().session, core::ElementKind::Ext, std::move(attrs), json::dump(msg));
}

void decode(Engine& e, State& s, Json msg) {
    if (!s.mapper) return;
    auto r = s.mapper->apply(msg, e.writer());
    if (!r && r.error().code == Errc::parse) keep(e, s, msg, "unparsed", r.error().msg);
    else if (!r && r.error().code == Errc::protocol) keep(e, s, msg, "untranslated", r.error().msg);
    else if (!r) runtime::log::error("loa::harness::omp2", r.error().msg);
}

Result<> set_root(Engine& e, State& s, std::string_view name, std::string_view value) {
    return e.writer().set(s.mapper->ledger().session, name, std::string(value));
}

Result<> prompt(Engine& e, State& s, const contracts::Prompt& p) {
    Object params{{"message", p.text}};
    Array images;
    for (const auto& a : p.attachments) {
        auto mime = a.mime ? std::optional<std::string_view>(*a.mime) : runtime::text::mime_of(a.path);
        if (!mime || !mime->starts_with("image/")) return kit::unsupported(HARNESS, "attachments other than images");
        auto encoded = kit::read_base64(a.path);
        if (!encoded) return fail(Errc::io, std::format("cannot read {}", a.path.string()));
        images.emplace_back(Object{{"data", std::move(*encoded)}, {"mimeType", std::string(*mime)}});
    }
    if (!images.empty()) params.emplace_back("images", std::move(images));
    LOA_CHECK(s.mapper->begin(e.writer(), p));
    auto reply = e.request("prompt", std::move(params));
    if (reply) return {};
    LOA_CHECK(s.mapper->finish(e.writer(), core::TurnStatus::Error));
    return std::unexpected(reply.error());
}

Result<> send(Engine& e, State& s, const contracts::Command& cmd) {
    auto done = [](const Result<Json>& r) -> Result<> { return r ? Result<>{} : std::unexpected(r.error()); };
    return std::visit(
        [&](const auto& c) -> Result<> {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, contracts::Prompt>) return prompt(e, s, c);
            else if constexpr (std::is_same_v<T, contracts::Interrupt>) {
                if (s.mapper->ledger().state() == contracts::SessionState::Idle) return {};
                return done(e.request("abort", Object{}));
            } else if constexpr (std::is_same_v<T, contracts::Answer>) {
                LOA_BIND(reply, s.mapper->answer(c.decision, c, e.writer()));
                if (!*reply) return {};
                if (str_at(&**reply, "type") == "approve") return done(e.request("approve", std::move(**reply)));
                return e.write(**reply);
            } else if constexpr (std::is_same_v<T, contracts::SetModel>) {
                if (c.role) return kit::unsupported(HARNESS, "setting a model role over RPC");
                auto split = kit::split_model(c.model);
                if (!split) return kit::protocol(std::format("omp2 models are `provider/model`, got `{}`", c.model));
                LOA_CHECK(e.request("set_model", Object{{"provider", split->first}, {"modelId", split->second}}));
                return set_root(e, s, core::attr::MODEL, c.model);
            } else if constexpr (std::is_same_v<T, contracts::SetEffort>) {
                LOA_CHECK(e.request("set_thinking_level", Object{{"level", c.effort}}));
                return set_root(e, s, core::attr::EFFORT, c.effort);
            } else if constexpr (std::is_same_v<T, contracts::Compact>) {
                Object params;
                if (c.instructions) params.emplace_back("customInstructions", *c.instructions);
                return done(e.request("compact", std::move(params)));
            } else {
                return kit::unsupported(HARNESS, "this command");
            }
        },
        cmd);
}

Result<std::vector<contracts::HarnessModel>> models(Engine& e) {
    LOA_BIND(data, e.request("get_available_models", Object{}));
    const Json* list = data->find("models");
    if (!list || !list->as_array()) return kit::protocol("get_available_models: models isn't a list");
    std::vector<contracts::HarnessModel> out;
    for (const Json& m : *list->as_array()) {
        auto id = kit::jx::opt(m, "/id");
        if (!id) return kit::protocol("get_available_models: a model without an id");
        auto name = kit::jx::str_or(m, "/name"), provider = kit::jx::str_or(m, "/provider");
        contracts::HarnessModel entry{provider + "/" + *id, name.empty() ? *id : name, provider, {}};
        if (kit::jx::flag(m, "/reasoning")) entry.efforts.assign(std::begin(THINKING_LEVELS), std::end(THINKING_LEVELS));
        out.push_back(std::move(entry));
    }
    return out;
}

Result<> open(Engine& e, State& s, contracts::Mode mode, const core::Dom& dom) {
    auto subscribed = e.request("set_dom_subscription", Object{{"enabled", true}});
    if (!subscribed) {
        if (subscribed.error().code == Errc::rejected)
            return fail(Errc::unsupported, "omp2 version mismatch: this omp doesn't stream omp2's DOM: " + subscribed.error().msg);
        return std::unexpected(subscribed.error());
    }
    LOA_BIND(state, e.request("get_state", Object{}));
    if (mode == contracts::Mode::start) {
        LOA_BIND(root, kit::insert_root(e.writer(), HARNESS, e.config()));
        s.mapper.emplace(*root);
        if (auto id = str_at(&*state, "sessionId")) LOA_CHECK(e.writer().set(*root, core::attr::NATIVE_ID, std::string(*id)));
    } else {
        s.mapper.emplace(Omp2Mapper::from_dom(dom));
    }
    return {};
}

Dialect dialect() {
    auto s = std::make_shared<State>();
    Dialect d;
    d.launch = [](const contracts::SessionConfig& c, contracts::Mode mode, const core::Dom& dom) -> Result<contracts::Launch> {
        if (!c.mcp_servers.empty() || !c.host_tools.empty() || !c.disabled_tools.empty())
            return kit::unsupported(HARNESS, "configuring tools over omp2 RPC");
        if (c.context) return kit::unsupported(HARNESS, "injecting project context over omp2 RPC");
        if (c.instructions) return kit::unsupported(HARNESS, "system instructions over omp2 RPC");
        if (c.model_role || (c.mode && *c.mode != core::SessionMode::Normal)) return kit::unsupported(HARNESS, "model roles or mode over omp2 RPC");
        runtime::ProcSpec spec{.program = c.executable.value_or("omp"), .args = {"--mode", "rpc"}, .env = {c.env.begin(), c.env.end()}, .cwd = c.cwd};
        if (mode != contracts::Mode::start) {
            auto native = dom.root() ? dom.root()->str_attr(core::attr::NATIVE_ID) : std::nullopt;
            if (!native) return kit::format("missing omp2 native session id");
            spec.args.insert(spec.args.end(), {"--resume", std::string(*native)});
        }
        if (c.model) spec.args.insert(spec.args.end(), {"--model", *c.model});
        if (c.effort) spec.args.insert(spec.args.end(), {"--thinking", *c.effort});
        return contracts::Launch{std::move(spec), contracts::Wire::json_lines};
    };
    d.open = [s](Engine& e, contracts::Mode mode, const core::Dom& dom) { return open(e, *s, mode, dom); };
    d.send = [s](Engine& e, const contracts::Command& c) { return send(e, *s, c); };
    d.decode = [s](Engine& e, Json msg) { decode(e, *s, std::move(msg)); };
    d.closed = [s](Engine&, const Error&) {
        if (s->mapper) s->mapper->ledger_mut().close();
    };
    d.stop = [](Engine& e) { (void)e.write(Object{{"type", "quit"}, {"id", "loa-quit"}}); };
    d.state = [s] { return s->mapper ? s->mapper->ledger().state() : contracts::SessionState::Idle; };
    d.models = [](Engine& e) { return models(e); };
    d.framing = framing();
    d.caps = {.set_model = true, .set_effort = true, .compact = true, .list_models = true, .advisor_rules = true};
    return d;
}

} // namespace

Harness omp2_row() {
    static constexpr contracts::HarnessMeta meta{HARNESS, "omp2", "harness.omp", "omp (from PATH)", {}};
    return {meta, dialect, {}, std::nullopt};
}

} // namespace loa::harness::omp2
