#pragma once

// A registered MCP server, as the central config stores it.

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/mcp/error.hpp"
#include "loa/runtime/json.hpp"

namespace loa::mcp {

struct StdioSpec {
    std::string command;
    std::vector<std::string> args;
    // Added to the app's own environment.
    std::map<std::string, std::string> env;
    std::optional<std::filesystem::path> cwd;

    // A shell style line such as `TOKEN=abc npx -y "@scope/server"`; leading `NAME=value` words are env.
    [[nodiscard]] static Result<StdioSpec> parse(std::string_view line);
    // The line `parse` reads back into this spec; none when a word holds a NUL byte.
    [[nodiscard]] std::optional<std::string> command_line() const;
    friend bool operator==(const StdioSpec&, const StdioSpec&) = default;
};

struct HttpSpec {
    std::string url;
    std::map<std::string, std::string> headers;

    // `url` trimmed, validated.
    [[nodiscard]] static Result<HttpSpec> make(std::string_view url, std::map<std::string, std::string> headers = {});
    [[nodiscard]] Result<> validate() const;
    friend bool operator==(const HttpSpec&, const HttpSpec&) = default;
};

// Serialized with a `type` tag of `stdio` or `http`.
using Transport = std::variant<StdioSpec, HttpSpec>;

struct ServerSpec {
    std::string name;
    bool enabled = true;
    Transport transport;

    [[nodiscard]] static Result<ServerSpec> make(std::string name, Transport transport);
    // The name, and an HTTP server's url and headers.
    [[nodiscard]] Result<> validate() const;
    // Whether both reach the same server, whatever their names.
    [[nodiscard]] bool same_server(const ServerSpec& other) const;
    // `{"name", "enabled", "type", ...}`; empty lists and maps and an absent `cwd` are skipped.
    [[nodiscard]] runtime::json::Value to_json() const;
    [[nodiscard]] static std::expected<ServerSpec, std::string> from_json(const runtime::json::Value& value);
    friend bool operator==(const ServerSpec&, const ServerSpec&) = default;
};

// Letters, digits, `-`, `_` and `.`: names key the config and prefix tool names.
[[nodiscard]] Result<> validate_name(std::string_view name);
// One `Name: value` header line.
[[nodiscard]] Result<std::pair<std::string, std::string>> parse_header(std::string_view line);
// URLs equal once parsed (host case, default port, empty path); unparsable ones compare as text.
[[nodiscard]] bool same_url(std::string_view a, std::string_view b);

} // namespace loa::mcp
