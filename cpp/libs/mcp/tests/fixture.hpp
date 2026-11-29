#pragma once

// Shared by the mcp tests and the fake stdio server: a small `ToolSet` whose tools echo, return an
// image, fail, or (in the child) exit.

#include <asio.hpp>

#include <cstdlib>
#include <functional>
#include <memory>

#include "loa/contracts/tools.hpp"
#include "loa/runtime/json.hpp"

namespace fixture {

namespace json = loa::runtime::json;
using loa::contracts::ToolOutput;

// 1x1 PNG, base64.
inline constexpr const char* PNG = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==";

struct FnTool final : loa::contracts::DynTool {
    std::string name;
    std::function<loa::contracts::ToolResult(const json::Value&)> run;
    FnTool(std::string n, std::function<loa::contracts::ToolResult(const json::Value&)> r) : name(std::move(n)), run(std::move(r)) {}
    loa::contracts::HostToolSpec spec() const override {
        return {name, "the " + name + " tool", R"({"type":"object","properties":{"text":{"type":"string"}}})"};
    }
    loa::contracts::Awaitable<loa::contracts::ToolResult> call(const loa::contracts::CallCtx&, json::Value args) const override {
        return loa::contracts::ready(run(args));
    }
};

inline loa::contracts::ToolSet tools() {
    loa::contracts::ToolSet set;
    set.add(std::make_shared<FnTool>("echo", [](const json::Value& args) -> loa::contracts::ToolResult {
        const auto* text = args.find("text");
        return ToolOutput{{loa::contracts::TextBlock{text && text->as_string() ? *text->as_string() : ""}}, false};
    }));
    set.add(std::make_shared<FnTool>("fail", [](const json::Value&) -> loa::contracts::ToolResult { return std::unexpected("it failed"); }));
    set.add(std::make_shared<FnTool>("exit", [](const json::Value&) -> loa::contracts::ToolResult { std::_Exit(3); }));
    return set;
}

} // namespace fixture
