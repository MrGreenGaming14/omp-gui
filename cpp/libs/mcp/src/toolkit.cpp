#include "loa/mcp/toolkit.hpp"

#include <asio.hpp>

#include <unistd.h>

#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>

#include "httpd.hpp"
#include "loa/core/base64.hpp"
#include "loa/mcp/protocol.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/text.hpp"

namespace loa::mcp {

namespace json = loa::runtime::json;
using contracts::CallCtx;
using contracts::ImageBlock;
using contracts::OutputBlock;
using contracts::TextBlock;
using contracts::ToolOutput;

namespace {

// `CARGO_PKG_VERSION` of the Rust crate, reported as the server version.
constexpr std::string_view VERSION = "0.1.0";

// Standard base64 with padding; none on any other byte.
std::optional<std::vector<std::byte>> base64_decode(std::string_view text) {
    static constexpr auto table = [] {
        std::array<int, 256> t{};
        t.fill(-1);
        constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (std::size_t i = 0; i < alphabet.size(); ++i) t[static_cast<unsigned char>(alphabet[i])] = static_cast<int>(i);
        return t;
    }();
    if (text.size() % 4 != 0) return std::nullopt;
    std::vector<std::byte> out;
    out.reserve(text.size() / 4 * 3);
    for (std::size_t i = 0; i < text.size(); i += 4) {
        int v[4];
        int pad = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = text[i + k];
            if (c == '=' && i + 4 == text.size() && k >= 2) {
                v[k] = 0;
                ++pad;
                continue;
            }
            if (pad > 0) return std::nullopt;
            v[k] = table[static_cast<unsigned char>(c)];
            if (v[k] < 0) return std::nullopt;
        }
        const std::uint32_t n = (static_cast<std::uint32_t>(v[0]) << 18) | (static_cast<std::uint32_t>(v[1]) << 12) |
                                (static_cast<std::uint32_t>(v[2]) << 6) | static_cast<std::uint32_t>(v[3]);
        out.push_back(static_cast<std::byte>(n >> 16));
        if (pad < 2) out.push_back(static_cast<std::byte>((n >> 8) & 0xff));
        if (pad < 1) out.push_back(static_cast<std::byte>(n & 0xff));
    }
    return out;
}

json::Value reply(const json::Value& id, json::Value result) {
    return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

json::Value failure(const json::Value& id, std::int64_t code, std::string message) {
    return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"error", json::Object{{"code", code}, {"message", std::move(message)}}}};
}

const std::string* string_field(const json::Value* object, std::string_view key) {
    const auto* value = object ? object->find(key) : nullptr;
    return value ? value->as_string() : nullptr;
}

// An MCP request (`method` and `id`); notifications and responses aren't.
bool is_request(const json::Value& message) { return string_field(&message, "method") && message.find("id"); }

json::Value list_tools(const contracts::ToolSet& tools) {
    json::Array out;
    for (const auto& spec : tools.specs()) {
        auto schema = json::parse(spec.input_schema);
        json::Value input = schema && schema->is_object() ? std::move(*schema) : json::Value(json::Object{});
        const auto* tool = tools.get(spec.name);
        const auto hints = tool ? tool->annotations() : contracts::ToolAnnotations{};
        json::Object entry{{"name", spec.name}};
        if (hints.title) entry.emplace_back("title", *hints.title);
        entry.emplace_back("description", spec.description);
        entry.emplace_back("inputSchema", std::move(input));
        // No hints means MCP's defaults (which assume destructive), not an explicit "safe".
        if (hints != contracts::ToolAnnotations{}) {
            entry.emplace_back("annotations", json::Object{{"readOnlyHint", hints.read_only}, {"destructiveHint", hints.destructive}});
        }
        out.emplace_back(std::move(entry));
    }
    return json::Object{{"tools", std::move(out)}};
}

} // namespace

std::optional<OutputBlock> image(std::string_view data, std::string_view mime) {
    auto bytes = base64_decode(data);
    if (!bytes) return std::nullopt;
    return ImageBlock{std::string(mime), std::move(*bytes)};
}

json::Value to_result(const ToolOutput& output) {
    json::Array content;
    for (const auto& block : output.blocks) {
        if (const auto* text = std::get_if<TextBlock>(&block)) {
            content.emplace_back(json::Object{{"type", "text"}, {"text", text->text}});
        } else {
            const auto& img = std::get<ImageBlock>(block);
            const auto* ptr = reinterpret_cast<const std::uint8_t*>(img.data.data());
            content.emplace_back(json::Object{{"type", "image"}, {"data", core::base64::encode(std::span(ptr, img.data.size()))},
                                              {"mimeType", img.mime}});
        }
    }
    return json::Object{{"content", std::move(content)}, {"isError", output.is_error}};
}

