// A `ToolSet` served over MCP: the protocol state machine, newline-delimited stdio, and streamable
// HTTP on cpp-httplib.

#include <asio.hpp>
#include <httplib.h>

#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#include "loa/core/base64.hpp"
#include "loa/mcp/server.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/util.hpp"

namespace loa::mcp {

namespace json = runtime::json;
using Json = json::Value;
using namespace protocol;

// ---- HTTP server ----

const std::string* HttpRequest::header(std::string_view name) const {
    for (const auto& [key, value] : headers)
        if (std::ranges::equal(key, name, [](char x, char y) { return std::tolower((unsigned char)x) == std::tolower((unsigned char)y); }))
            return &value;
    return nullptr;
}

struct HttpServer::Impl {
    httplib::Server server;
    std::thread thread;
};

HttpServer::HttpServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
HttpServer::~HttpServer() { stop(); }

void HttpServer::stop() {
    impl_->server.stop();
    if (impl_->thread.joinable()) impl_->thread.join();
}

Result<std::unique_ptr<HttpServer>> HttpServer::start(const std::string& host, std::uint16_t port, Handler handler) {
    auto impl = std::make_unique<Impl>();
    auto serve = [handler = std::move(handler)](const httplib::Request& req, httplib::Response& res) {
        auto response = handler(HttpRequest{req.method, req.path, {req.headers.begin(), req.headers.end()}, req.body});
        res.status = response.status;
        for (auto& [key, value] : response.headers) res.set_header(key, value);
        if (!response.content_type.empty()) res.set_content(std::move(response.body), response.content_type);
    };
    const std::string any = ".*"; // catch-all routes, so the body is read before the handler runs
    impl->server.Get(any, serve).Post(any, serve).Put(any, serve).Delete(any, serve).Patch(any, serve).Options(any, serve);
    const int bound = port == 0 ? impl->server.bind_to_any_port(host) : (impl->server.bind_to_port(host, port) ? port : -1);
    if (bound <= 0) return fail(Errc::io, "cannot bind " + host + ":" + std::to_string(port));
    impl->thread = std::thread([server = &impl->server] { server->listen_after_bind(); });
    impl->server.wait_until_ready();
    std::unique_ptr<HttpServer> out(new HttpServer(std::move(impl)));
    out->port_ = static_cast<std::uint16_t>(bound);
    return out;
}

// ---- results ----

Json to_result(const contracts::ToolOutput& output) {
    json::Array content;
    for (const auto& block : output.blocks) {
        if (const auto* text = std::get_if<contracts::TextBlock>(&block)) {
            content.emplace_back(json::Object{{"type", "text"}, {"text", text->text}});
        } else {
            const auto& img = std::get<contracts::ImageBlock>(block);
            const auto* ptr = reinterpret_cast<const std::uint8_t*>(img.data.data());
            content.emplace_back(json::Object{{"type", "image"}, {"data", core::base64::encode(std::span(ptr, img.data.size()))}, {"mimeType", img.mime}});
        }
    }
    return json::Object{{"content", std::move(content)}, {"isError", output.is_error}};
}

namespace {

constexpr std::string_view DISCOVER = "server/discover";

const std::string* str(const Json* object, std::string_view key) {
    const auto* value = object ? object->find(key) : nullptr;
    return value ? value->as_string() : nullptr;
}

bool is_request(const Json& message) { return str(&message, "method") && message.find("id"); }

Json reply(const Json& id, Json result) { return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}; }

Json failure(const Json& id, std::int64_t code, std::string message, Json data = {}) {
    json::Object error{{"code", code}, {"message", std::move(message)}};
    if (!data.is_null()) error.emplace_back("data", std::move(data));
    return json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(error)}};
}

const Json* request_meta(const Json& message) {
    const auto* params = message.find("params");
    return params ? params->find("_meta") : nullptr;
}

