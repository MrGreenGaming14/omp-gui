// Version negotiation byte for byte against `cpp/tests/golden/mcp/handshake/*`, which
// `cpp/tests/interop/rust` `mcp-capture` recorded from the Rust app (rmcp 3.11): what the Rust
// `ToolSetMcp` answers to each session in `negotiate.requests.jsonl`, what the Rust client and server
// said to each other on stdio (`stdio.*`) and streamable HTTP (`http.jsonl`), and what the Rust client
// sent to servers pinned to 2025-06-18, 2025-11-25 and 2026-07-28 (`client-<version>.jsonl`).

#include <doctest/doctest.h>

#include <asio.hpp>
#include <httplib.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <mutex>
#include <thread>

#include "loa/mcp/manager.hpp"
#include "loa/mcp/protocol.hpp"
#include "loa/mcp/toolkit.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/tempfile.hpp"

using namespace loa::mcp;
namespace contracts = loa::contracts;
namespace fs = std::filesystem;
namespace json = loa::runtime::json;
using namespace std::chrono_literals;

namespace {

constexpr auto LIMIT = 20s;

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in, path.string());
    return {std::istreambuf_iterator<char>(in), {}};
}

std::string golden(std::string_view name) { return read_file(fs::path(LOA_GOLDEN_DIR) / "mcp" / "handshake" / name); }

// Lines of `text`, each ended by '\n'.
std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at < text.size();) {
        const auto end = text.find('\n', at);
        REQUIRE(end != std::string::npos);
        out.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

// Groups of lines, each ended by an empty line.
std::vector<std::vector<std::string>> sessions(const std::string& text) {
    std::vector<std::vector<std::string>> out(1);
    for (auto& line : lines(text)) {
        if (line.empty()) out.emplace_back();
        else out.back().push_back(std::move(line));
    }
    out.pop_back();
    return out;
}

// The tool the capture's Rust servers offer.
struct Echo final : contracts::DynTool {
    contracts::HostToolSpec spec() const override {
        return {"echo", "Says the text back", R"({"type":"object","properties":{"text":{"type":"string"}},"required":["text"]})"};
    }
    contracts::ToolAnnotations annotations() const override { return {"Echo", true, false}; }
    contracts::Awaitable<contracts::ToolResult> call(const contracts::CallCtx&, json::Value args) const override {
        const auto* text = args.find("text");
        co_return contracts::ToolOutput::text(text && text->as_string() ? *text->as_string() : std::string());
    }
};

ToolSetMcp interop_server() {
    contracts::ToolSet tools;
    tools.add(std::make_shared<Echo>());
    return ToolSetMcp(std::move(tools), "interop").with_instructions("Say things back.");
}

std::optional<json::Value> answer(const ToolSetMcp& mcp, json::Value message, McpLifecycle& lifecycle) {
    asio::io_context io;
    std::optional<std::optional<json::Value>> out;
    asio::co_spawn(
        io, [&]() -> contracts::Awaitable<void> { out.emplace(co_await mcp.handle(std::move(message), {}, lifecycle)); },
        asio::detached);
    io.run();
    REQUIRE(out.has_value());
    return *out;
}

bool is_request(const json::Value& message) { return message.find("id") && message.find("method"); }

// The Rust app's client (`Manager`) flow: start, list, call `echo` with "hi", shut down.
void run_client(ServerSpec spec) {
    auto manager = Manager::make(Options{Backoff{10ms, 200ms}, LIMIT});
    REQUIRE(manager);
    const std::string name = spec.name;
    REQUIRE(manager->add(std::move(spec)));
    REQUIRE(manager->start(name));
    auto watch = manager->watch(name);
    REQUIRE(watch);
    auto status = watch->wait_for([](const Status& s) { return s != Status::starting() && s != Status::stopped(); }, LIMIT);
    REQUIRE(status);
    REQUIRE(*status == Status::running());
    auto result = manager->call_tool(name, "echo", model::JsonObject{{"text", "hi"}}, AllowAll());
    REQUIRE_MESSAGE(result, result.error().to_string());
    REQUIRE(result->text());
    CHECK(*result->text() == "hi");
    manager->shutdown();
}

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Headers as the capture records them: lowercase, sorted, without the ones that vary.
json::Value recorded(const std::vector<std::pair<std::string, std::string>>& headers, std::initializer_list<std::string_view> skip) {
    std::vector<std::pair<std::string, std::string>> kept;
    for (const auto& [name, value] : headers) {
        auto key = lower(name);
        if (std::ranges::find(skip, key) != skip.end()) continue;
        kept.emplace_back(key, key == "mcp-session-id" ? "<session>" : value);
    }
    std::ranges::sort(kept);
    json::Array out;
    for (auto& [name, value] : kept) out.emplace_back(json::Array{name, value});
    return out;
}

// The JSON-RPC messages of a response body: SSE `data:` lines or the JSON itself.
std::vector<std::string> payloads(const std::string& body) {
    std::vector<std::string> out;
    if (body.empty()) return out;
    if (body.front() == '{') return {body};
    std::size_t at = 0;
    while (at < body.size()) {
        const auto end = body.find('\n', at);
        const std::string line = body.substr(at, end - at);
        if (line.starts_with("data: {")) out.push_back(line.substr(6));
        if (end == std::string::npos) break;
        at = end + 1;
    }
    return out;
}

} // namespace