ToolSetMcp::ToolSetMcp(contracts::ToolSet tools, std::string_view name)
    : tools_(std::make_shared<const contracts::ToolSet>(std::move(tools))), name_(name) {}

ToolSetMcp ToolSetMcp::with_instructions(std::string_view text) const {
    ToolSetMcp out = *this;
    out.instructions_ = std::string(text);
    return out;
}

namespace {

constexpr std::string_view DISCOVER = "server/discover";

json::Value supported_versions() {
    json::Array out;
    for (auto version : protocol::KNOWN_VERSIONS) out.emplace_back(std::string(version));
    return out;
}

json::Value error_reply(const json::Value& id, json::Value error) {
    return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(error)}};
}

json::Value unsupported(const json::Value& id, std::string_view requested) {
    return error_reply(id, protocol::unsupported_version(requested, protocol::KNOWN_VERSIONS));
}

// A 2026-07-28 result: `resultType` (and the cache hints a list carries) ahead of the fields.
json::Value complete(json::Value result, bool cacheable) {
    json::Object out{{"resultType", "complete"}};
    if (cacheable) {
        out.emplace_back("ttlMs", 0);
        out.emplace_back("cacheScope", "private");
    }
    if (auto* fields = result.as_object()) {
        for (auto& field : *fields) out.push_back(std::move(field));
    }
    return out;
}

} // namespace

json::Value ToolSetMcp::server_info() const { return json::Object{{"name", name_}, {"version", std::string(VERSION)}}; }

json::Value ToolSetMcp::initialize_result(std::string version) const {
    json::Object result{{"protocolVersion", std::move(version)}, {"capabilities", json::Object{{"tools", json::Object{}}}}, {"serverInfo", server_info()}};
    if (instructions_) result.emplace_back("instructions", *instructions_);
    return result;
}

ToolSetMcp::Step ToolSetMcp::step(const json::Value& message, McpLifecycle& lifecycle) const {
    if (!is_request(message)) {
        // rmcp ends a connection whose first message isn't a request.
        if (lifecycle.phase == McpLifecycle::Phase::Fresh) lifecycle.ended = true;
        return {};
    }
    const std::string method = *string_field(&message, "method");
    const json::Value& id = *message.find("id");
    const json::Value* params = message.find("params");
    const json::Value* meta = protocol::request_meta(message);
    const auto* asked = string_field(params, "protocolVersion");
    const std::string requested_init = asked ? *asked : std::string();

    // Before any lifecycle: `ping`, `initialize`, `server/discover`, or a request whose `_meta` opens
    // the 2026-07-28 lifecycle inline.
    if (lifecycle.phase == McpLifecycle::Phase::Fresh) {
        if (method == "ping") return {reply(id, json::Object{})};
        if (method == "initialize") {
            // The handshake never names a version past it; rmcp's server info defaults to the newest.
            auto version = protocol::negotiate(requested_init, protocol::LATEST, protocol::KNOWN_VERSIONS);
            if (!version) return {error_reply(id, std::move(version).error())};
            lifecycle = {McpLifecycle::Phase::Session, *version};
            return {reply(id, initialize_result(*version))};
        }
        const auto missing = protocol::missing_required_keys(meta);
        if (!missing.empty()) return {failure(id, -32602, protocol::missing_metadata_message(missing))};
        const std::string& version = *protocol::meta_version(meta);
        if (method != DISCOVER) {
            if (!protocol::is_known(version)) return {unsupported(id, version)};
            lifecycle = {McpLifecycle::Phase::Inline, version};
        }
    }

    const std::string* requested = protocol::meta_version(meta);
    if (method != "initialize" && requested && !protocol::is_known(*requested)) return {unsupported(id, *requested)};
    const bool inline_lifecycle = lifecycle.phase == McpLifecycle::Phase::Inline;
    const bool requires_meta = method != "initialize" &&
                               (method == DISCOVER || inline_lifecycle || (requested && *requested >= protocol::V_2026_07_28));
    if (requires_meta) {
        const auto missing = protocol::missing_required_keys(meta);
        if (!missing.empty()) return {failure(id, -32602, protocol::missing_metadata_message(missing))};
    }
    // The version this request runs on: its own, else the lifecycle's.
    const std::string version = requested ? *requested : lifecycle.version;
    const bool modern = !version.empty() && version >= protocol::V_2026_07_28;
    const bool legacy = !requires_meta && (version.empty() || protocol::has_initialize(version));

    if (method == "initialize") {
        auto negotiated = protocol::negotiate(requested_init, protocol::LATEST, protocol::KNOWN_VERSIONS);
        if (!negotiated) return {error_reply(id, std::move(negotiated).error())};
        // rmcp's handler records the client's params as they came, version included.
        if (lifecycle.phase == McpLifecycle::Phase::Session) lifecycle.version = requested_init;
        return {reply(id, initialize_result(*negotiated))};
    }
    if (method == DISCOVER) {
        json::Object result{{"resultType", "complete"}, {"supportedVersions", supported_versions()}, {"capabilities", json::Object{{"tools", json::Object{}}}}};
        if (instructions_) result.emplace_back("instructions", *instructions_);
        result.emplace_back("ttlMs", 0);
        result.emplace_back("cacheScope", "private");
        result.emplace_back("_meta", json::Object{{std::string(protocol::META_SERVER_INFO), server_info()}});
        return {reply(id, std::move(result))};
    }
    // 2026-07-28 has no `ping`.
    if (method == "ping") return {legacy ? reply(id, json::Object{}) : failure(id, -32601, method)};
    if (method == "tools/list") {
        auto result = list_tools(*tools_);
        return {reply(id, modern ? complete(std::move(result), true) : std::move(result))};
    }
    if (method == "tools/call") {
        const auto* name = string_field(params, "name");
        if (!name) return {failure(id, -32602, "missing tool name")};
        if (!tools_->get(*name)) return {failure(id, -32602, "unknown tool: " + *name)};
        return {std::nullopt, true, modern};
    }
    return {failure(id, -32601, method)};
}

