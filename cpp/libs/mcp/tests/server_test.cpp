#include <doctest/doctest.h>

#include <asio.hpp>

#include "fixture.hpp"
#include "loa/mcp/server.hpp"
#include "loa/runtime/executor.hpp"

using namespace loa::mcp;
namespace json = loa::runtime::json;

TEST_CASE("ToolSetMcp::handle") {
    loa::runtime::Executor exec(1);
    const auto mcp = ToolSetMcp(fixture::tools(), "fx").with_instructions("use echo");
    McpLifecycle lifecycle;
    auto send = [&](std::string_view text) -> std::string {
        auto answer = asio::co_spawn(exec.context(), mcp.handle(*json::parse(text), {}, lifecycle), asio::use_future).get();
        return answer ? json::dump(*answer) : "none";
    };
    const std::string meta = R"("_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}})";
    struct Case {
        const char* name;
        std::string request;
        std::string contains;
    };
    const Case cases[] = {
        {"notification", R"({"jsonrpc":"2.0","method":"notifications/initialized"})", "none"},
        {"fresh without meta", R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})", R"("code":-32602)"},
        {"ping", R"({"jsonrpc":"2.0","id":1,"method":"ping"})", R"("result":{})"},
        {"initialize", R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18"}})",
         R"("protocolVersion":"2025-06-18")"},
        {"instructions", R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"x"}})",
         R"("protocolVersion":"2025-11-25","capabilities":{"tools":{}},"serverInfo":{"name":"fx","version":"0.1.0"},"instructions":"use echo")"},
        {"list", R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})", R"("name":"echo")"},
        {"call", R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"echo","arguments":{"text":"yo"}}})",
         R"({"content":[{"type":"text","text":"yo"}],"isError":false})"},
        {"tool error", R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"fail"}})", R"("isError":true)"},
        {"unknown tool", R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"nope"}})", "unknown tool: nope"},
        {"unknown method", R"({"jsonrpc":"2.0","id":6,"method":"prompts/list"})", R"("code":-32601)"},
        {"modern list", R"({"jsonrpc":"2.0","id":7,"method":"tools/list","params":{)" + meta + "}}", R"("resultType":"complete")"},
        {"bad version", R"({"jsonrpc":"2.0","id":8,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"1999-01-01"}}})",
         R"("code":-32022)"},
    };
    for (const auto& c : cases) {
        INFO(c.name);
        const auto answer = send(c.request);
        CHECK_MESSAGE(answer.find(c.contains) != std::string::npos, answer);
    }
    lifecycle = {};
    CHECK(send(R"({"jsonrpc":"2.0","id":1,"method":"server/discover","params":{)" + meta + "}}").find("supportedVersions") != std::string::npos);
    CHECK(lifecycle.phase == McpLifecycle::Phase::Fresh);
    CHECK(send(R"({"jsonrpc":"2.0","id":1,"method":"ping","params":{)" + meta + "}}").find("-32601") != std::string::npos);
}

TEST_CASE("bridge") {
    const auto config = bridge::OmpBridgeConfig::parse(std::vector<std::string>{"--state-dir", "/s", "--cwd", "/c", "--tools", "read,edit", "--config", "/o"});
    REQUIRE(config);
    CHECK(config->tools == std::vector<std::string>{"read", "edit"});
    CHECK(bridge::OmpBridgeConfig::parse(config->args())->args() == config->args());
    CHECK_FALSE(bridge::OmpBridgeConfig::parse(std::vector<std::string>{"--cwd", "/c"}));
    CHECK_FALSE(bridge::OmpBridgeConfig::parse(std::vector<std::string>{"--bogus", "1"}));

    struct Case {
        const char* name;
        std::string body;
        std::optional<std::string> contains;
    };
    const auto prompt = bridge::call_prompt("c1", "read", json::Object{{"path", "a"}});
    const Case cases[] = {
        {"not json", "{", std::nullopt},
        {"no call", R"({"model":"m","tools":[],"messages":[{"role":"user","content":"hello"}]})", R"("content":"Done.")"},
        {"call", R"({"model":"m","tools":[],"messages":[{"role":"user","content":)" + json::dump(json::Value(prompt)) + "}]}",
         R"("tool_calls":[{"index":0,"id":"c1","type":"function","function":{"name":"read","arguments":"{\"path\":\"a\"}"}}])"},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            const auto stream = bridge::completion(c.body);
            REQUIRE(stream.has_value() == c.contains.has_value());
            if (stream) CHECK(stream->find(*c.contains) != std::string::npos);
            if (stream) CHECK(stream->ends_with("data: [DONE]\n\n"));
        }
    }
}
