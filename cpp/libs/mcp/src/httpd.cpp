#include "loa/mcp/httpd.hpp"

#include <httplib.h>

#include <algorithm>
#include <cctype>
#include <thread>

namespace loa::mcp::detail {

const std::string* HttpRequest::header(std::string_view name) const {
    for (const auto& [key, value] : headers)
        if (std::ranges::equal(key, name, [](char x, char y) { return std::tolower((unsigned char)x) == std::tolower((unsigned char)y); }))
            return &value;
    return nullptr;
}

namespace {

struct Server final : HttpServer {
    httplib::Server server;
    std::uint16_t bound = 0;
    std::thread thread;

    ~Server() override { stop(); }
    std::uint16_t port() const noexcept override { return bound; }
    void stop() override {
        server.stop();
        if (thread.joinable()) thread.join();
    }
};

} // namespace

std::expected<std::unique_ptr<HttpServer>, std::string> HttpServer::start(const std::string& host, std::uint16_t port, Handler handler) {
    auto s = std::make_unique<Server>();
    auto serve = [handler = std::move(handler)](const httplib::Request& req, httplib::Response& res) {
        HttpRequest request{req.method, req.path, {req.headers.begin(), req.headers.end()}, req.body};
        auto response = handler(request);
        res.status = response.status;
        for (auto& [key, value] : response.headers) res.set_header(key, value);
        if (!response.content_type.empty()) res.set_content(std::move(response.body), response.content_type);
    };
    // Catch-all routes (a pre-routing handler would run before the body is read).
    const std::string any = ".*";
    s->server.Get(any, serve).Post(any, serve).Put(any, serve).Delete(any, serve).Patch(any, serve).Options(any, serve);
    const int bound = port == 0 ? s->server.bind_to_any_port(host) : (s->server.bind_to_port(host, port) ? port : -1);
    if (bound <= 0) return std::unexpected("cannot bind " + host + ":" + std::to_string(port));
    s->bound = static_cast<std::uint16_t>(bound);
    s->thread = std::thread([server = &s->server] { server->listen_after_bind(); });
    s->server.wait_until_ready();
    return s;
}

} // namespace loa::mcp::detail