contracts::Awaitable<json::Value> ToolSetMcp::call(json::Value message, CallCtx ctx, bool modern) const {
    const json::Value id = *message.find("id");
    const json::Value* params = message.find("params");
    const std::string name = *string_field(params, "name");
    const auto* arguments = params->find("arguments");
    json::Value args = arguments && arguments->is_object() ? *arguments : json::Value(json::Object{});
    auto tools = tools_;
    auto result = co_await tools->call(ctx, name, std::move(args));
    auto answer = to_result(result ? std::move(*result) : ToolOutput::error(std::move(result).error()));
    co_return reply(id, modern ? complete(std::move(answer), false) : std::move(answer));
}

contracts::Awaitable<std::optional<json::Value>> ToolSetMcp::handle(json::Value message, CallCtx ctx, McpLifecycle& lifecycle) const {
    auto step = this->step(message, lifecycle);
    if (!step.call) co_return std::move(step.answer);
    co_return co_await call(std::move(message), std::move(ctx), step.modern);
}

namespace {

// Requests in flight on a stdio connection, and the writer they share.
struct StdioState {
    struct Call {
        explicit Call(asio::io_context& context) : strand(asio::make_strand(context)) {}
        asio::cancellation_signal signal;
        asio::strand<asio::io_context::executor_type> strand;
        bool answered = false;
    };

    explicit StdioState(int out_fd) : out_fd(out_fd) {}

    int out_fd;
    std::mutex mutex;
    std::condition_variable idle;
    std::map<std::string, std::shared_ptr<Call>> calls;
    bool write_failed = false;

    // Writes one line; the lock must be held.
    void write_locked(const json::Value& message) {
        std::string line = json::dump(message);
        line.push_back('\n');
        std::size_t done = 0;
        while (done < line.size() && !write_failed) {
            const auto n = ::write(out_fd, line.data() + done, line.size() - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) write_failed = true;
            else done += static_cast<std::size_t>(n);
        }
    }
};

// The answer of one tool call, or the internal error it threw.
contracts::Awaitable<json::Value> answer_call(contracts::Awaitable<json::Value> work, json::Value id) {
    try {
        co_return co_await std::move(work);
    } catch (const std::exception& e) {
        co_return failure(id, -32603, e.what());
    }
}

} // namespace

