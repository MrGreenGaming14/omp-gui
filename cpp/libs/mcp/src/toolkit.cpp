#include "loa/mcp/toolkit.hpp"

#include <asio.hpp>

#include <unistd.h>

#include <array>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>

#include "loa/mcp/httpd.hpp"
#include "loa/core/base64.hpp"
#include "loa/harness/omp/rpc/frames.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/text.hpp"
#include "rpc.hpp"

namespace loa::mcp {

using namespace rpc;
using contracts::CallCtx;
using contracts::ImageBlock;
using contracts::TextBlock;
using contracts::ToolOutput;

std::optional<contracts::OutputBlock> image(std::string_view data, std::string_view mime) {
    std::string bytes;
    if (!harness::omp::rpc::base64_decode(data, bytes)) return std::nullopt;
    const auto* begin = reinterpret_cast<const std::byte*>(bytes.data());
    return ImageBlock{std::string(mime), std::vector<std::byte>(begin, begin + bytes.size())};
}

Json to_result(const ToolOutput& output) {
    json::Array content;
    for (const auto& block : output.blocks) {
        if (const auto* text = std::get_if<TextBlock>(&block)) {
            content.emplace_back(json::Object{{"type", "text"}, {"text", text->text}});
        } else {
            const auto& img = std::get<ImageBlock>(block);
            const auto* ptr = reinterpret_cast<const std::uint8_t*>(img.data.data());
            content.emplace_back(
                json::Object{{"type", "image"}, {"data", core::base64::encode(std::span(ptr, img.data.size()))}, {"mimeType", img.mime}});
        }
    }
    return json::Object{{"content", std::move(content)}, {"isError", output.is_error}};
}

namespace {

constexpr std::string_view DISCOVER = "server/discover";
// `CARGO_PKG_VERSION` of the Rust crate, reported as the server version.
constexpr std::string_view VERSION = "0.1.0";

// A 2026-07-28 result: `resultType` (and a list's cache hints) ahead of the fields.
Json complete(Json result, bool cacheable) {
    json::Object out{{"resultType", "complete"}};
    if (cacheable) {
        out.emplace_back("ttlMs", 0);
        out.emplace_back("cacheScope", "private");
    }
    if (auto* fields = result.as_object()) std::ranges::move(*fields, std::back_inserter(out));
    return out;
}

// What a request gets: an answer now, or a tool call to run (`modern`: answered in the 2026-07-28 shape).
struct Step {
    std::optional<Json> answer;
    bool call = false;
    bool modern = false;
};

} // namespace

// The server side of a `ToolSetMcp`.
struct ToolSetServer {
    const ToolSetMcp& mcp;

    Json server_info() const { return json::Object{{"name", mcp.name_}, {"version", VERSION}}; }

    Json initialize_result(std::string version) const {
        json::Object result{{"protocolVersion", std::move(version)}, {"capabilities", json::Object{{"tools", json::Object{}}}}, {"serverInfo", server_info()}};
        if (mcp.instructions_) result.emplace_back("instructions", *mcp.instructions_);
        return result;
    }

    Json list_tools() const {
        json::Array out;
        for (const auto& spec : mcp.tools_->specs()) {
            auto schema = json::parse(spec.input_schema);
            const auto* tool = mcp.tools_->get(spec.name);
            const auto hints = tool ? tool->annotations() : contracts::ToolAnnotations{};
            json::Object entry{{"name", spec.name}};
            if (hints.title) entry.emplace_back("title", *hints.title);
            entry.emplace_back("description", spec.description);
            entry.emplace_back("inputSchema", schema && schema->is_object() ? std::move(*schema) : Json(json::Object{}));
            // No hints means MCP's defaults (which assume destructive), not an explicit "safe".
            if (hints != contracts::ToolAnnotations{})
                entry.emplace_back("annotations", json::Object{{"readOnlyHint", hints.read_only}, {"destructiveHint", hints.destructive}});
            out.emplace_back(std::move(entry));
        }
        return json::Object{{"tools", std::move(out)}};
    }

    Json discover(const Json& id) const {
        json::Object result{{"resultType", "complete"}, {"supportedVersions", json::Array(KNOWN.begin(), KNOWN.end())},
                            {"capabilities", json::Object{{"tools", json::Object{}}}}};
        if (mcp.instructions_) result.emplace_back("instructions", *mcp.instructions_);
        result.emplace_back("ttlMs", 0);
        result.emplace_back("cacheScope", "private");
        result.emplace_back("_meta", json::Object{{std::string(META_SERVER_INFO), server_info()}});
        return reply(id, std::move(result));
    }