// "request _meta is missing …"; none when `meta` names a version and the client capabilities.
std::optional<std::string> missing_meta(const Json* meta) {
    const auto* caps = meta ? meta->find(META_CLIENT_CAPS) : nullptr;
    if (str(meta, META_VERSION) && caps && caps->is_object()) return std::nullopt;
    return "request _meta is missing or has malformed required fields: " + std::string(META_VERSION) + ", " + std::string(META_CLIENT_CAPS);
}

// A 2026-07-28 result: `resultType` (and cache hints) ahead of the fields.
Json complete(Json result, bool cacheable) {
    json::Object out{{"resultType", "complete"}};
    if (cacheable) out.insert(out.end(), {{"ttlMs", 0}, {"cacheScope", "private"}});
    if (auto* fields = result.as_object()) std::ranges::move(*fields, std::back_inserter(out));
    return out;
}

// What a request gets: an answer now, or a tool call to run.
struct Step {
    std::optional<Json> answer;
    bool call = false;
    bool modern = false;
};

Json list_tools(const contracts::ToolSet& tools) {
    json::Array out;
    for (const auto& spec : tools.specs()) {
        auto schema = json::parse(spec.input_schema);
        const auto* tool = tools.get(spec.name);
        const auto hints = tool ? tool->annotations() : contracts::ToolAnnotations{};
        json::Object entry{{"name", spec.name}};
        if (hints.title) entry.emplace_back("title", *hints.title);
        entry.emplace_back("description", spec.description);
        entry.emplace_back("inputSchema", schema && schema->is_object() ? std::move(*schema) : Json(json::Object{}));
        if (hints != contracts::ToolAnnotations{}) // no hints means MCP's defaults, not an explicit "safe"
            entry.emplace_back("annotations", json::Object{{"readOnlyHint", hints.read_only}, {"destructiveHint", hints.destructive}});
        out.emplace_back(std::move(entry));
    }
    return json::Object{{"tools", std::move(out)}};
}

// The protocol state machine for one request at `lifecycle`.
Step step(const contracts::ToolSet& tools, const std::string& name, const std::optional<std::string>& instructions, const Json& message,
          McpLifecycle& lifecycle) {
    using Phase = McpLifecycle::Phase;
    const std::string method = *str(&message, "method");
    const Json& id = *message.find("id");
    const Json* params = message.find("params");
    const Json* meta = request_meta(message);
    const std::string* requested = str(meta, META_VERSION);
    const Json server_info = json::Object{{"name", name}, {"version", "0.1.0"}};
    auto with_instructions = [&](json::Object out) {
        if (instructions) out.emplace_back("instructions", *instructions);
        return out;
    };
    if (requested && !known(*requested))
        return {failure(id, -32022, "Unsupported protocol version",
                        json::Object{{"requested", *requested}, {"supported", json::Array(KNOWN.begin(), KNOWN.end())}})};
    if (method == "initialize") {
        const auto* asked = str(params, "protocolVersion");
        const std::string version(asked && known(*asked) && has_initialize(*asked) ? *asked : V_2025_11_25);
        lifecycle = {Phase::Session, version};
        return {reply(id, with_instructions({{"protocolVersion", version}, {"capabilities", json::Object{{"tools", json::Object{}}}},
                                             {"serverInfo", server_info}}))};
    }
    if (method == DISCOVER || (lifecycle.phase == Phase::Fresh && method != "ping")) {
        if (auto missing = missing_meta(meta)) return {failure(id, -32602, *missing)};
    }
    if (method == DISCOVER)
        return {reply(id, with_instructions({{"resultType", "complete"}, {"supportedVersions", json::Array(KNOWN.begin(), KNOWN.end())},
                                             {"capabilities", json::Object{{"tools", json::Object{}}}}, {"ttlMs", 0}, {"cacheScope", "private"},
                                             {"_meta", json::Object{{std::string(META_SERVER_INFO), server_info}}}}))};
    if (lifecycle.phase == Phase::Fresh && method != "ping") lifecycle = {Phase::Inline, *requested};
    const std::string version = requested ? *requested : lifecycle.version;
    const bool modern = !version.empty() && !has_initialize(version);
    if (method == "ping") return {modern ? failure(id, -32601, method) : reply(id, json::Object{})}; // 2026-07-28 has no `ping`
    if (method == "tools/list") return {reply(id, modern ? complete(list_tools(tools), true) : list_tools(tools))};
    if (method == "tools/call") {
        const auto* tool = str(params, "name");
        if (!tool) return {failure(id, -32602, "missing tool name")};
        if (!tools.get(*tool)) return {failure(id, -32602, "unknown tool: " + *tool)};
        return {std::nullopt, true, modern};
    }
    return {failure(id, -32601, method)};
}

