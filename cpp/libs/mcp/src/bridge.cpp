#include "loa/mcp/server.hpp"

#include <asio.hpp>
#include <asio/experimental/channel.hpp>

#include <algorithm>
#include <iterator>
#include <fstream>
#include <iostream>
#include <memory>
#include <system_error>
#include <variant>

#include "loa/harness/omp/rpc/rpc.hpp"
#include "loa/harness/omp/rpc/typed.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/util.hpp"

#include <unistd.h>

namespace loa::mcp::bridge {

namespace json = loa::runtime::json;
namespace rpc = loa::harness::omp::rpc;
namespace fs = std::filesystem;
using contracts::Awaitable;
using contracts::HostToolSpec;
using contracts::TextBlock;
using contracts::ToolOutput;
using contracts::ToolResult;

namespace {

constexpr std::string_view PROVIDER_ID = "loa-omp-bridge";
constexpr std::string_view MODEL_ID = "scripted";
constexpr std::string_view TOKEN_ENV = "LOA_OMP_BRIDGE_TOKEN";
// Set by omp for processes its tools spawn; the bridge's omp is never part of that session.
constexpr std::array<std::string_view, 4> INHERITED_SESSION_ENV = {"PI_SESSION_FILE", "PI_SESSION_ID", "PI_TOOL_CALL_ID", "PI_TERMINAL_OWNER_PID"};
// Tool output replayed in omp's transcript before the bridge starts a fresh omp session.
constexpr std::size_t HISTORY_BUDGET_BYTES = std::size_t{8} << 20;
constexpr std::string_view CALL_PREFIX = "loa-omp-bridge-call ";
constexpr std::string_view DONE_TEXT = "Done.";

std::string join(std::span<const std::string> items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) out += (i ? "," : "") + items[i];
    return out;
}

const std::string* str(const json::Value* object, std::string_view key) {
    const auto* value = object ? object->find(key) : nullptr;
    return value ? value->as_string() : nullptr;
}

// `<state_dir>/agent/models.yml`: the scripted provider at `base_url` (JSON, which is YAML).
std::string models_config(std::string_view base_url) {
    json::Value model = json::Object{
        {"id", MODEL_ID},
        {"name", "omp tools bridge (no model)"},
        {"reasoning", false},
        {"input", json::Array{"text"}},
        {"cost", json::Object{{"input", 0}, {"output", 0}, {"cacheRead", 0}, {"cacheWrite", 0}}},
        {"contextWindow", 1'000'000},
        {"maxTokens", 4096},
    };
    json::Value provider = json::Object{{"baseUrl", base_url}, {"apiKey", TOKEN_ENV}, {"api", "openai-completions"}, {"models", json::Array{std::move(model)}}};
    return json::dump(json::Object{{"providers", json::Object{{std::string(PROVIDER_ID), std::move(provider)}}}});
}

std::string bridge_config() {
    return json::dump(json::Object{{"astGrep", json::Object{{"enabled", true}}}, {"tools", json::Object{{"xdev", false}}}});
}

Result<std::vector<HostToolSpec>> select_tools(const json::Array& dumped, std::span<const std::string> wanted) {
    std::vector<HostToolSpec> out;
    for (const auto& name : wanted) {
        auto found = std::ranges::find_if(dumped, [&](const json::Value& tool) { return str(&tool, "name") && *str(&tool, "name") == name; });
        if (found == dumped.end()) return fail(Errc::io, "unknown tool `" + name + "`");
        const auto* schema = found->find("parameters");
        if (!schema || !schema->is_object()) return fail(Errc::io, "omp reported no schema for `" + name + "`");
        const auto* description = str(&*found, "description");
        out.push_back(HostToolSpec{name, description ? *description : std::string(), json::dump(*schema)});
    }
    return out;
}

ToolOutput tool_output(const json::Value* result, bool is_error) {
    ToolOutput out;
    out.is_error = is_error;
    const auto* content = result ? result->find("content") : nullptr;
    if (!content || !content->as_array()) return out;
    for (const auto& block : *content->as_array()) {
        const auto *type = str(&block, "type"), *data = str(&block, "data"), *mime = str(&block, "mimeType");
        if (type && *type == "image" && data && mime)
            if (auto decoded = image(*data, *mime)) {
                out.blocks.push_back(std::move(*decoded));
                continue;
            }
        const auto* text = str(&block, "text");
        out.blocks.emplace_back(TextBlock{text ? *text : json::dump(block)});
    }
    return out;
}

} // namespace

