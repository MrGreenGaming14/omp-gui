#pragma once
// The MCP server both sides of the interop suite serve: one `echo` tool, as `loa-interop`'s
// `mcp-serve-*` (`cpp/tests/interop/rust/src/mcp.rs`) offers it.

#include <asio/awaitable.hpp>
#include <memory>
#include <string>

#include "loa/contracts/tools.hpp"
#include "loa/mcp/toolkit.hpp"

namespace interop {

struct McpEcho final : loa::contracts::DynTool {
    loa::contracts::HostToolSpec spec() const override {
        return {"echo", "Says the text back", R"({"type":"object","properties":{"text":{"type":"string"}},"required":["text"]})"};
    }
    loa::contracts::ToolAnnotations annotations() const override { return {"Echo", true, false}; }
    loa::contracts::Awaitable<loa::contracts::ToolResult> call(const loa::contracts::CallCtx&, loa::runtime::json::Value args) const override {
        const auto* text = args.find("text");
        co_return loa::contracts::ToolOutput::text(text && text->as_string() ? *text->as_string() : std::string());
    }
};

inline loa::mcp::ToolSetMcp mcp_echo_server() {
    loa::contracts::ToolSet tools;
    tools.add(std::make_shared<McpEcho>());
    return loa::mcp::ToolSetMcp(std::move(tools), "interop").with_instructions("Say things back.");
}

} // namespace interop
