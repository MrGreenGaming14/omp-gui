#include "loa/surfaces/hub/endpoint.hpp"

#include <asio.hpp>
#include <asio/use_future.hpp>

#include <algorithm>
#include <array>
#include <optional>

#include "loa/core/base64.hpp"
#include "loa/mcp/httpd.hpp"
#include "loa/mcp/toolkit.hpp"
#include "loa/runtime/text.hpp"
#include "loa/surfaces/browser/server.hpp"
#include "loa/surfaces/docs/server.hpp"
#include "loa/surfaces/hub/mcp.hpp"
#include "loa/surfaces/hub/service.hpp"
#include "loa/surfaces/hub/tools.hpp"
#include "loa/surfaces/vnc/vnc.hpp"

namespace loa::surfaces::hub {

namespace json = loa::runtime::json;
using contracts::Awaitable;
using contracts::CallCtx;

namespace {

constexpr std::array<std::string_view, 3> SERVERS = {browser::SERVER_NAME, docs::SERVER_NAME, vnc::SERVER_NAME};

// rmcp's `ErrorData::resource_not_found` and `internal_error` codes.
constexpr std::int64_t RESOURCE_NOT_FOUND = -32002;
constexpr std::int64_t INTERNAL_ERROR = -32603;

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

// One built-in surface server: its scoped `ToolSetMcp` plus its surfaces as resources.
struct Scoped {
    mcp::ToolSetMcp tools;
    std::shared_ptr<SurfaceHub> hub;
    std::string scope;

    Awaitable<json::Value> list_resources(json::Value id) const {
        json::Array resources;
        for (const auto& l : co_await hub->list())
            if (l.info.uri.server() == scope) resources.push_back(resource(l.info));
        co_return reply(id, json::Object{{"resources", std::move(resources)}});
    }

    // A document surface's file, or a pixel surface's current picture as PNG.
    Awaitable<json::Value> read_resource(json::Value id, const json::Value* params) const {
        const auto* text = string_field(params, "uri");
        const std::string requested = text ? *text : std::string();
        auto uri = cs::SurfaceUri::parse(requested);
        if (!uri || uri->server() != scope) co_return failure(id, RESOURCE_NOT_FOUND, requested);
        auto opened = co_await hub->open(*uri);
        if (!opened) co_return failure(id, RESOURCE_NOT_FOUND, requested);
        std::string mime = "image/png";
        cs::Bytes data;
        if (opened->info.mode == cs::SurfaceMode::Document) {
            auto document = co_await opened->surface->document();
            if (!document) co_return failure(id, INTERNAL_ERROR, document.error().message());
            mime = std::move(document->mime);
            data = std::move(document->data);
        } else {
            auto png = co_await opened->surface->screenshot();
            if (!png) co_return failure(id, INTERNAL_ERROR, png.error().message());
            data = std::move(*png);
        }
        json::Object contents{{"uri", requested}, {"mimeType", std::move(mime)}, {"blob", core::base64::encode(data)}};
        co_return reply(id, json::Object{{"contents", json::Array{std::move(contents)}}});
    }