OmpBridgeConfig OmpBridgeConfig::make(fs::path cwd, fs::path state_dir) {
    return {.cwd = std::move(cwd), .state_dir = std::move(state_dir), .tools = {DEFAULT_TOOLS.begin(), DEFAULT_TOOLS.end()}};
}

std::expected<OmpBridgeConfig, std::string> OmpBridgeConfig::parse(std::span<const std::string> args) {
    std::optional<fs::path> state, cwd, program;
    std::optional<std::vector<std::string>> tools;
    std::vector<fs::path> overlays;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        const std::string& flag = args[i];
        if (i + 1 >= args.size()) return std::unexpected(flag + " needs a value");
        const std::string& value = args[i + 1];
        if (flag == "--state-dir") state = value;
        else if (flag == "--cwd") cwd = value;
        else if (flag == "--omp") program = value;
        else if (flag == "--config") overlays.emplace_back(value);
        else if (flag == "--tools") {
            tools.emplace();
            for (std::size_t start = 0;;) {
                const auto comma = value.find(',', start);
                tools->push_back(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        } else return std::unexpected("unknown argument `" + flag + "`");
    }
    if (!cwd) {
        std::error_code ec;
        cwd = fs::current_path(ec);
        if (ec) return std::unexpected(ec.message());
    }
    if (!state) return std::unexpected(std::string("--state-dir is required"));
    auto config = make(std::move(*cwd), std::move(*state));
    if (program) config.program = std::move(*program);
    if (tools) config.tools = std::move(*tools);
    config.config_overlays = std::move(overlays);
    return config;
}

std::vector<std::string> OmpBridgeConfig::args() const {
    std::vector<std::string> out = {"--state-dir", state_dir.string(), "--cwd", cwd.string(), "--omp", program.string(), "--tools", join(tools)};
    for (const auto& overlay : config_overlays) out.insert(out.end(), {"--config", overlay.string()});
    return out;
}

contracts::McpServerSpec OmpBridgeConfig::session_spec(const fs::path& program, std::span<const std::string_view> prefix) const {
    contracts::McpStdio stdio{program.string(), {prefix.begin(), prefix.end()}, {}};
    std::ranges::move(args(), std::back_inserter(stdio.args));
    for (const auto& [key, value] : env) stdio.env.emplace(key, value);
    return contracts::McpServerSpec{std::string(SERVER_NAME), std::move(stdio)};
}

// ---- the scripted provider ----

namespace {

struct CallMarker {
    std::string id, tool;
    json::Object arguments;
};

// serde's derived struct decoding of a marker: an object with every field, or a sequence of them in order.
std::optional<CallMarker> marker(std::string_view text) {
    if (!text.starts_with(CALL_PREFIX)) return std::nullopt;
    auto value = json::parse(text.substr(CALL_PREFIX.size()));
    if (!value) return std::nullopt;
    const json::Value* fields[3] = {value->find("id"), value->find("tool"), value->find("arguments")};
    if (const auto* array = value->as_array(); array && array->size() == 3)
        for (std::size_t i = 0; i < 3; ++i) fields[i] = &(*array)[i];
    else if (!value->is_object()) return std::nullopt;
    if (!fields[0] || !fields[0]->as_string() || !fields[1] || !fields[1]->as_string() || !fields[2] || !fields[2]->as_object())
        return std::nullopt;
    return CallMarker{*fields[0]->as_string(), *fields[1]->as_string(), *fields[2]->as_object()};
}

// The call marker in a user message, if it carries one.
std::optional<CallMarker> requested_call(const json::Value& message) {
    const auto* role = str(&message, "role");
    const auto* content = message.find("content");
    if (!role || *role != "user" || !content) return std::nullopt;
    if (const auto* text = content->as_string()) return marker(*text);
    if (const auto* parts = content->as_array())
        for (const auto& part : *parts)
            if (const auto* text = str(&part, "text"))
                if (auto found = marker(*text)) return found;
    return std::nullopt;
}

} // namespace

std::string call_prompt(std::string_view id, std::string_view tool, json::Object arguments) {
    return std::string(CALL_PREFIX) + json::dump(json::Object{{"id", id}, {"tool", tool}, {"arguments", std::move(arguments)}});
}

std::optional<std::string> completion(std::string_view body) {
    auto request = json::parse(body);
    if (!request) return std::nullopt;
    const auto* model_field = str(&*request, "model");
    std::optional<CallMarker> call;
    if (const auto* messages = request->find("tools") ? request->find("messages") : nullptr; messages && messages->as_array() && !messages->as_array()->empty())
        call = requested_call(messages->as_array()->back());
    json::Value delta = json::Object{{"role", "assistant"}, {"content", DONE_TEXT}};
    if (call) {
        json::Value function = json::Object{{"name", call->tool}, {"arguments", json::dump(json::Value(std::move(call->arguments)))}};
        json::Value sent = json::Object{{"index", 0}, {"id", call->id}, {"type", "function"}, {"function", std::move(function)}};
        delta = json::Object{{"role", "assistant"}, {"tool_calls", json::Array{std::move(sent)}}};
    }
    std::string out;
    for (auto& choice : {json::Value(json::Object{{"index", 0}, {"delta", delta}, {"finish_reason", nullptr}}),
                         json::Value(json::Object{{"index", 0}, {"delta", json::Object{}}, {"finish_reason", call ? "tool_calls" : "stop"}})}) {
        json::Value chunk = json::Object{{"id", "loa-omp-bridge"}, {"object", "chat.completion.chunk"}, {"created", 0},
                                         {"model", model_field ? *model_field : "scripted"}, {"choices", json::Array{choice}}};
        out += "data: " + json::dump(chunk) + "\n\n";
    }
    return out + "data: [DONE]\n\n";
}

namespace {

// The loopback OpenAI-compatible endpoint on 127.0.0.1; requests must carry `Bearer <token>`.
Result<std::unique_ptr<HttpServer>> start_provider(std::string_view token) {
    return HttpServer::start("127.0.0.1", 0, [expected = "Bearer " + std::string(token)](const HttpRequest& request) {
        const auto* auth = request.header("Authorization");
        if (!auth || *auth != expected) return HttpResponse{.status = 401};
        if (request.method != "POST" || !request.path.ends_with("/chat/completions")) return HttpResponse{.status = 404};
        auto stream = completion(request.body);
        if (!stream) return HttpResponse{.status = 400};
        return HttpResponse{.headers = {{"Cache-Control", "no-cache"}}, .body = std::move(*stream), .content_type = "text/event-stream"};
    });
}

} // namespace

// ---- the executor ----

namespace {

using Strand = asio::strand<asio::any_io_executor>;

// What a call waits on: omp's frames, or the response to its prompt (by command id).
struct Ack {
    std::string id;
    rpc::RpcResult<rpc::PromptAck> result;
};
using Wake = std::variant<std::optional<rpc::Incoming>, Ack>;
using Inbox = asio::experimental::channel<void(asio::error_code, Wake)>;

// Forwards every omp frame into the inbox until the stream ends.
Awaitable<void> pump(std::shared_ptr<rpc::Events> events, std::shared_ptr<Inbox> inbox) {
    for (;;) {
        auto frame = co_await events->recv();
        const bool end = !frame;
        auto [ec] = co_await inbox->async_send(asio::error_code{}, Wake(std::move(frame)), asio::as_tuple(asio::use_awaitable));
        if (ec || end) co_return;
    }
}

Result<> write_file(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    if (!out) return fail(Errc::io, "cannot write " + path.string());
    return {};
}

struct Launched {
    rpc::RpcClient rpc;
    rpc::Events events;
    std::unique_ptr<HttpServer> provider;
    json::Array dumped;
};

// Starts omp against the provider and returns `get_state`'s `dumpTools`; `tools` limits omp to those.
Awaitable<Result<Launched>> launch(OmpBridgeConfig config, std::optional<std::vector<std::string>> tools) {
    const std::string token = runtime::text::random_hex(16);
    auto provider = start_provider(token);
    if (!provider) co_return std::unexpected(provider.error());
    const fs::path agent_dir = config.state_dir / "agent";
    std::error_code ec;
    fs::create_directories(agent_dir, ec);
    if (ec) co_return fail(Errc::io, ec.message());
    const fs::path overlay = config.state_dir / "bridge-config.yml";
    for (auto written : {write_file(agent_dir / "models.yml", models_config("http://127.0.0.1:" + std::to_string((*provider)->port()) + "/v1")), write_file(overlay, bridge_config())})
        if (!written) co_return std::unexpected(written.error());

    rpc::SpawnOptions options(config.program);
    options.no_ui = true;
    options.args = {"--no-session", "--no-extensions", "--no-skills", "--no-rules", "--no-context-files", "--no-title", "--offline",
                    "--auto-approve", "--model", std::string(PROVIDER_ID) + "/" + std::string(MODEL_ID), "--config", overlay.string()};
    for (const auto& extra : config.config_overlays) options.args.insert(options.args.end(), {"--config", extra.string()});
    if (tools) options.args.insert(options.args.end(), {"--tools", join(*tools)});
    options.cwd = config.cwd;
    options.env = {{"PI_CODING_AGENT_DIR", agent_dir.string()}, {std::string(TOKEN_ENV), token}};
    options.env.insert(options.env.end(), config.env.begin(), config.env.end());
    for (auto name : INHERITED_SESSION_ENV) options.env_remove.emplace_back(name);
    auto spawned = co_await rpc::RpcClient::spawn(std::move(options));
    if (!spawned) co_return fail(Errc::io, spawned.error().message());
    auto state = co_await spawned->client.request<rpc::SessionState>(rpc::command::GetState{});
    if (!state) co_return fail(Errc::io, state.error().message());
    auto dump = std::ranges::find_if(state->extra, [](const auto& entry) { return entry.first == "dumpTools"; });
    if (dump == state->extra.end() || !dump->second.as_array()) co_return fail(Errc::io, "get_state has no dumpTools");
    co_return Launched{std::move(spawned->client), std::move(spawned->events), std::move(*provider), std::move(*dump->second.as_array())};
}

} // namespace

struct OmpExecutor::Impl {
    Strand strand;
    rpc::RpcClient rpc;
    std::shared_ptr<Inbox> inbox;
    // One call at a time: a slot in this channel is the lock.
    asio::experimental::channel<void(asio::error_code)> lock;
    std::unique_ptr<HttpServer> provider;
    std::uint64_t calls = 0;
    std::size_t history_bytes = 0;

    Impl(Strand strand, rpc::RpcClient rpc, std::unique_ptr<HttpServer> provider)
        : strand(strand), rpc(std::move(rpc)), inbox(std::make_shared<Inbox>(strand, 1024)), lock(strand, 1), provider(std::move(provider)) {}

    ~Impl() {
        rpc.kill();
        asio::post(strand, [inbox = inbox] { inbox->close(); });
    }

    // Runs one tool through a prompt the provider answers with that call; on `strand`.
    Awaitable<ToolResult> run(std::string name, json::Object arguments);
};

Awaitable<ToolResult> OmpExecutor::Impl::run(std::string name, json::Object arguments) {
    co_await asio::this_coro::throw_if_cancelled(false);
    auto [locked] = co_await lock.async_send(asio::error_code{}, asio::as_tuple(asio::use_awaitable));
    if (locked) co_return std::unexpected(std::string("tool call cancelled"));
    struct Unlock {
        asio::experimental::channel<void(asio::error_code)>& lock;
        ~Unlock() { lock.try_receive([](asio::error_code) {}); }
    } unlock{lock};

    if (history_bytes > HISTORY_BUDGET_BYTES) {
        auto fresh = co_await rpc.request(rpc::command::NewSession{});
        if (!fresh) co_return std::unexpected(fresh.error().message());
        history_bytes = 0;
    }
    const std::string call_id = "loa-omp-bridge-call-" + std::to_string(++calls);
    const std::string id = rpc.reserve_id();
    // Spawned so the prompt is sent even if this call is cancelled.
    asio::co_spawn(
        strand,
        [client = rpc, inbox = inbox, id, message = call_prompt(call_id, name, std::move(arguments))]() -> Awaitable<void> {
            auto result = co_await client.request_as<rpc::PromptAck>(id, rpc::command::Prompt{message, {}, std::nullopt});
            co_await inbox->async_send(asio::error_code{}, Wake(Ack{id, std::move(result)}), asio::as_tuple(asio::use_awaitable));
        },
        asio::detached);

    bool acked = false, aborted = false;
    std::optional<ToolOutput> output;
    std::optional<std::string> rejection;
    auto not_run = [&](const std::string& reason) { return "omp ended the turn without running `" + name + "`: " + reason; };
    for (;;) {
        auto cancelled = (co_await asio::this_coro::cancellation_state).cancelled();
        if (!aborted && cancelled != asio::cancellation_type::none) {
            aborted = true;
            co_await asio::this_coro::reset_cancellation_state();
            co_await asio::this_coro::throw_if_cancelled(false);
            auto stopped = co_await rpc.request(rpc::command::Abort{});
            if (!stopped) co_return std::unexpected(stopped.error().message());
        }
        auto [ec, wake] = co_await inbox->async_receive(asio::as_tuple(asio::use_awaitable));
        if (ec == asio::error::operation_aborted) continue;
        if (ec) co_return std::unexpected(std::string("omp exited"));
        if (auto* ack = std::get_if<Ack>(&wake)) {
            if (ack->id != id || acked) continue;
            acked = true;
            if (!ack->result) rejection = ack->result.error().message();
            else if (ack->result->agent_invoked == false) {
                if (output) co_return std::move(*output);
                co_return std::unexpected(not_run("omp handled the prompt without an agent turn"));
            }
            continue;
        }
        auto& incoming = std::get<std::optional<rpc::Incoming>>(wake);
        if (!incoming) co_return std::unexpected(std::string("omp exited"));
        if (auto* exited = std::get_if<rpc::incoming::Exited>(&*incoming)) co_return std::unexpected("omp exited: " + exited->stderr);
        auto* event = std::get_if<rpc::incoming::Event>(&*incoming);
        if (!event) continue;
        if (auto* end = std::get_if<rpc::event::ToolExecutionEnd>(&event->event); end && end->tool_call_id == call_id) {
            output = tool_output(end->result ? &*end->result : nullptr, end->is_error);
            for (const auto& block : output->blocks) {
                const auto* text = std::get_if<TextBlock>(&block);
                history_bytes += text ? text->text.size() : std::get<contracts::ImageBlock>(block).data.size();
            }
        } else if (auto* done = std::get_if<rpc::event::PromptResult>(&event->event); done && done->id == id) {
            if (aborted) co_return std::unexpected(std::string("tool call cancelled"));
            constexpr std::array<std::string_view, 3> STATUS = {"completed", "aborted", "error"};
            const std::string status = "turn " + std::string(STATUS[static_cast<std::size_t>(done->status)]);
            if (output) co_return std::move(*output);
            co_return std::unexpected(rejection ? *rejection : not_run(done->error ? status + ": " + done->error->message : status));
        }
    }
}

namespace {

struct OmpTool final : contracts::DynTool {
    HostToolSpec spec_;
    std::shared_ptr<OmpExecutor> executor;

    OmpTool(HostToolSpec spec, std::shared_ptr<OmpExecutor> executor) : spec_(std::move(spec)), executor(std::move(executor)) {}
    [[nodiscard]] HostToolSpec spec() const override { return spec_; }
    [[nodiscard]] contracts::ToolAnnotations annotations() const override {
        return {.destructive = std::ranges::find(MUTATING_TOOLS, spec_.name) != MUTATING_TOOLS.end()};
    }
    [[nodiscard]] Awaitable<ToolResult> call(const contracts::CallCtx&, json::Value args) const override {
        if (!args.as_object()) return contracts::ready(std::unexpected(std::string("arguments must be a JSON object")));
        return executor->call(spec_.name, std::move(*args.as_object()));
    }
};

} // namespace

OmpExecutor::OmpExecutor(std::unique_ptr<Impl> impl, std::vector<HostToolSpec> tools) : impl_(std::move(impl)), tools_(std::move(tools)) {}
OmpExecutor::~OmpExecutor() = default;

Awaitable<Result<std::shared_ptr<OmpExecutor>>> OmpExecutor::start(OmpBridgeConfig config) {
    Strand strand = asio::make_strand(co_await asio::this_coro::executor);
    auto tools = config.tools;
    auto launched = co_await asio::co_spawn(strand, launch(std::move(config), tools), asio::use_awaitable);
    if (!launched) co_return std::unexpected(std::move(launched).error());
    auto selected = select_tools(launched->dumped, tools);
    if (!selected) co_return std::unexpected(std::move(selected).error());
    auto impl = std::make_unique<Impl>(strand, std::move(launched->rpc), std::move(launched->provider));
    asio::co_spawn(strand, pump(std::make_shared<rpc::Events>(std::move(launched->events)), impl->inbox), asio::detached);
    co_return std::make_shared<OmpExecutor>(std::move(impl), std::move(*selected));
}

contracts::ToolSet OmpExecutor::tool_set() {
    contracts::ToolSet set;
    for (const auto& spec : tools_) set.add(std::make_shared<OmpTool>(spec, shared_from_this()));
    return set;
}

Awaitable<ToolResult> OmpExecutor::call(std::string name, json::Object arguments) {
    // Keeps the executor alive for the call; runs on the session strand, where its channels live.
    auto self = shared_from_this();
    co_return co_await asio::co_spawn(self->impl_->strand, self->impl_->run(std::move(name), std::move(arguments)), asio::use_awaitable);
}

Awaitable<Result<std::vector<HostToolSpec>>> list_omp_tools(OmpBridgeConfig config) {
    Strand strand = asio::make_strand(co_await asio::this_coro::executor);
    auto launched = co_await asio::co_spawn(strand, launch(std::move(config), std::nullopt), asio::use_awaitable);
    if (!launched) co_return std::unexpected(std::move(launched).error());
    std::vector<std::string> names;
    for (const auto& tool : launched->dumped)
        if (const auto* name = str(&tool, "name")) names.push_back(*name);
    launched->rpc.kill();
    co_return select_tools(launched->dumped, names);
}

int run_cli(std::span<const std::string> args) {
    auto config = OmpBridgeConfig::parse(args);
    if (!config) {
        std::cerr << config.error() << "\n" << USAGE << "\n";
        return 2;
    }
    runtime::Executor exec(2);
    auto executor = asio::co_spawn(exec.context(), OmpExecutor::start(std::move(*config)), asio::use_future).get();
    Result<> served = executor ? ToolSetMcp((*executor)->tool_set(), SERVER_NAME).with_instructions(INSTRUCTIONS).serve(exec, STDIN_FILENO, STDOUT_FILENO)
                                   : Result<>(std::unexpected(executor.error()));
    if (!served) {
        std::cerr << "loa omp-bridge: " << served.error().msg << "\n";
        return 1;
    }
    return 0;
}

} // namespace loa::mcp::bridge