    Step step(const Json& message, McpLifecycle& lifecycle) const {
        using Phase = McpLifecycle::Phase;
        if (!is_request(message)) {
            if (lifecycle.phase == Phase::Fresh) lifecycle.ended = true; // rmcp ends such a connection
            return {};
        }
        const std::string method = *str(&message, "method");
        const Json& id = *message.find("id");
        const Json* params = message.find("params");
        const Json* meta = request_meta(message);
        const auto* asked = str(params, "protocolVersion");
        const std::string requested_init = asked ? *asked : std::string();

        // Before any lifecycle: `ping`, `initialize`, `server/discover`, or a request whose `_meta` opens one inline.
        if (lifecycle.phase == Phase::Fresh) {
            if (method == "ping") return {reply(id, json::Object{})};
            if (method == "initialize") {
                lifecycle = {Phase::Session, negotiate(requested_init)};
                return {reply(id, initialize_result(lifecycle.version))};
            }
            if (auto missing = missing_meta(meta)) return {failure(id, -32602, *missing)};
            const std::string& version = *meta_version(meta);
            if (method != DISCOVER) {
                if (!known(version)) return {unsupported(id, version)};
                lifecycle = {Phase::Inline, version};
            }
        }

        const std::string* requested = meta_version(meta);
        if (method != "initialize" && requested && !known(*requested)) return {unsupported(id, *requested)};
        const bool requires_meta =
            method != "initialize" && (method == DISCOVER || lifecycle.phase == Phase::Inline || (requested && *requested >= MODERN));
        if (auto missing = requires_meta ? missing_meta(meta) : std::nullopt) return {failure(id, -32602, *missing)};
        // The version this request runs on: its own, else the lifecycle's.
        const std::string version = requested ? *requested : lifecycle.version;
        const bool modern = !version.empty() && version >= MODERN;
        const bool legacy = !requires_meta && (version.empty() || has_initialize(version));

        if (method == "initialize") {
            // rmcp's handler records the client's params as they came, version included.
            if (lifecycle.phase == Phase::Session) lifecycle.version = requested_init;
            return {reply(id, initialize_result(negotiate(requested_init)))};
        }
        if (method == DISCOVER) return {discover(id)};
        if (method == "ping") return {legacy ? reply(id, json::Object{}) : failure(id, -32601, method)}; // 2026-07-28 has no `ping`
        if (method == "tools/list") return {reply(id, modern ? complete(list_tools(), true) : list_tools())};
        if (method == "tools/call") {
            const auto* name = str(params, "name");
            if (!name) return {failure(id, -32602, "missing tool name")};
            if (!mcp.tools_->get(*name)) return {failure(id, -32602, "unknown tool: " + *name)};
            return {std::nullopt, true, modern};
        }
        return {failure(id, -32601, method)};
    }

    contracts::Awaitable<Json> call(Json message, CallCtx ctx, bool modern) const {
        const Json id = *message.find("id");
        const Json* params = message.find("params");
        const auto* arguments = params->find("arguments");
        Json args = arguments && arguments->is_object() ? *arguments : Json(json::Object{});
        auto tools = mcp.tools_;
        auto result = co_await tools->call(ctx, *str(params, "name"), std::move(args));
        auto answer = to_result(result ? std::move(*result) : ToolOutput::error(std::move(result).error()));
        co_return reply(id, modern ? complete(std::move(answer), false) : std::move(answer));
    }
};

contracts::Awaitable<std::optional<Json>> ToolSetMcp::handle(Json message, CallCtx ctx, McpLifecycle& lifecycle) const {
    auto self = *this;
    auto step = ToolSetServer{self}.step(message, lifecycle);
    if (!step.call) co_return std::move(step.answer);
    co_return co_await ToolSetServer{self}.call(std::move(message), std::move(ctx), step.modern);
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

    int out_fd;
    std::mutex mutex;
    std::condition_variable idle;
    std::map<std::string, std::shared_ptr<Call>> calls;
    bool write_failed = false;

    // Writes one line; the lock must be held.
    void write_locked(const Json& message) {
        const std::string line = json::dump(message) + "\n";
        for (std::size_t done = 0; done < line.size() && !write_failed;) {
            const auto n = ::write(out_fd, line.data() + done, line.size() - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) write_failed = true;
            else done += static_cast<std::size_t>(n);
        }
    }

    static void cancel(const std::shared_ptr<Call>& call) {
        call->answered = true;
        asio::post(call->strand, [call] { call->signal.emit(asio::cancellation_type::terminal); });
    }
};

// The answer of one tool call, or the internal error it threw.
contracts::Awaitable<Json> answer_call(contracts::Awaitable<Json> work, Json id) {
    try {
        co_return co_await std::move(work);
    } catch (const std::exception& e) {
        co_return failure(id, -32603, e.what());
    }
}

} // namespace

