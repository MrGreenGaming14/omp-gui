// Version negotiation and the client/server handshake over stdio and streamable HTTP.

#include <doctest/doctest.h>

#include <asio.hpp>

#include <filesystem>

#include "loa/mcp/manager.hpp"
#include "../src/rpc.hpp"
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

// The tool the test server offers.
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

// The app's client (`Manager`) flow: start, list, call `echo` with "hi", shut down.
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
} // namespace

TEST_CASE("protocol: versions, negotiation and request metadata as rmcp has them") {
    using namespace loa::mcp::rpc;
    CHECK(MODERN == "2026-07-28");
    CHECK(has_initialize("2025-11-25"));
    CHECK_FALSE(has_initialize("2026-07-28"));
    CHECK_FALSE(has_initialize("2099-01-01"));
    CHECK(has_initialize("2020-01-01"));
    CHECK(known("2024-11-05"));
    CHECK_FALSE(known("2099-01-01"));

    CHECK(negotiate("2025-06-18") == "2025-06-18");
    CHECK(negotiate("2026-07-28") == "2025-11-25");
    CHECK(negotiate("2020-01-01") == "2025-11-25");
    CHECK(json::dump(unsupported(1, "2099-01-01")) ==
          R"({"jsonrpc":"2.0","id":1,"error":{"code":-32022,"message":"Unsupported protocol version","data":{"requested":"2099-01-01","supported":["2024-11-05","2025-03-26","2025-06-18","2025-11-25","2026-07-28"]}}})");

    auto meta = json::parse(R"({"io.modelcontextprotocol/protocolVersion":20260728,"io.modelcontextprotocol/clientCapabilities":{}})");
    REQUIRE(meta);
    const std::string missing = "request _meta is missing or has malformed required fields: ";
    CHECK(missing_meta(&*meta) == missing + "io.modelcontextprotocol/protocolVersion");
    CHECK(missing_meta(nullptr) == missing + "io.modelcontextprotocol/protocolVersion, io.modelcontextprotocol/clientCapabilities");

    CHECK(header_value("echo") == "echo");
    CHECK(header_value(" pad") == "=?base64?IHBhZA==?=");
    CHECK(header_value("caf\xc3\xa9") == "=?base64?Y2Fmw6k=?=");
    CHECK(header_value("=?base64?x?=") == "=?base64?PT9iYXNlNjQ/eD89?=");
    auto call = json::parse(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"echo","arguments":{}}})");
    REQUIRE(call);
    CHECK(standard_headers(*call) == std::vector<std::string>{"Mcp-Method: tools/call", "Mcp-Name: echo"});
    auto note = json::parse(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    REQUIRE(note);
    CHECK(standard_headers(*note) == std::vector<std::string>{"Mcp-Method: notifications/initialized"});
}

TEST_CASE("handshake: the stdio client completes a session with each server version") {
    for (const char* version : {"2025-06-18", "2025-11-25", "2026-07-28"}) {
        INFO(version);
        auto dir = loa::runtime::TempDir::create();
        REQUIRE(dir);
        const auto log = dir->path() / "client.jsonl";
        StdioSpec stdio{LOA_MCP_FAKE_SERVER, {}, {{"LOA_MCP_FAKE_VERSION", version}, {"LOA_MCP_FAKE_LOG", log.string()}}, std::nullopt};
        auto spec = ServerSpec::make("fake", stdio);
        REQUIRE(spec);
        run_client(std::move(*spec));
        CHECK(fs::exists(log));
    }
}

TEST_CASE("handshake: the streamable HTTP client completes a session with the server") {
    loa::runtime::Executor exec(2);
    auto served = interop_server().serve_http(exec, "127.0.0.1", 0);
    REQUIRE(served);
    auto http = HttpSpec::make("http://127.0.0.1:" + std::to_string(served->port()) + "/mcp");
    REQUIRE(http);
    auto spec = ServerSpec::make("http", *http);
    REQUIRE(spec);
    run_client(std::move(*spec));
}
