#pragma once

#include <functional>
#include <string_view>

namespace loa::mcp {

// Whether a tool of a server may be listed and called: the project toggles, or a peer's grant.
using ToolFilter = std::function<bool(std::string_view server, std::string_view tool)>;
using FnFilter = ToolFilter;

struct AllowAll {
    bool operator()(std::string_view, std::string_view) const noexcept { return true; }
};

} // namespace loa::mcp
