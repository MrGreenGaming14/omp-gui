#pragma once

// Shared by the mcp tests and the fake stdio server: a few tools that tools echo, return an
// image, fail, or (in the child) exit.

#include <cstdlib>
#include <functional>
#include <memory>
#include <vector>

#include "loa/contracts/tools.hpp"
#include "loa/runtime/json.hpp"

namespace fixture {

namespace json = loa::runtime::json;
using loa::contracts::ToolOutput;

// 1x1 PNG, base64.
inline constexpr const char* PNG = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==";

// A tool named `name` with a `text` argument that runs `run`.
inline loa::contracts::ToolSpec tool(std::string name, std::function<loa::Result<ToolOutput>(const json::Value&)> run) {
    return {.name = name,
            .description = "the " + name + " tool",
            .input_schema = R"({"type":"object","properties":{"text":{"type":"string"}}})",
            .run = [run = std::move(run)](const loa::contracts::CallCtx&, const json::Value& args) { return run(args); }};
}

inline std::vector<loa::contracts::ToolSpec> tools() {
    return {
        tool("echo",
             [](const json::Value& args) -> loa::Result<ToolOutput> {
                 const auto* text = args.find("text");
                 return ToolOutput{{loa::contracts::TextBlock{text && text->as_string() ? *text->as_string() : ""}}, false};
             }),
        tool("fail", [](const json::Value&) -> loa::Result<ToolOutput> { return loa::fail(loa::Errc::rejected, "it failed"); }),
        tool("exit", [](const json::Value&) -> loa::Result<ToolOutput> { std::_Exit(3); }),
    };
}

} // namespace fixture