Result<void> ToolSetMcp::serve(runtime::Executor& exec, int in_fd, int out_fd) const {
    auto state = std::make_shared<StdioState>(out_fd);
    McpLifecycle lifecycle; // advanced only on this thread, message by message
    const ToolSetServer server{*this};
    auto dispatch = [&](Json message) {
        if (lifecycle.phase == McpLifecycle::Phase::Fresh && !is_request(message)) {
            lifecycle.ended = true;
            return;
        }
        if (const auto* method = str(&message, "method"); method && *method == "notifications/cancelled") {
            const auto* request = message.find("params") ? message.find("params")->find("requestId") : nullptr;
            if (!request) return;
            std::scoped_lock lock(state->mutex);
            auto it = state->calls.find(json::dump(*request));
            if (it == state->calls.end() || it->second->answered) return;
            state->write_locked(reply(*request, to_result(ToolOutput::error("tool call cancelled"))));
            StdioState::cancel(it->second);
            return;
        }
        if (!is_request(message)) return; // other notifications and responses need no answer
        auto step = server.step(message, lifecycle);
        if (!step.call) {
            std::scoped_lock lock(state->mutex);
            if (step.answer) state->write_locked(*step.answer);
            return;
        }
        const Json id = *message.find("id");
        const std::string key = json::dump(id);
        auto call = std::make_shared<StdioState::Call>(exec.context());
        {
            std::scoped_lock lock(state->mutex);
            state->calls[key] = call;
        }
        asio::co_spawn(call->strand, answer_call(server.call(std::move(message), {}, step.modern), id),
                       asio::bind_cancellation_slot(call->signal.slot(), [state, call, key](std::exception_ptr, Json answer) {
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
    while (!lifecycle.ended) {
        const auto n = ::read(in_fd, chunk.data(), chunk.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) failed = std::strerror(errno);
        if (n <= 0) break;
        buffer.append(chunk.data(), static_cast<std::size_t>(n));
        std::size_t start = 0;
        for (auto end = buffer.find('\n'); end != std::string::npos && !lifecycle.ended; end = buffer.find('\n', start)) {
            std::string_view line(buffer.data() + start, end - start);
            start = end + 1;
            if (line.ends_with('\r')) line.remove_suffix(1);
            if (line.find_first_not_of(" \t") == std::string_view::npos) continue;
            auto message = json::parse(line);
            if (!message) runtime::log::debug("loa_mcp", "mcp server: unreadable message: " + message.error().message());
            else dispatch(std::move(*message));
        }
        buffer.erase(0, start);
    }

    // The client left: cancel what still runs and wait for it to wind down.
    std::unique_lock lock(state->mutex);
    for (auto& [key, call] : state->calls) StdioState::cancel(call);
    state->idle.wait(lock, [&] { return state->calls.empty(); });
    if (failed) return std::unexpected(Error::bridge("MCP transport error: " + *failed));
    if (lifecycle.ended) return std::unexpected(Error::bridge("MCP transport error: expect initialized request"));
    return {};
}

Result<void> ToolSetMcp::serve_stdio(runtime::Executor& exec) const { return serve(exec, STDIN_FILENO, STDOUT_FILENO); }

struct ToolSetMcpHttp::Impl {
    std::unique_ptr<detail::HttpServer> server;
    std::string url;
};

ToolSetMcpHttp::ToolSetMcpHttp(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ToolSetMcpHttp::~ToolSetMcpHttp() = default;
ToolSetMcpHttp::ToolSetMcpHttp(ToolSetMcpHttp&&) noexcept = default;
ToolSetMcpHttp& ToolSetMcpHttp::operator=(ToolSetMcpHttp&&) noexcept = default;
std::uint16_t ToolSetMcpHttp::port() const noexcept { return impl_ ? impl_->server->port() : 0; }
const std::string& ToolSetMcpHttp::url() const noexcept { return impl_->url; }
void ToolSetMcpHttp::stop() {
    if (impl_) impl_->server->stop();
}

namespace {

detail::HttpResponse json_response(int status, const Json& body) {
    return detail::HttpResponse{.status = status, .body = json::dump(body), .content_type = "application/json"};
}

// rmcp's checks of `MCP-Protocol-Version` against the body; the refusal when they fail.
std::optional<detail::HttpResponse> refuse_versions(const std::string* header, const Json& message) {
    const bool request = is_request(message);
    const std::string* meta = request ? meta_version(request_meta(message)) : nullptr;
    if (header && !meta && !known(*header))
        return detail::HttpResponse{.status = 400, .body = "Bad Request: Unsupported MCP-Protocol-Version: " + *header, .content_type = "text/plain"};
    if (!request) return std::nullopt;
    const Json& id = *message.find("id");
    const std::string method = *str(&message, "method");
    if (method == "initialize") {
        const auto* body = str(message.find("params"), "protocolVersion");
        const std::string asked = body ? *body : std::string();
        if (header && *header != asked)
            return json_response(400, failure(id, -32600, "Invalid Request: MCP-Protocol-Version header (" + *header +
                                                               ") does not match initialize params.protocolVersion (" + asked + ")"));
        return std::nullopt;
    }
    if (!meta) {
        if (method == DISCOVER || (header && *header >= MODERN))
            return json_response(400, failure(id, -32602, "Invalid params: " + missing_meta(request_meta(message)).value_or("")));
        return std::nullopt;
    }
    if (!header) return json_response(400, failure(id, -32020, "request _meta protocolVersion requires MCP-Protocol-Version header"));
    if (*header != *meta)
        return json_response(400, failure(id, -32020, "MCP-Protocol-Version header (" + *header +
                                                           ") does not match request _meta protocolVersion (" + *meta + ")"));
    return std::nullopt;
}

} // namespace

Result<ToolSetMcpHttp> ToolSetMcp::serve_http(runtime::Executor& exec, const std::string& host, std::uint16_t port, HttpAuth auth) const {
    auto handler = [self = *this, context = &exec.context(), auth = std::move(auth)](const detail::HttpRequest& request) {
        CallCtx ctx;
        if (auth) {
            auto admitted = auth(request.headers);
            if (!admitted) return detail::HttpResponse{.status = 401};
            ctx = std::move(*admitted);
        }
        if (request.method == "DELETE") return detail::HttpResponse{.status = 202};
        if (request.method != "POST") return detail::HttpResponse{.status = 405, .headers = {{"Allow", "POST, DELETE"}}};
        auto message = json::parse(request.body);
        if (!message) return json_response(400, failure(nullptr, -32700, "Parse error"));
        const std::string* header = request.header("MCP-Protocol-Version");
        if (auto refused = refuse_versions(header, *message)) return std::move(*refused);
        if (!is_request(*message)) return detail::HttpResponse{.status = 202};
        const bool initialize = *str(&*message, "method") == "initialize";
        // A request with the whole 2026-07-28 `_meta`, or on a version past the handshake, runs without
        // a session; the rest keep the session `initialize` opened (on the header's version).
        const Json* meta = request_meta(*message);
        const std::string* meta_v = meta_version(meta);
        const std::string version = meta_v ? *meta_v : header ? *header : std::string(V_2025_03_26);
        const bool malformed = missing_meta(meta).has_value();
        const bool modern = !initialize && (!malformed || !has_initialize(version));
        McpLifecycle lifecycle;
        if (!initialize && !modern) lifecycle = {McpLifecycle::Phase::Session, header ? *header : std::string(V_2025_03_26)};
        const Json id = *message->find("id");
        std::optional<Json> answer;
        try {
            answer = asio::co_spawn(*context, self.handle(std::move(*message), std::move(ctx), lifecycle), asio::use_future).get();
        } catch (const std::exception& e) {
            answer = failure(id, -32603, e.what());
        }
        detail::HttpResponse response{.body = json::dump(*answer), .content_type = "application/json"};
        if (initialize) response.headers.emplace_back("Mcp-Session-Id", runtime::text::random_hex(16));
        // Off the session, errors map to HTTP statuses; in it they stay 200.
        if (const auto* error = modern ? answer->find("error") : nullptr) {
            const auto code = error->find("code") ? error->find("code")->as_i64().value_or(0) : 0;
            if (code == -32022 || code == -32021 || code == -32020 || (code == -32602 && malformed)) response.status = 400;
            else if (code == -32601) response.status = 404;
        }
        return response;
    };
    auto server = detail::HttpServer::start(host, port, std::move(handler));
    if (!server) return std::unexpected(Error::bridge("MCP transport error: " + server.error()));
    std::string url = "http://" + host + ":" + std::to_string((*server)->port()) + "/mcp";
    return ToolSetMcpHttp(std::make_unique<ToolSetMcpHttp::Impl>(std::move(*server), std::move(url)));
}

} // namespace loa::mcp
