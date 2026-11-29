#pragma once

// Internal: JSON field access and line splitting shared by the MCP sources.

#include <string>
#include <string_view>

#include "loa/runtime/json.hpp"

namespace loa::mcp {

inline const std::string* str(const runtime::json::Value* object, std::string_view key) {
    const auto* value = object ? object->find(key) : nullptr;
    return value ? value->as_string() : nullptr;
}

// Splits complete lines off `buffer` (dropping a trailing `\r`), handing each to `line`.
template <typename F>
void each_line(std::string& buffer, F&& line) {
    std::size_t start = 0;
    for (auto nl = buffer.find('\n'); nl != std::string::npos; nl = buffer.find('\n', start)) {
        std::string_view text(buffer.data() + start, nl - start);
        if (text.ends_with('\r')) text.remove_suffix(1);
        line(text);
        start = nl + 1;
    }
    buffer.erase(0, start);
}

} // namespace loa::mcp
