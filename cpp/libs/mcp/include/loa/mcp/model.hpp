#pragma once

// MCP protocol types the client returns; `from_json` takes the wire object of the MCP spec.

#include <expected>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "loa/runtime/json.hpp"

namespace loa::mcp::model {

using JsonObject = runtime::json::Object;
using Json = runtime::json::Value;

struct Tool {
    std::string name;
    std::optional<std::string> title;
    std::optional<std::string> description;
    JsonObject input_schema;
    // The whole wire object, annotations and output schema included.
    Json raw;

    [[nodiscard]] static std::expected<Tool, std::string> from_json(const Json& value);
    friend bool operator==(const Tool&, const Tool&) = default;
};

struct Resource {
    std::string uri;
    std::string name;
    std::optional<std::string> description;
    std::optional<std::string> mime_type;
    Json raw;

    [[nodiscard]] static std::expected<Resource, std::string> from_json(const Json& value);
    friend bool operator==(const Resource&, const Resource&) = default;
};

struct TextResourceContents {
    std::string uri;
    std::optional<std::string> mime_type;
    std::string text;
    friend bool operator==(const TextResourceContents&, const TextResourceContents&) = default;
};

struct BlobResourceContents {
    std::string uri;
    std::optional<std::string> mime_type;
    std::string blob; // base64
    friend bool operator==(const BlobResourceContents&, const BlobResourceContents&) = default;
};

using ResourceContents = std::variant<TextResourceContents, BlobResourceContents>;

[[nodiscard]] std::expected<ResourceContents, std::string> resource_contents_from_json(const Json& value);

struct CallToolResult {
    // Content blocks as sent, tagged by `type`.
    runtime::json::Array content;
    std::optional<Json> structured_content;
    std::optional<bool> is_error;

    // The text of content block `index` when it is a text block.
    [[nodiscard]] const std::string* text(std::size_t index = 0) const;

    [[nodiscard]] static std::expected<CallToolResult, std::string> from_json(const Json& value);
    friend bool operator==(const CallToolResult&, const CallToolResult&) = default;
};

} // namespace loa::mcp::model