    // Answers one JSON-RPC request: resources here, everything else from the tool server.
    Awaitable<json::Value> handle(json::Value message) const {
        const std::string method = *string_field(&message, "method");
        const json::Value id = *message.find("id");
        if (method == "resources/list") co_return co_await list_resources(id);
        if (method == "resources/read") co_return co_await read_resource(id, message.find("params"));
        // Each POST stands alone: `initialize` opens the session, the rest run inside one.
        mcp::McpLifecycle lifecycle;
        if (method != "initialize") lifecycle.phase = mcp::McpLifecycle::Phase::Session;
        auto answer = co_await tools.handle(std::move(message), CallCtx{}, lifecycle);
        json::Value out = answer ? std::move(*answer) : failure(id, INTERNAL_ERROR, "no answer");
        // The tool server declares tools; this one also declares resources.
        if (auto* top = method == "initialize" ? out.as_object() : nullptr)
            for (auto& [key, result] : *top)
                if (auto* fields = key == "result" ? result.as_object() : nullptr)
                    for (auto& [name, capabilities] : *fields)
                        if (name == "capabilities") capabilities.set("resources", json::Object{});
        co_return out;
    }
};

} // namespace

struct McpEndpoint::Impl {
    std::string base;
    std::string token;
    std::unique_ptr<mcp::detail::HttpServer> server;
};

McpEndpoint::McpEndpoint(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
McpEndpoint::~McpEndpoint() = default;
McpEndpoint::McpEndpoint(McpEndpoint&&) noexcept = default;
McpEndpoint& McpEndpoint::operator=(McpEndpoint&&) noexcept = default;

Awaitable<std::expected<McpEndpoint, loa::Error>> McpEndpoint::start(std::shared_ptr<SurfaceTools> tools) {
    using mcp::detail::HttpResponse;
    const auto executor = co_await asio::this_coro::executor;
    auto impl = std::make_unique<Impl>();
    impl->token = runtime::text::random_hex(24);
    std::vector<std::pair<std::string, Scoped>> routes;
    const auto& hub = tools->hub();
    for (const auto scope : SERVERS)
        routes.emplace_back("/" + std::string(scope),
                            Scoped{mcp::ToolSetMcp(tool_set(hub, scope), std::string(SERVER_PREFIX) + std::string(scope)), hub, std::string(scope)});
    auto serve = [routes = std::move(routes), expected = "Bearer " + impl->token, executor](const mcp::detail::HttpRequest& req) {
        const auto* auth = req.header("Authorization");
        if (!auth || *auth != expected) return HttpResponse{.status = 401};
        const auto route = std::ranges::find_if(routes, [&](const auto& r) { return r.first == req.path; });
        if (route == routes.end()) return HttpResponse{.status = 404};
        if (req.method == "DELETE") return HttpResponse{};
        if (req.method != "POST") return HttpResponse{.status = 405, .headers = {{"Allow", "POST, DELETE"}}};
        auto message = json::parse(req.body);
        if (!message) return HttpResponse{.status = 400, .body = json::dump(failure(nullptr, -32700, "Parse error")), .content_type = "application/json"};
        if (!string_field(&*message, "method") || !message->find("id")) return HttpResponse{.status = 202};
        HttpResponse res{.content_type = "application/json"};
        if (*string_field(&*message, "method") == "initialize") res.headers.emplace_back("Mcp-Session-Id", runtime::text::random_hex(16));
        const json::Value id = *message->find("id");
        try {
            res.body = json::dump(asio::co_spawn(executor, route->second.handle(std::move(*message)), asio::use_future).get());
        } catch (const std::exception& e) {
            res.body = json::dump(failure(id, INTERNAL_ERROR, e.what()));
        }
        return res;
    };
    auto server = mcp::detail::HttpServer::start("127.0.0.1", 0, std::move(serve));
    if (!server) co_return std::unexpected(loa::Error(loa::ErrorCode::io, "cannot bind 127.0.0.1:0"));
    impl->base = "http://127.0.0.1:" + std::to_string((*server)->port());
    impl->server = std::move(*server);
    co_return McpEndpoint(std::move(impl));
}

std::string McpEndpoint::url(std::string_view server) const { return impl_->base + "/" + std::string(server); }

const std::string& McpEndpoint::token() const noexcept { return impl_->token; }

std::vector<contracts::McpServerSpec> McpEndpoint::specs() const {
    std::vector<contracts::McpServerSpec> out;
    for (const auto server : SERVERS)
        out.push_back({std::string(SERVER_PREFIX) + std::string(server), contracts::McpHttp{url(server), {{"Authorization", "Bearer " + impl_->token}}}});
    return out;
}

} // namespace loa::surfaces::hub