Result<void> ToolSetMcp::serve(runtime::Executor& exec, int in_fd, int out_fd) const {
    auto state = std::make_shared<StdioState>(out_fd);
    // Read and advanced only on this thread, message by message.
    McpLifecycle lifecycle;
    auto dispatch = [&](json::Value message) {
        if (lifecycle.phase == McpLifecycle::Phase::Fresh && !is_request(message)) {
            lifecycle.ended = true;
            return;
        }
        const auto* method = string_field(&message, "method");
        if (method && *method == "notifications/cancelled") {
            const auto* request = message.find("params") ? message.find("params")->find("requestId") : nullptr;
            if (!request) return;
            std::scoped_lock lock(state->mutex);
            auto it = state->calls.find(json::dump(*request));
            if (it == state->calls.end() || it->second->answered) return;
            it->second->answered = true;
            state->write_locked(reply(*request, to_result(ToolOutput::error("tool call cancelled"))));
            auto call = it->second;
            asio::post(call->strand, [call] { call->signal.emit(asio::cancellation_type::terminal); });
            return;
        }
        // Other notifications and responses need no answer.
        if (!is_request(message)) return;
        auto step = this->step(message, lifecycle);
        if (!step.call) {
            std::scoped_lock lock(state->mutex);
            if (step.answer) state->write_locked(*step.answer);
            return;
        }
        const json::Value id = *message.find("id");
        const std::string key = json::dump(id);
        auto call = std::make_shared<StdioState::Call>(exec.context());
        {
            std::scoped_lock lock(state->mutex);
            state->calls[key] = call;
        }
        asio::co_spawn(call->strand, answer_call(this->call(std::move(message), {}, step.modern), id),
                       asio::bind_cancellation_slot(call->signal.slot(), [state, call, key](std::exception_ptr, json::Value answer) {
            std::scoped_lock lock(state->mutex);
            if (!call->answered && !answer.is_null()) state->write_locked(answer);
            call->answered = true;
            state->calls.erase(key);
            state->idle.notify_all();
        }));
    };

    std::string buffer;
    std::array<char, 64 * 1024> chunk{};
    std::optional<std::string> failed;
    for (;;) {
        const auto n = ::read(in_fd, chunk.data(), chunk.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            failed = std::strerror(errno);
            break;
        }
        if (n == 0) break;
        buffer.append(chunk.data(), static_cast<std::size_t>(n));
        std::size_t start = 0;
        for (auto end = buffer.find('\n'); end != std::string::npos; end = buffer.find('\n', start)) {
            std::string_view line(buffer.data() + start, end - start);
            start = end + 1;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (line.find_first_not_of(" \t") == std::string_view::npos) continue;
            auto message = json::parse(line);
            if (!message) {
                runtime::log::debug("loa_mcp", "mcp server: unreadable message: " + message.error().message());
                continue;
            }
            dispatch(std::move(*message));
            if (lifecycle.ended) break;
        }
        if (lifecycle.ended) break;
        buffer.erase(0, start);
    }

    // The client left: cancel what still runs and wait for it to wind down.
    std::unique_lock lock(state->mutex);
    for (auto& [key, call] : state->calls) {
        call->answered = true;
        asio::post(call->strand, [call] { call->signal.emit(asio::cancellation_type::terminal); });
    }
    state->idle.wait(lock, [&] { return state->calls.empty(); });
    if (failed) return std::unexpected(Error::bridge("MCP transport error: " + *failed));
    if (lifecycle.ended) return std::unexpected(Error::bridge("MCP transport error: expect initialized request"));
    return {};
}

Result<void> ToolSetMcp::serve_stdio(runtime::Executor& exec) const { return serve(exec, STDIN_FILENO, STDOUT_FILENO); }

ToolSetMcpHttp::ToolSetMcpHttp(std::unique_ptr<detail::HttpServer> server, std::string url)
    : server_(std::move(server)), url_(std::move(url)) {}
ToolSetMcpHttp::~ToolSetMcpHttp() = default;
ToolSetMcpHttp::ToolSetMcpHttp(ToolSetMcpHttp&&) noexcept = default;
ToolSetMcpHttp& ToolSetMcpHttp::operator=(ToolSetMcpHttp&&) noexcept = default;
std::uint16_t ToolSetMcpHttp::port() const noexcept { return server_ ? server_->port() : 0; }
void ToolSetMcpHttp::stop() {
    if (server_) server_->stop();
}

