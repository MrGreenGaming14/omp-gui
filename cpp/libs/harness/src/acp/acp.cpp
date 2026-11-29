#include "loa/harness/acp/acp.hpp"

#include <asio.hpp>
#include <asio/experimental/awaitable_operators.hpp>

#include <algorithm>
#include <atomic>
#include <format>
#include <utility>

#include "../kit/session_util.hpp"
#include "../kit/sync.hpp"
#include "../kit/try.hpp"
#include "loa/core/writer.hpp"
#include "loa/harness/kit/jsonrpc.hpp"
#include "loa/harness/registry/registry.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/log.hpp"
#include "wire.hpp"

namespace loa::harness::acp {
using loa::contracts::Result;

namespace {

using namespace loa::contracts;
using namespace loa::core;
using kit::RpcError;
using kit::RpcResult;
using loa::runtime::json::Array;
using loa::runtime::json::Object;
using kit::attrs_of;

// `clientInfo.version`: the workspace version of the Rust app.
constexpr std::string_view CLIENT_VERSION = "0.1.0";
constexpr std::string_view LOG = "loa::harness::acp";

AdapterError malformed(const std::string& e) { return AdapterError::Protocol{"malformed response: " + e}; }
AdapterError unsupported(std::string_view what) { return AdapterError::Unsupported{HARNESS, std::string(what)}; }
AdapterError not_offered(std::string_view model) {
    return AdapterError::Protocol{std::format("the agent doesn't offer model {}", model)};
}

// The inbound port and the state the session shares with it.
struct Shared final : kit::Inbound, kit::MappedState<AcpMapper> {
    std::shared_ptr<Host> host;
    mutable std::atomic<bool> shutting_down{false};

    mutable std::mutex slots;
    mutable std::optional<std::string> session_id;
    mutable std::optional<kit::Writer> writer;
    mutable kit::detail::WaitList writer_ready;
    mutable std::vector<std::string> modes;
    mutable std::optional<std::string> initial_mode;
    mutable std::optional<std::vector<HarnessModel>> models;

    Shared(AcpMapper m, std::shared_ptr<PatchSink> s, std::shared_ptr<Host> h)
        : MappedState(std::move(m), std::move(s)), host(std::move(h)) {}

    [[nodiscard]] std::string id() const {
        std::scoped_lock lock(slots);
        return session_id.value_or("");
    }

    void adopt_id(const std::string& id) const {
        std::scoped_lock lock(slots);
        if (!session_id) session_id = id;
    }

    // Runs a commit on the mapper under its lock.
    template <typename F>
    Result<> commit(F&& f) const {
        return with<void>([&](AcpMapper& m, const DomWriter& w) -> Result<> {
            LOA_CHECK_COMMIT(f(m, w));
            return {};
        });
    }

    Result<> feed(Input in) const {
        LOA_BIND(replies, with<std::vector<Reply>>([&](AcpMapper& m, const DomWriter& w) { return m.apply(std::move(in), w); }));
        for (auto& r : *replies) LOA_CHECK(reply(std::move(r)));
        return {};
    }

    Result<> reply(Reply r) const {
        const kit::JsonRpc2 framing(true);
        Json frame;
        if (auto* respond = std::get_if<reply::Respond>(&r)) {
            frame = framing.response(std::move(respond->id), "", std::move(respond->result));
        } else if (auto* reject = std::get_if<reply::Reject>(&r)) {
            frame = framing.response(std::move(reject->id), "",
                                     std::unexpected(RpcError(RpcError::Command{"request", std::move(reject->message), "-32602"})));
        } else {
            frame = framing.notification("session/cancel", Json(Object{{"sessionId", id()}}));
        }
        std::optional<kit::Writer> w;
        {
            std::scoped_lock lock(slots);
            w = writer;
        }
        if (!w) return std::unexpected(AdapterError::Closed{});
        if (auto sent = w->send(frame); !sent) return std::unexpected(sent.error().to_adapter_error());
        return {};
    }

    void report(const Result<>& result) const {
        if (!result) loa::runtime::log::error(LOG, "ACP event handling failed: " + result.error().message());
    }