TEST_CASE("protocol: versions, negotiation and request metadata as rmcp has them") {
    using namespace protocol;
    CHECK(LATEST == "2026-07-28");
    CHECK(LATEST_WITH_INITIALIZE == "2025-11-25");
    CHECK(has_initialize("2025-11-25"));
    CHECK_FALSE(has_initialize("2026-07-28"));
    CHECK_FALSE(has_initialize("2099-01-01"));
    CHECK(has_initialize("2020-01-01"));
    CHECK(is_known("2024-11-05"));
    CHECK_FALSE(is_known("2099-01-01"));

    CHECK(negotiate("2025-06-18", LATEST, KNOWN_VERSIONS) == "2025-06-18");
    CHECK(negotiate("2026-07-28", LATEST, KNOWN_VERSIONS) == "2025-11-25");
    CHECK(negotiate("2020-01-01", LATEST, KNOWN_VERSIONS) == "2025-11-25");
    CHECK(negotiate("2025-11-25", V_2025_03_26, KNOWN_VERSIONS) == "2025-11-25");
    CHECK(negotiate("2099-01-01", V_2025_03_26, KNOWN_VERSIONS) == "2025-03-26");
    constexpr std::array<std::string_view, 1> modern_only{V_2026_07_28};
    auto refused = negotiate("2026-07-28", LATEST, modern_only);
    REQUIRE_FALSE(refused);
    CHECK(json::dump(refused.error()) ==
          R"({"code":-32022,"message":"Unsupported protocol version","data":{"requested":"2026-07-28","supported":["2026-07-28"]}})");

    auto meta = json::parse(R"({"io.modelcontextprotocol/protocolVersion":20260728,"io.modelcontextprotocol/clientCapabilities":{}})");
    REQUIRE(meta);
    CHECK(missing_required_keys(&*meta) == std::vector<std::string_view>{META_PROTOCOL_VERSION});
    CHECK(missing_required_keys(nullptr) == std::vector<std::string_view>{META_PROTOCOL_VERSION, META_CLIENT_CAPABILITIES});

    CHECK(encode_header_value("echo") == "echo");
    CHECK(encode_header_value(" pad") == "=?base64?IHBhZA==?=");
    CHECK(encode_header_value("caf\xc3\xa9") == "=?base64?Y2Fmw6k=?=");
    CHECK(encode_header_value("=?base64?x?=") == "=?base64?PT9iYXNlNjQ/eD89?=");
    auto call = json::parse(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"echo","arguments":{}}})");
    REQUIRE(call);
    CHECK(standard_request_headers(*call) == std::vector<std::pair<std::string, std::string>>{{"Mcp-Method", "tools/call"}, {"Mcp-Name", "echo"}});
    auto note = json::parse(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    REQUIRE(note);
    CHECK(standard_request_headers(*note) == std::vector<std::pair<std::string, std::string>>{{"Mcp-Method", "notifications/initialized"}});
}

TEST_CASE("handshake: the server answers every negotiation session as the Rust server does") {
    const auto mcp = interop_server();
    const auto requests = sessions(golden("negotiate.requests.jsonl"));
    const auto responses = sessions(golden("negotiate.responses.jsonl"));
    REQUIRE(requests.size() == 12);
    REQUIRE(responses.size() == requests.size());
    for (std::size_t s = 0; s < requests.size(); ++s) {
        McpLifecycle lifecycle;
        std::vector<std::string> answers;
        for (const auto& line : requests[s]) {
            auto message = json::parse(line);
            REQUIRE(message);
            CHECK(json::dump(*message) == line);
            auto reply = answer(mcp, std::move(*message), lifecycle);
            if (reply) answers.push_back(json::dump(*reply));
        }
        INFO("session " << s);
        CHECK(answers == responses[s]);
    }
}