contracts::Awaitable<Json> run_call(std::shared_ptr<const contracts::ToolSet> tools, Json message, contracts::CallCtx ctx, bool modern) {
    const Json id = *message.find("id");
    const Json* params = message.find("params");
    const auto* arguments = params->find("arguments");
    Json args = arguments && arguments->is_object() ? *arguments : Json(json::Object{});
    Json answer;
    try {
        auto result = co_await tools->call(ctx, *str(params, "name"), std::move(args));
        answer = to_result(result ? std::move(*result) : contracts::ToolOutput::error(std::move(result).error()));
    } catch (const std::exception& e) {
        co_return failure(id, -32603, e.what());
    }
    co_return reply(id, modern ? complete(std::move(answer), false) : std::move(answer));
}

} // namespace

contracts::Awaitable<std::optional<Json>> ToolSetMcp::handle(Json message, contracts::CallCtx ctx, McpLifecycle& lifecycle) const {
    if (!is_request(message)) co_return std::nullopt;
    auto s = step(*tools_, name_, instructions_, message, lifecycle);
    if (!s.call) co_return std::move(s.answer);
    co_return co_await run_call(tools_, std::move(message), std::move(ctx), s.modern);
}

// ---- stdio ----

namespace {

// Calls in flight on a stdio connection, and the writer they share.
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

    void write_locked(const Json& message) {
        const std::string line = json::dump(message) + "\n";
        for (std::size_t done = 0; done < line.size();) {
            const auto n = ::write(out_fd, line.data() + done, line.size() - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;
            done += static_cast<std::size_t>(n);
        }
    }
    static void cancel(const std::shared_ptr<Call>& call) {
        call->answered = true;
        asio::post(call->strand, [call] { call->signal.emit(asio::cancellation_type::terminal); });
    }
};

} // namespace

Result<> ToolSetMcp::serve(runtime::Executor& exec, int in_fd, int out_fd) const {
    auto state = std::make_shared<StdioState>(out_fd);
    McpLifecycle lifecycle; // advanced only on this thread, message by message
    auto dispatch = [&](Json message) {
        if (const auto* method = str(&message, "method"); method && *method == "notifications/cancelled") {
            const auto* request = message.find("params") ? message.find("params")->find("requestId") : nullptr;
            std::scoped_lock lock(state->mutex);
            auto it = request ? state->calls.find(json::dump(*request)) : state->calls.end();
            if (it == state->calls.end() || it->second->answered) return;
            state->write_locked(reply(*request, to_result(contracts::ToolOutput::error("tool call cancelled"))));
            StdioState::cancel(it->second);
            return;
        }
        if (!is_request(message)) return;
        auto s = step(*tools_, name_, instructions_, message, lifecycle);
        if (!s.call) {
            std::scoped_lock lock(state->mutex);
            state->write_locked(*s.answer);
            return;
        }
        const std::string key = json::dump(*message.find("id"));
        auto call = std::make_shared<StdioState::Call>(exec.context());
        {
            std::scoped_lock lock(state->mutex);
            state->calls[key] = call;
        }
        asio::co_spawn(call->strand, run_call(tools_, std::move(message), {}, s.modern),
                       asio::bind_cancellation_slot(call->signal.slot(), [state, call, key](std::exception_ptr, Json answer) {
                           std::scoped_lock lock(state->mutex);
                           if (!call->answered && !answer.is_null()) state->write_locked(answer);
                           call->answered = true;
                           state->calls.erase(key);
                           state->idle.notify_all();
                       }));
    };

    std::string buffer;
    char chunk[64 * 1024];
    std::optional<std::string> failed;
    for (;;) {
        const auto n = ::read(in_fd, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) failed = std::strerror(errno);
        if (n <= 0) break;
        buffer.append(chunk, static_cast<std::size_t>(n));
        std::size_t start = 0;
        for (auto end = buffer.find('\n'); end != std::string::npos; end = buffer.find('\n', start)) {
            std::string_view line(buffer.data() + start, end - start);
            start = end + 1;
            if (line.find_first_not_of(" \t\r") == std::string_view::npos) continue;
            if (auto message = json::parse(line)) dispatch(std::move(*message));
            else runtime::log::debug("loa_mcp", "mcp server: unreadable message: " + message.error().msg);
        }
        buffer.erase(0, start);
    }
    // The client left: cancel what still runs and wait for it to wind down.
    std::unique_lock lock(state->mutex);
    for (auto& [key, call] : state->calls) StdioState::cancel(call);
    state->idle.wait(lock, [&] { return state->calls.empty(); });
    if (failed) return fail(Errc::io, "MCP transport error: " + *failed);
    return {};
}

