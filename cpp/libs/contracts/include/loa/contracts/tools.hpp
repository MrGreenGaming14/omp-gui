#pragma once

// Agent tools the app serves to harnesses (host tools) or over MCP: a JSON Schema plus a
// blocking `run`. An error result reaches the model as a tool error.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"

namespace loa::contracts {

using Json = loa::runtime::json::Value;

struct TextBlock {
    std::string text;
    friend bool operator==(const TextBlock&, const TextBlock&) = default;
};
// `data` is raw bytes, not base64.
struct ImageBlock {
    std::string mime;
    std::vector<std::byte> data;
    friend bool operator==(const ImageBlock&, const ImageBlock&) = default;
};
using OutputBlock = std::variant<TextBlock, ImageBlock>;

struct ToolOutput {
    std::vector<OutputBlock> blocks;
    bool is_error = false;

    [[nodiscard]] static ToolOutput text(std::string text);
    [[nodiscard]] static ToolOutput error(std::string text);
    // The text blocks joined by newlines.
    [[nodiscard]] std::string joined_text() const;
    friend bool operator==(const ToolOutput&, const ToolOutput&) = default;
};

// Who is calling.
struct CallCtx {
    std::string session_id;
};

struct ToolSpec {
    std::string name;
    std::string description;
    std::string input_schema; // JSON Schema text
    bool read_only = false;
    bool destructive = false;
    std::function<Result<ToolOutput>(const CallCtx&, const Json& args)> run;
};

// Runs `name` from `tools` with JSON text `args` (blank means `{}`). Unknown tools, bad JSON and
// `is_error` outputs fail with `invalid_argument`/`rejected`; the message is what the model sees.
[[nodiscard]] Result<ToolOutput> call_tool(std::span<const ToolSpec> tools, const CallCtx& ctx, std::string_view name,
                                           std::string_view args);
[[nodiscard]] const ToolSpec* find_tool(std::span<const ToolSpec> tools, std::string_view name);

// Argument access for `run`: a missing or mistyped field fails with `invalid_argument`.
namespace args {
[[nodiscard]] Result<std::string> string(const Json& json, std::string_view name);
[[nodiscard]] std::optional<std::string> opt_string(const Json& json, std::string_view name);
[[nodiscard]] std::optional<std::int64_t> opt_int(const Json& json, std::string_view name);
[[nodiscard]] std::optional<bool> opt_bool(const Json& json, std::string_view name);
} // namespace args

} // namespace loa::contracts