TEST_CASE("handshake: the stdio server answers the Rust client's session byte for byte") {
    loa::runtime::Executor exec(2);
    int in[2], out[2];
    REQUIRE(::pipe(in) == 0);
    REQUIRE(::pipe(out) == 0);
    const auto mcp = interop_server();
    std::promise<Result<void>> done;
    std::thread serving([&] { done.set_value(mcp.serve(exec, in[0], out[1])); });
    std::string sent;
    std::size_t requests = 0;
    for (const auto& line : lines(golden("stdio.client.jsonl"))) {
        sent += line + "\n";
        auto message = json::parse(line);
        REQUIRE(message);
        requests += is_request(*message) ? 1 : 0;
    }
    REQUIRE(::write(in[1], sent.data(), sent.size()) == static_cast<ssize_t>(sent.size()));
    std::string received;
    while (static_cast<std::size_t>(std::ranges::count(received, '\n')) < requests) {
        char chunk[4096];
        const auto n = ::read(out[0], chunk, sizeof chunk);
        REQUIRE(n > 0);
        received.append(chunk, static_cast<std::size_t>(n));
    }
    CHECK(received == golden("stdio.server.jsonl"));
    ::close(in[1]);
    CHECK(done.get_future().get());
    serving.join();
    for (int fd : {in[0], out[0], out[1]}) ::close(fd);
}

TEST_CASE("handshake: the stdio client says what the Rust client says to each server version") {
    for (const char* version : {"2025-06-18", "2025-11-25", "2026-07-28"}) {
        INFO(version);
        auto dir = loa::runtime::TempDir::create();
        REQUIRE(dir);
        const auto log = dir->path() / "client.jsonl";
        StdioSpec stdio{LOA_MCP_FAKE_SERVER, {}, {{"LOA_MCP_FAKE_VERSION", version}, {"LOA_MCP_FAKE_LOG", log.string()}}, std::nullopt};
        auto spec = ServerSpec::make("golden", stdio);
        REQUIRE(spec);
        run_client(std::move(*spec));
        CHECK(read_file(log) == golden(std::string("client-") + version + ".jsonl"));
    }
}

TEST_CASE("handshake: streamable HTTP client and server exchange what the Rust pair does") {
    loa::runtime::Executor exec(2);
    auto served = interop_server().serve_http(exec, "127.0.0.1", 0);
    REQUIRE(served);
    // Records each POST and DELETE on the way to the server, as the capture did.
    std::mutex mutex;
    std::vector<json::Object> records;
    httplib::Server proxy;
    auto forward = [&](const httplib::Request& request, httplib::Response& response) {
        if (request.method == "GET") {
            response.status = 405;
            return;
        }
        std::vector<std::pair<std::string, std::string>> headers(request.headers.begin(), request.headers.end());
        httplib::Headers upstream_headers;
        for (const auto& [name, value] : request.headers) {
            const auto key = lower(name);
            if (key != "host" && key != "content-length" && !key.starts_with("remote_") && !key.starts_with("local_"))
                upstream_headers.emplace(name, value);
        }
        httplib::Client upstream("127.0.0.1", served->port());
        auto reply = request.method == "DELETE" ? upstream.Delete("/mcp", upstream_headers)
                                                : upstream.Post("/mcp", upstream_headers, request.body, "application/json");
        REQUIRE(reply);
        json::Array answers;
        for (auto& payload : payloads(reply->body)) answers.emplace_back(std::move(payload));
        {
            std::scoped_lock lock(mutex);
            records.push_back(json::Object{{"method", request.method},
                                           {"headers", recorded(headers, {"host", "content-length", "remote_addr", "remote_port", "local_addr", "local_port"})},
                                           {"body", request.body},
                                           {"status", reply->status},
                                           {"response", std::move(answers)}});
        }
        response.status = reply->status;
        for (const auto& [name, value] : reply->headers) {
            if (lower(name) == "mcp-session-id") response.set_header(name, value);
        }
        if (!reply->body.empty()) response.set_content(reply->body, reply->get_header_value("Content-Type"));
    };
    proxy.Post("/mcp", forward).Delete("/mcp", forward).Get("/mcp", forward);
    const int port = proxy.bind_to_any_port("127.0.0.1");
    std::thread listening([&] { proxy.listen_after_bind(); });
    proxy.wait_until_ready();

    auto http = HttpSpec::make("http://127.0.0.1:" + std::to_string(port) + "/mcp");
    REQUIRE(http);
    auto spec = ServerSpec::make("golden", *http);
    REQUIRE(spec);
    run_client(std::move(*spec));
    proxy.stop();
    listening.join();

    std::vector<json::Object> expected;
    for (const auto& line : lines(golden("http.jsonl"))) {
        auto entry = json::parse(line);
        REQUIRE(entry);
        json::Array answers;
        for (auto& payload : payloads(*entry->find("response")->as_string())) answers.emplace_back(std::move(payload));
        expected.push_back(json::Object{{"method", *entry->find("method")},
                                        {"headers", *entry->find("headers")},
                                        {"body", *entry->find("body")},
                                        {"status", *entry->find("status")},
                                        {"response", std::move(answers)}});
    }
    REQUIRE(records.size() == expected.size());
    for (std::size_t i = 0; i < records.size(); ++i) CHECK(json::dump(records[i]) == json::dump(expected[i]));
}