// ---- streamable HTTP ----

namespace {

HttpResponse json_response(int status, const Json& body) { return {.status = status, .body = json::dump(body), .content_type = "application/json"}; }

} // namespace

Result<ToolSetMcpHttp> ToolSetMcp::serve_http(runtime::Executor& exec, const std::string& host, std::uint16_t port, HttpAuth auth) const {
    auto handler = [self = *this, context = &exec.context(), auth = std::move(auth)](const HttpRequest& request) {
        contracts::CallCtx ctx;
        if (auth) {
            auto admitted = auth(request.headers);
            if (!admitted) return HttpResponse{.status = 401};
            ctx = std::move(*admitted);
        }
        if (request.method == "DELETE") return HttpResponse{.status = 202};
        if (request.method != "POST") return HttpResponse{.status = 405, .headers = {{"Allow", "POST, DELETE"}}};
        auto message = json::parse(request.body);
        if (!message) return json_response(400, failure(nullptr, -32700, "Parse error"));
        if (!is_request(*message)) return HttpResponse{.status = 202};
        const std::string* header = request.header("MCP-Protocol-Version");
        const std::string* meta = str(request_meta(*message), META_VERSION);
        if (header && !known(*header)) return HttpResponse{.status = 400, .body = "Unsupported MCP-Protocol-Version: " + *header, .content_type = "text/plain"};
        if (meta && (!header || *header != *meta))
            return json_response(400, failure(*message->find("id"), -32020, "MCP-Protocol-Version header must match request _meta protocolVersion"));
        // `initialize` and `_meta` requests start fresh; the rest run in the session `initialize` opened.
        McpLifecycle lifecycle;
        const bool initialize = *str(&*message, "method") == "initialize";
        if (!initialize && !meta) lifecycle = {McpLifecycle::Phase::Session, header ? *header : std::string(V_2025_03_26)};
        const bool modern = lifecycle.phase == McpLifecycle::Phase::Fresh && !initialize;
        auto answer = asio::co_spawn(*context, self.handle(std::move(*message), std::move(ctx), lifecycle), asio::use_future).get();
        HttpResponse response{.body = json::dump(*answer), .content_type = "application/json"};
        if (initialize) response.headers.emplace_back("Mcp-Session-Id", runtime::text::random_hex(16));
        if (const auto* error = modern ? answer->find("error") : nullptr) { // off the session, errors map to HTTP statuses
            const auto code = error->find("code") ? error->find("code")->as_i64().value_or(0) : 0;
            response.status = code == -32601 ? 404 : code == -32602 || (code >= -32022 && code <= -32020) ? 400 : 200;
        }
        return response;
    };
    auto server = HttpServer::start(host, port, std::move(handler));
    if (!server) return std::unexpected(server.error());
    std::string url = "http://" + host + ":" + std::to_string((*server)->port()) + "/mcp";
    return ToolSetMcpHttp(std::move(*server), std::move(url));
}

} // namespace loa::mcp