    kit::Awaitable<RpcResult<Json>> on_request(std::string method, Json params) const override {
        co_return co_await host->serve(std::move(method), std::move(params));
    }
    bool defers_requests() const override { return true; }
    kit::Awaitable<void> on_deferred(Json id, std::string method, Json params) const override {
        auto executor = co_await asio::this_coro::executor;
        std::optional<kit::Writer> w;
        while (!w) {
            std::shared_ptr<kit::detail::Signal> signal;
            {
                std::scoped_lock lock(slots);
                if (writer) {
                    w = writer;
                    break;
                }
                signal = writer_ready.prepare(executor);
            }
            co_await kit::detail::WaitList::wait(signal);
        }
        if (method == "session/request_permission") {
            report(feed(input::Permission{std::move(id), std::move(params)}));
            co_return;
        }
        asio::co_spawn(executor,
            [](std::shared_ptr<Host> host, kit::Writer writer, Json id, std::string method, Json params) -> kit::Awaitable<void> {
                auto result = co_await host->serve(method, std::move(params));
                auto frame = kit::JsonRpc2(true).response(std::move(id), method, std::move(result));
                if (auto sent = writer.send(frame); !sent)
                    loa::runtime::log::warn(LOG, "couldn't answer ACP request: " + sent.error().message());
            }(host, *w, std::move(id), std::move(method), std::move(params)),
            asio::detached);
    }
    kit::Awaitable<void> on_notification(std::string method, Json params) const override {
        if (method == "session/update") report(feed(input::Update{std::move(params)}));
        co_return;
    }
    kit::Awaitable<void> on_response(std::string id, const RpcResult<Json>& result) const override {
        std::expected<Json, std::string> outcome = result ? std::expected<Json, std::string>(*result)
                                                          : std::unexpected(result.error().message());
        report(feed(input::Response{std::move(id), std::move(outcome)}));
        co_return;
    }
    kit::Awaitable<void> on_closed(std::optional<loa::runtime::exec::ExitStatus>, std::string) const override {
        report(feed(input::Closed{shutting_down.load()}));
        host->release_all();
        co_return;
    }
};

// The config's MCP servers in ACP's `McpServer` shape. HTTP servers need the agent's
// `mcpCapabilities.http`; stdio is mandatory for every agent.
Result<Array> mcp_servers(const SessionConfig& config, bool http) {
    auto pairs = [](const std::map<std::string, std::string>& map) {
        Array out;
        for (const auto& [name, value] : map) out.emplace_back(Object{{"name", name}, {"value", value}});
        return out;
    };
    Array out;
    for (const auto& server : config.mcp_servers) {
        if (const auto* stdio = std::get_if<McpStdio>(&server.transport)) {
            Array args(stdio->args.begin(), stdio->args.end());
            out.emplace_back(Object{{"name", server.name}, {"command", stdio->command}, {"args", std::move(args)}, {"env", pairs(stdio->env)}});
        } else if (http) {
            const auto& h = std::get<McpHttp>(server.transport);
            out.emplace_back(Object{{"type", "http"}, {"name", server.name}, {"url", h.url}, {"headers", pairs(h.headers)}});
        } else {
            return std::unexpected(unsupported("HTTP MCP servers"));
        }
    }
    return out;
}

} // namespace

std::string file_uri(const std::filesystem::path& path) {
    std::string uri = "file://";
    for (const char c : path.native()) {
        const auto byte = static_cast<unsigned char>(c);
        if ((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') ||
            std::string_view("-._~/").contains(c))
            uri.push_back(c);
        else uri += std::format("%{:02X}", byte);
    }
    return uri;
}

std::vector<Json> prompt_blocks(const Prompt& prompt) {
    std::vector<Json> blocks{Json(Object{{"type", "text"}, {"text", prompt.text}})};
    for (const auto& attachment : prompt.attachments) {
        const auto file = attachment.path.filename();
        Object block{{"type", "resource_link"},
                     {"name", file.empty() ? attachment.path.string() : file.string()},
                     {"uri", file_uri(attachment.path)}};
        if (attachment.mime) block.emplace_back("mimeType", *attachment.mime);
        blocks.emplace_back(std::move(block));
    }
    return blocks;
}

namespace {

class AcpSession final : public HarnessSession {
  public:
    std::shared_ptr<Shared> shared;
    kit::StdioRpc<kit::JsonRpc2> rpc;

    AcpSession(std::shared_ptr<Shared> s, kit::StdioRpc<kit::JsonRpc2> r) : shared(std::move(s)), rpc(std::move(r)) {}
    // Kills the agent.
    ~AcpSession() override {
        shared->shutting_down.store(true);
        rpc.kill();
    }
    std::string_view harness() const override { return HARNESS; }
    // Sends `method` with `key: value` and records the switch.
    Awaitable<Result<>> switch_to(std::string_view method, std::string_view key, std::string value) const {
        Json params(Object{{"sessionId", shared->id()}, {std::string(key), value}});
        auto done = co_await rpc.request_as(Json(rpc.next_id()), std::string(method), std::move(params));
        if (!done) co_return std::unexpected(done.error().to_adapter_error());
        const bool mode = key == "modeId";
        co_return shared->commit([&](AcpMapper& m, const DomWriter& w) {
            return mode ? m.mode_changed(w, value) : m.model_changed(w, value);
        });
    }

    std::optional<std::string> mode_id(SessionMode mode) const {
        std::scoped_lock lock(shared->slots);
        const auto& modes = shared->modes;
        auto has = [&](std::string_view id) { return std::ranges::find(modes, id) != modes.end(); };
        if (mode == SessionMode::Plan) return has("plan") ? std::optional<std::string>("plan") : std::nullopt;
        if (has("default")) return "default";
        if (shared->initial_mode && *shared->initial_mode != "plan") return shared->initial_mode;
        for (const auto& m : modes)
            if (m != "plan") return m;
        return std::nullopt;
    }

    Awaitable<Result<>> send(Prompt prompt) const override {
        const Shared& s = *shared;
        const auto id = rpc.next_id();
        Json params(Object{{"sessionId", s.id()}, {"prompt", Array(prompt_blocks(prompt))}});
        const Json frame = rpc.framing().request(Json(id), "session/prompt", std::move(params));
        RpcResult<void> sent;
        {
            std::scoped_lock lock(s.mutex);
            if (auto refused = kit::admit(s.mapper.ledger().state())) co_return std::unexpected(std::move(*refused));
            auto applied = s.mapper.apply(input::Prompt{std::to_string(id), std::move(prompt)}, DomWriter(*s.sink));
            s.state.set(s.mapper.ledger().state());
            if (!applied) co_return std::unexpected(std::move(applied).error());
            sent = rpc.send(frame);
        }
        if (sent) co_return Result<>{};
        if (auto fed = s.feed(input::Response{std::to_string(id), std::unexpected(sent.error().message())}); !fed) co_return fed;
        co_return std::unexpected(sent.error().to_adapter_error());
    }

    Awaitable<Result<>> interrupt() const override { co_return shared->feed(input::Interrupt{}); }

    Awaitable<Result<>> answer(NodeId decision, Answer answer) const override {
        auto reply = shared->with<std::optional<Reply>>([&](AcpMapper& m, const DomWriter& w) { return m.answer(decision, answer, w); });
        if (!reply) co_return std::unexpected(std::move(reply).error());
        if (*reply) co_return shared->reply(std::move(**reply));
        co_return Result<>{};
    }

    Awaitable<Result<>> set_mode(SessionMode mode) const override {
        auto id = mode_id(mode);
        if (!id) co_return std::unexpected(unsupported("set_mode"));
        {
            std::scoped_lock lock(shared->mutex);
            if (shared->mapper.mode_id() == std::optional<std::string_view>(*id)) co_return Result<>{};
        }
        co_return co_await switch_to("session/set_mode", "modeId", *id);
    }

    Awaitable<Result<std::vector<HarnessModel>>> models() const override {
        std::scoped_lock lock(shared->slots);
        if (!shared->models) co_return std::unexpected(unsupported("listing models"));
        co_return *shared->models;
    }

    Awaitable<Result<>> set_model(ModelSelection selection) const override {
        std::optional<bool> offered;
        {
            std::scoped_lock lock(shared->slots);
            if (const auto& models = shared->models)
                offered = std::ranges::any_of(*models, [&](const HarnessModel& m) { return m.id == selection.model; });
        }
        if (!offered) co_return std::unexpected(unsupported("set_model"));
        if (selection.role) co_return std::unexpected(unsupported("model roles"));
        if (!*offered) co_return std::unexpected(not_offered(selection.model));
        co_return co_await switch_to("session/set_model", "modelId", std::move(selection.model));
    }

    SessionState state() const override { return shared->state.get(); }

    Awaitable<Result<>> wait_idle() const override {
        (void)co_await shared->state.wait_settled();
        co_return Result<>{};
    }

    Awaitable<Result<>> shutdown() const override {
        shared->shutting_down.store(true);
        rpc.kill();
        (void)co_await rpc.closed();
        shared->host->release_all();
        if (state() != SessionState::Closed) co_return shared->feed(input::Closed{true});
        co_return Result<>{};
    }
};

} // namespace

AcpAdapter::AcpAdapter(const AcpAdapter& other) : program_(other.program_), args_(other.args_), missing_(other.missing_) {
    std::scoped_lock lock(other.mutex_);
    learned_ = other.learned_;
}

Capabilities AcpAdapter::base_capabilities() {
    constexpr std::array decisions{DecisionKind::Approval};
    constexpr std::array context{ContextDelivery::McpResource};
    return Capabilities::builder().schema(SCHEMA_VERSION).decisions(decisions).context(context).mcp_servers().build();
}

Capabilities AcpAdapter::capabilities() const {
    auto capabilities = base_capabilities();
    std::scoped_lock lock(mutex_);
    if (learned_ && learned_->first) capabilities.features.push_back(Feature::PlanMode);
    if (learned_ && learned_->second) capabilities.model_switch = ModelSwitch::PerTurn;
    return capabilities;
}

// The adapter's session setup steps.
struct AcpAdapter::Ops {
    const AcpAdapter& a;

    void learn(std::optional<bool> plan, std::optional<bool> models) const {
        std::scoped_lock lock(a.mutex_);
        if (!a.learned_) a.learned_.emplace(false, false);
        if (plan) a.learned_->first = *plan;
        if (models) a.learned_->second = *models;
    }

    Awaitable<Result<std::unique_ptr<AcpSession>>> connect(const SessionConfig& config, std::shared_ptr<PatchSink> sink, NodeId root,
                                                           std::optional<std::string> model) const {
        if (!config.host_tools.empty()) co_return std::unexpected(unsupported("host tools"));
        auto host = Host::create(config.cwd);
        if (!host) co_return std::unexpected(AdapterError::Io{std::move(host).error()});
        auto shared = std::make_shared<Shared>(AcpMapper(root, std::move(model)), std::move(sink), std::move(*host));
        auto cmd = loa::runtime::exec::command(config.executable.value_or(a.program_), a.args_,
                                               {config.env.begin(), config.env.end()}, config.cwd);
        auto rpc = kit::StdioRpc<kit::JsonRpc2>::spawn(co_await asio::this_coro::executor, cmd, kit::JsonRpc2(true), shared);
        if (!rpc) co_return std::unexpected(rpc.error().to_adapter_error());
        {
            std::scoped_lock lock(shared->slots);
            shared->writer = rpc->writer();
        }
        shared->writer_ready.notify_all();
        co_return std::make_unique<AcpSession>(shared, std::move(*rpc));
    }

    static Awaitable<Result<wire::InitializeResponse>> initialize(const AcpSession& session) {
        const auto& impl = session;
        Json params(Object{
            {"protocolVersion", std::int64_t{wire::PROTOCOL_VERSION}},
            {"clientCapabilities", Object{{"fs", Object{{"readTextFile", true}, {"writeTextFile", true}}}, {"terminal", true}}},
            {"clientInfo", Object{{"name", "loa"}, {"version", CLIENT_VERSION}}},
        });
        auto raw = co_await impl.rpc.request("initialize", std::move(params));
        if (!raw) co_return std::unexpected(raw.error().to_adapter_error());
        auto init = wire::decode_initialize(*raw);
        if (!init) co_return std::unexpected(malformed(init.error()));
        if (init->protocol_version != wire::PROTOCOL_VERSION)
            co_return std::unexpected(AdapterError::Version{
                HARNESS, std::format("the agent speaks ACP version {}, this client speaks {}", init->protocol_version, wire::PROTOCOL_VERSION)});
        if (init->agent) {
            auto set = impl.shared->commit([&](AcpMapper& m, const DomWriter& w) { return w.set(m.root(), X_AGENT, Value(*init->agent)); });
            if (!set) co_return std::unexpected(std::move(set).error());
        }
        co_return std::move(*init);
    }

    // `session/new` (no `native_id`) or `session/load`.
    Awaitable<Result<>> open(const SessionConfig& config, const AcpSession& session, std::optional<std::string> native_id) const {
        const auto& impl = session;
        auto agent = co_await initialize(session);
        if (!agent) co_return std::unexpected(std::move(agent).error());
        if (native_id && !agent->load_session) co_return std::unexpected(unsupported("resume"));
        auto servers = mcp_servers(config, agent->mcp_http);
        if (!servers) co_return std::unexpected(std::move(servers).error());
        Object params{{"cwd", impl.shared->host->root().string()}, {"mcpServers", std::move(*servers)}};
        RpcResult<Json> raw;
        if (native_id) {
            params.emplace(params.begin(), "sessionId", *native_id);
            {
                std::scoped_lock lock(impl.shared->mutex);
                impl.shared->mapper.adopt_native(*native_id);
            }
            impl.shared->adopt_id(*native_id);
            const auto id = impl.rpc.next_id();
            // The ordered response hook clears replay before later notifications.
            if (auto fed = impl.shared->feed(input::Load{std::to_string(id)}); !fed) co_return fed;
            raw = co_await impl.rpc.request_as(Json(id), "session/load", Json(std::move(params)));
        } else {
            raw = co_await impl.rpc.request("session/new", Json(std::move(params)));
        }
        if (!raw) co_return std::unexpected(raw.error().to_adapter_error());
        wire::SessionResponse opened;
        if (!native_id || !raw->is_null()) {
            auto decoded = wire::decode_session(*raw, native_id.has_value());
            if (!decoded) co_return std::unexpected(malformed(decoded.error()));
            opened = std::move(*decoded);
        }
        if (!native_id) {
            auto set = impl.shared->commit([&](AcpMapper& m, const DomWriter& w) { return m.set_native(w, opened.session_id); });
            if (!set) co_return set;
            impl.shared->adopt_id(opened.session_id);
        }
        auto models = co_await adopt_models(config, impl, std::move(opened.models));
        if (!models) co_return models;
        co_return co_await adopt_modes(impl, std::move(opened.modes), config.mode);
    }

    Awaitable<Result<>> adopt_models(const SessionConfig& config, const AcpSession& impl,
                                     std::optional<wire::SessionModelState> models) const {
        learn(std::nullopt, models.has_value());
        if (!models) co_return Result<>{};
        std::vector<HarnessModel> offered;
        for (auto& model : models->available_models) {
            HarnessModel entry;
            entry.name = model.name.empty() ? model.model_id : std::move(model.name);
            entry.id = std::move(model.model_id);
            entry.provider = std::string(HARNESS);
            offered.push_back(std::move(entry));
        }
        const bool wanted = config.model && *config.model != models->current_model_id;
        const bool has = wanted && std::ranges::any_of(offered, [&](const HarnessModel& m) { return m.id == *config.model; });
        {
            std::scoped_lock lock(impl.shared->slots);
            impl.shared->models = std::move(offered);
        }
        if (has) co_return co_await impl.switch_to("session/set_model", "modelId", *config.model);
        if (wanted) co_return std::unexpected(not_offered(config.model.value_or("")));
        co_return impl.shared->commit([&](AcpMapper& m, const DomWriter& w) { return m.model_changed(w, models->current_model_id); });
    }

    Awaitable<Result<>> adopt_modes(const AcpSession& impl, std::optional<wire::SessionModeState> modes,
                                    std::optional<SessionMode> wanted) const {
        if (!modes) {
            learn(false, std::nullopt);
            co_return Result<>{};
        }
        learn(std::ranges::find(modes->available_modes, "plan") != modes->available_modes.end(), std::nullopt);
        {
            std::scoped_lock lock(impl.shared->slots);
            impl.shared->modes = std::move(modes->available_modes);
            impl.shared->initial_mode = modes->current_mode_id;
        }
        auto changed = impl.shared->commit([&](AcpMapper& m, const DomWriter& w) { return m.mode_changed(w, modes->current_mode_id); });
        if (!changed || !wanted) co_return changed;
        auto target = impl.mode_id(*wanted);
        if (!target) co_return std::unexpected(unsupported("the configured mode"));
        if (*target != modes->current_mode_id) co_return co_await impl.switch_to("session/set_mode", "modeId", *target);
        co_return Result<>{};
    }

    // Hands out `session` once `setup` succeeded, and shuts the agent down otherwise.
    static Awaitable<Result<SessionPtr>> finish(std::unique_ptr<AcpSession> session, Result<> setup) {
        if (setup) co_return SessionPtr(std::move(session));
        (void)co_await session->shutdown();
        co_return std::unexpected(std::move(setup).error());
    }
};

Awaitable<Result<SessionPtr>> AcpAdapter::start(SessionConfig config, std::shared_ptr<PatchSink> sink) const {
    // The root goes in before the agent starts so updates right after `session/new` have a home.
    auto root = kit::insert_root(DomWriter(*sink), HARNESS, config);
    if (!root) co_return std::unexpected(std::move(root).error());
    const Ops ops{*this};
    auto session = co_await ops.connect(config, std::move(sink), *root, config.model);
    if (!session) co_return std::unexpected(std::move(session).error());
    auto setup = co_await ops.open(config, **session, std::nullopt);
    co_return co_await Ops::finish(std::move(*session), std::move(setup));
}

Awaitable<Result<SessionPtr>> AcpAdapter::resume(SessionConfig config, const Dom& dom, std::shared_ptr<PatchSink> sink) const {
    const Node* root = dom.root();
    if (!root) co_return std::unexpected(AdapterError::Format{"the session DOM is empty"});
    auto native = root->str_attr(attr::NATIVE_ID);
    if (!native) co_return std::unexpected(AdapterError::Format{"the session has no native_id"});
    std::string native_id(*native);
    std::optional<std::string> model = config.model;
    if (auto m = root->str_attr(attr::MODEL); !model && m) model = std::string(*m);
    const Ops ops{*this};
    auto session = co_await ops.connect(config, std::move(sink), root->id, std::move(model));
    if (!session) co_return std::unexpected(std::move(session).error());
    {
        std::scoped_lock lock((*session)->shared->mutex);
        (*session)->shared->mapper.adopt(dom);
    }
    auto setup = co_await ops.open(config, **session, std::move(native_id));
    co_return co_await Ops::finish(std::move(*session), std::move(setup));
}

Awaitable<Availability> AcpAdapter::availability() const {
    std::error_code ec;
    SessionConfig config;
    config.cwd = std::filesystem::current_path(ec);
    if (ec) config.cwd = "/";
    auto sink = std::make_shared<MemorySink>();
    auto probe = [this, config, sink]() -> Awaitable<Result<>> {
        Attrs attrs = attrs_of({{attr::ID, Value("availability-probe")}, {attr::HARNESS, Value(HARNESS)},
                                {attr::NODE, Value("")}, {attr::CREATED, Value(now_ms())}});
        auto root = sink->commit(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, std::move(attrs), ""));
        if (!root) co_return std::unexpected(kit::commit_error(std::move(root).error()));
        auto session = co_await Ops{*this}.connect(config, sink, root->node, std::nullopt);
        if (!session) co_return std::unexpected(std::move(session).error());
        auto initialized = co_await Ops::initialize(**session);
        (void)co_await (*session)->shutdown();
        if (!initialized) co_return std::unexpected(std::move(initialized).error());
        co_return Result<>{};
    };
    auto timeout = []() -> Awaitable<bool> {
        asio::steady_timer timer(co_await asio::this_coro::executor, Availability::PROBE_TIMEOUT);
        co_await timer.async_wait(asio::use_awaitable);
        co_return true;
    };
    using namespace asio::experimental::awaitable_operators;
    auto outcome = co_await (probe() || timeout());
    if (std::holds_alternative<bool>(outcome))
        co_return Availability::unavailable(AvailabilityStatus::Failed, "the agent didn't answer `initialize`");
    auto result = std::move(std::get<Result<>>(outcome));
    if (result) {
        auto ready = Availability::ready(std::nullopt, std::nullopt);
        ready.detail = "ACP agent";
        const Dom dom = sink->dom();
        if (const Node* root = dom.root())
            if (auto name = root->str_attr(X_AGENT)) ready.detail = std::string(*name);
        co_return ready;
    }
    if (const auto* missing = result.error().get<AdapterError::NotInstalled>())
        co_return Availability::unavailable(AvailabilityStatus::NotInstalled,
                                            missing_.value_or(std::format("`{}` not found", missing->executable)));
    if (const auto* version = result.error().get<AdapterError::Version>())
        co_return Availability::unavailable(AvailabilityStatus::Incompatible, version->detail);
    co_return Availability::unavailable(AvailabilityStatus::Failed, result.error().message());
}

void register_factory() {
    registry::register_build(HARNESS, registry::HarnessBuild{
        [](const registry::HarnessEnv&, std::optional<std::filesystem::path> exe) -> std::shared_ptr<Adapter> {
            const bool named = exe.has_value();
            auto launch = registry::acp_launch(std::move(exe));
            AcpAdapter adapter(std::move(launch.program), std::move(launch.args));
            if (named) return std::make_shared<AcpAdapter>(std::move(adapter));
            std::string names;
            for (const auto& agent : registry::ACP_AGENTS) names += (names.empty() ? "" : ", ") + std::string(agent.name);
            return std::make_shared<AcpAdapter>(std::move(adapter).with_missing_hint(
                launch.missing_hint.value_or(std::format("no ACP agent on PATH (looked for {})", names))));
        },
        {}});
}

} // namespace loa::harness::acp
