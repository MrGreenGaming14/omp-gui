// Byte-exact checks against `cpp/tests/golden/mcp/wire/*`, written by `cpp/tests/format_golden_gen` from the Rust
// `ToolSetMcp` (rmcp): each `tools/list` and `tools/call` request in `requests.jsonl` must be answered with the bytes
// of the matching `responses.jsonl` line, and each `CallToolResult` there must decode and re-encode to itself.

#include <doctest/doctest.h>

#include <asio.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "loa/mcp/host_tools.hpp"
#include "loa/mcp/model.hpp"
#include "loa/mcp/toolkit.hpp"

using namespace loa::mcp;
namespace contracts = loa::contracts;
namespace fs = std::filesystem;
namespace json = loa::runtime::json;

namespace {

std::vector<std::string> lines(const char* name) {
    std::ifstream in(fs::path(LOA_GOLDEN_DIR) / "mcp" / "wire" / name, std::ios::binary);
    REQUIRE(in);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    std::vector<std::string> out;
    for (std::size_t at = 0; at < text.size();) {
        const auto end = text.find('\n', at);
        REQUIRE(end != std::string::npos);
        out.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

// The generator's tools: fixed answers, schemas and hints.
struct Fixed final : contracts::DynTool {
    std::string name, schema;
    contracts::ToolAnnotations hints;
    contracts::ToolResult answer;
    Fixed(std::string n, std::string s, contracts::ToolAnnotations h, contracts::ToolResult a)
        : name(std::move(n)), schema(std::move(s)), hints(std::move(h)), answer(std::move(a)) {}
    contracts::HostToolSpec spec() const override { return {name, "The " + name + " tool", schema}; }
    contracts::ToolAnnotations annotations() const override { return hints; }
    contracts::Awaitable<contracts::ToolResult> call(const contracts::CallCtx&, json::Value) const override {
        co_return answer;
    }
};

std::vector<std::byte> bytes(std::string_view s) {
    std::vector<std::byte> out;
    for (char c : s) out.push_back(static_cast<std::byte>(c));
    return out;
}

// The answer inside the session the generator's `initialize` (2025-06-18) opened.
std::optional<json::Value> answer(const ToolSetMcp& mcp, json::Value message) {
    asio::io_context io;
    std::optional<std::optional<json::Value>> out;
    McpLifecycle session{McpLifecycle::Phase::Session, "2025-06-18"};
    asio::co_spawn(
        io, [&]() -> contracts::Awaitable<void> { out.emplace(co_await mcp.handle(std::move(message), contracts::CallCtx{}, session)); },
        asio::detached);
    io.run();
    REQUIRE(out.has_value());
    return *out;
}

} // namespace

TEST_CASE("format: tools/list and tools/call answers match the Rust MCP server byte for byte") {
    contracts::ToolSet tools;
    contracts::ToolOutput shot;
    shot.blocks.emplace_back(contracts::TextBlock{"stale tag"});
    shot.blocks.emplace_back(contracts::ImageBlock{"image/png", bytes(std::string_view("\x89PNG\r\n\x1a\nhi", 10))});
    shot.is_error = true;
    tools
        .add(std::make_shared<Fixed>(
            "echo", R"({"type":"object","properties":{"text":{"type":"string","description":"what to say ✓"}},"required":["text"]})",
            contracts::ToolAnnotations{"Echo", true, false}, contracts::ToolOutput::text("hi \"there\"\nline ✓")))
        .add(std::make_shared<Fixed>("shot", R"({"type":"object"})", contracts::ToolAnnotations{std::nullopt, false, true}, shot))
        .add(std::make_shared<Fixed>("fail", "{}", contracts::ToolAnnotations{}, std::unexpected(std::string("boom: no such file"))))
        .add(std::make_shared<Fixed>("titled", R"({"type":"object","properties":{}})",
                                     contracts::ToolAnnotations{"Only a title", false, false}, contracts::ToolOutput{}));
    const ToolSetMcp mcp(std::move(tools), "golden");

    const auto requests = lines("requests.jsonl");
    const auto responses = lines("responses.jsonl");
    REQUIRE(requests.size() == 6);
    REQUIRE(responses.size() == requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i) {
        INFO(requests[i]);
        auto request = json::parse(requests[i]);
        REQUIRE(request.has_value());
        CHECK(json::dump(*request) == requests[i]);
        auto response = answer(mcp, std::move(*request));
        REQUIRE(response.has_value());
        CHECK(json::dump(*response) == responses[i]);
    }
}

TEST_CASE("format: CallToolResult wire objects decode and re-encode byte for byte") {
    std::size_t results = 0;
    for (const auto& line : lines("responses.jsonl")) {
        auto response = json::parse(line);
        REQUIRE(response.has_value());
        const auto* result = response->find("result");
        if (!result || !result->find("content")) continue;
        INFO(line);
        auto decoded = model::CallToolResult::from_json(*result);
        REQUIRE(decoded.has_value());
        CHECK(json::dump(to_result(host_tools::to_output(*decoded))) == json::dump(*result));
        ++results;
    }
    CHECK(results == 4);
}
