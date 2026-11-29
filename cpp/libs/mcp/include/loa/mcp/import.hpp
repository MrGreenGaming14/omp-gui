#pragma once

// Reading the MCP server configs of Claude Code, Cursor and Codex. The files are only ever read;
// every entry ends up imported, a duplicate, or unsupported with the reason.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "loa/mcp/spec.hpp"

namespace loa::mcp::import {

using Path = std::filesystem::path;

enum class App : std::uint8_t { Claude, Cursor, Codex };

// One server entry found in a config file: its spec, or why it can't be used.
struct Found {
    App app = App::Claude;
    Path file;
    std::string name;
    std::expected<ServerSpec, std::string> spec;
    friend bool operator==(const Found&, const Found&) = default;
};

// A config file of another app: `mcpServers` of a Claude or Cursor JSON file (with `project`, also
// the local scope servers under `projects.<project>`), or Codex's `[mcp_servers.<name>]` TOML tables.
struct ImportSource {
    App app = App::Claude;
    Path path;
    std::optional<Path> project;

    // The server entries in the file; a missing file has none.
    [[nodiscard]] std::expected<std::vector<Found>, std::string> read() const;
};

[[nodiscard]] inline ImportSource JsonServers(App app, Path path, std::optional<Path> project = std::nullopt) {
    return {app, std::move(path), std::move(project)};
}
[[nodiscard]] inline ImportSource CodexToml(Path path) { return {App::Codex, std::move(path), std::nullopt}; }

// The usual config locations under a home directory and, optionally, a project directory.
[[nodiscard]] std::vector<ImportSource> defaults(const Path& home, const std::optional<Path>& project = std::nullopt);

namespace outcome {
struct Imported {
    ServerSpec spec;
    friend bool operator==(const Imported&, const Imported&) = default;
};
// Already registered (or imported earlier in the run) as `existing`, by name or by reaching the same server.
struct Duplicate {
    std::string existing;
    friend bool operator==(const Duplicate&, const Duplicate&) = default;
};
struct Unsupported {
    std::string reason;
    friend bool operator==(const Unsupported&, const Unsupported&) = default;
};
} // namespace outcome
using Outcome = std::variant<outcome::Imported, outcome::Duplicate, outcome::Unsupported>;

struct ImportEntry {
    App app = App::Claude;
    Path file;
    std::string name;
    Outcome outcome;
    friend bool operator==(const ImportEntry&, const ImportEntry&) = default;
};

// A file that couldn't be read or parsed; the other files still import.
struct FileError {
    Path file;
    std::string message;
    friend bool operator==(const FileError&, const FileError&) = default;
};

struct ImportReport {
    std::vector<ImportEntry> entries;
    std::vector<FileError> file_errors;

    // The specs to register.
    [[nodiscard]] std::vector<ServerSpec> imported() const;
    friend bool operator==(const ImportReport&, const ImportReport&) = default;
};

// Decides the entries the user picked against the `existing` servers.
[[nodiscard]] ImportReport plan_found(std::span<const ServerSpec> existing, std::vector<Found> found);

// Every entry of `files`, and the files that failed.
[[nodiscard]] std::pair<std::vector<Found>, std::vector<FileError>> scan(std::span<const ImportSource> files);

} // namespace loa::mcp::import