namespace {

detail::HttpResponse json_response(int status, const json::Value& body) {
    return detail::HttpResponse{.status = status, .body = json::dump(body), .content_type = "application/json"};
}

// rmcp's checks of `MCP-Protocol-Version` against the body; the refusal when they fail.
std::optional<detail::HttpResponse> refuse_versions(const detail::HttpRequest& request, const json::Value& message) {
    const std::string* header = request.header("MCP-Protocol-Version");
    const bool is_req = is_request(message);
    const std::string* meta_version = is_req ? protocol::meta_version(protocol::request_meta(message)) : nullptr;
    if (header && !meta_version && !protocol::is_known(*header))
        return detail::HttpResponse{.status = 400, .body = "Bad Request: Unsupported MCP-Protocol-Version: " + *header, .content_type = "text/plain"};
    if (!is_req) return std::nullopt;
    const json::Value& id = *message.find("id");
    const std::string method = *string_field(&message, "method");
    if (method == "initialize") {
        const auto* body = string_field(message.find("params"), "protocolVersion");
        const std::string asked = body ? *body : std::string();
        if (header && *header != asked)
            return json_response(400, failure(id, -32600, "Invalid Request: MCP-Protocol-Version header (" + *header +
                                                               ") does not match initialize params.protocolVersion (" + asked + ")"));
        return std::nullopt;
    }
    if (!meta_version) {
        if (method == "server/discover" || (header && *header >= protocol::V_2026_07_28)) {
            const auto missing = protocol::missing_required_keys(protocol::request_meta(message));
            return json_response(400, failure(id, -32602, "Invalid params: " + protocol::missing_metadata_message(missing)));
        }
        return std::nullopt;
    }
    if (!header) return json_response(400, failure(id, -32020, "request _meta protocolVersion requires MCP-Protocol-Version header"));
    if (*header != *meta_version)
        return json_response(400, failure(id, -32020, "MCP-Protocol-Version header (" + *header +
                                                           ") does not match request _meta protocolVersion (" + *meta_version + ")"));
    return std::nullopt;
}

} // namespace

Result<ToolSetMcpHttp> ToolSetMcp::serve_http(runtime::Executor& exec, const std::string& host, std::uint16_t port,
                                              HttpAuth auth) const {
    auto* context = &exec.context();
    auto handler = [self = *this, context, auth = std::move(auth)](const detail::HttpRequest& request) {
        detail::HttpResponse response;
        CallCtx ctx;
        if (auth) {
            auto admitted = auth(request.headers);
            if (!admitted) return detail::HttpResponse{.status = 401};
            ctx = std::move(*admitted);
        }
        if (request.method == "DELETE") return detail::HttpResponse{.status = 202};
        if (request.method != "POST") {
            response.status = 405;
            response.headers.emplace_back("Allow", "POST, DELETE");
            return response;
        }
        auto message = json::parse(request.body);
        if (!message) return json_response(400, failure(nullptr, -32700, "Parse error"));
        if (auto refused = refuse_versions(request, *message)) return std::move(*refused);
        if (!is_request(*message)) return detail::HttpResponse{.status = 202};
        const std::string method = *string_field(&*message, "method");
        const bool initialize = method == "initialize";
        // A request with the whole 2026-07-28 `_meta`, or on a version past the handshake, runs
        // without a session; the rest keep the session `initialize` opened (on the header's version).
        const json::Value* meta = protocol::request_meta(*message);
        const std::string* header = request.header("MCP-Protocol-Version");
        const std::string* meta_version = protocol::meta_version(meta);
        const std::string version = meta_version ? *meta_version : header ? *header : std::string(protocol::V_2025_03_26);
        const bool malformed = !protocol::missing_required_keys(meta).empty();
        const bool modern = !initialize && (!malformed || !protocol::has_initialize(version));
        McpLifecycle lifecycle;
        if (!initialize && !modern) lifecycle = {McpLifecycle::Phase::Session, header ? *header : std::string(protocol::V_2025_03_26)};
        const json::Value id = *message->find("id");
        std::optional<json::Value> answer;
        try {
            answer = asio::co_spawn(*context, self.handle(std::move(*message), std::move(ctx), lifecycle), asio::use_future).get();
        } catch (const std::exception& e) {
            answer = failure(id, -32603, e.what());
        }
        if (initialize) response.headers.emplace_back("Mcp-Session-Id", runtime::text::random_hex(16));
        // Off the session, errors map to HTTP statuses; in it they stay 200.
        if (const auto* error = modern ? answer->find("error") : nullptr) {
            const auto code = error->find("code") ? error->find("code")->as_i64().value_or(0) : 0;
            if (code == -32022 || code == -32021 || code == -32020 || (code == -32602 && malformed)) response.status = 400;
            else if (code == -32601) response.status = 404;
        }
        response.body = json::dump(*answer);
        response.content_type = "application/json";
        return response;
    };
    auto server = detail::HttpServer::start(host, port, std::move(handler));
    if (!server) return std::unexpected(Error::bridge("MCP transport error: " + server.error()));
    std::string url = "http://" + host + ":" + std::to_string((*server)->port()) + "/mcp";
    return ToolSetMcpHttp(std::move(*server), std::move(url));
}

} // namespace loa::mcp
