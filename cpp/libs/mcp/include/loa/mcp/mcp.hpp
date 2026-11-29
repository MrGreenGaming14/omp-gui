#pragma once

// The MCP client side: server specs, imports from other apps, and the `Manager` running the
// registered servers (stdio children and streamable HTTP), persisted in the central config.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/contracts/output.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"
#include "loa/settings/app/store.hpp"

namespace loa::mcp {

using loa::Result;
using Json = runtime::json::Value;
using JsonObject = runtime::json::Object;

// ---- specs ----

struct StdioSpec {
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env; // on top of the app's environment
    std::optional<std::filesystem::path> cwd;

    // A shell style line such as `TOKEN=abc npx -y "@scope/server"`; leading `NAME=value` words are env.
    [[nodiscard]] static Result<StdioSpec> parse(std::string_view line);
    // The line `parse` reads back; none when a word holds a NUL byte.
    [[nodiscard]] std::optional<std::string> command_line() const;
    friend bool operator==(const StdioSpec&, const StdioSpec&) = default;
};

struct HttpSpec {
    std::string url;
    std::map<std::string, std::string> headers;

    [[nodiscard]] static Result<HttpSpec> make(std::string_view url, std::map<std::string, std::string> headers = {});
    // http(s) with a host; headers well formed and not the ones the client sets itself.
    [[nodiscard]] Result<> validate() const;
    friend bool operator==(const HttpSpec&, const HttpSpec&) = default;
};

using Transport = std::variant<StdioSpec, HttpSpec>;

struct ServerSpec {
    std::string name;
    bool enabled = true;
    Transport transport;

    [[nodiscard]] static Result<ServerSpec> make(std::string name, Transport transport);
    [[nodiscard]] Result<> validate() const;
    // Whether both reach the same server, whatever their names.
    [[nodiscard]] bool same_server(const ServerSpec& other) const;
    // The central config entry and session spec forms (a stdio `cwd` is dropped) and back.
    [[nodiscard]] settings::app::McpServer to_config() const;
    [[nodiscard]] contracts::McpServerSpec session_spec() const;
    [[nodiscard]] static ServerSpec from_config(std::string_view name, const settings::app::McpServer& server);
    friend bool operator==(const ServerSpec&, const ServerSpec&) = default;
};

// Letters, digits, `-`, `_` and `.`: names key the config and prefix tool names.
[[nodiscard]] Result<> validate_name(std::string_view name);
// One `Name: value` header line.
[[nodiscard]] Result<std::pair<std::string, std::string>> parse_header(std::string_view line);
// URLs equal once parsed (host case, default port); unparsable ones compare as text.
[[nodiscard]] bool same_url(std::string_view a, std::string_view b);

// ---- protocol values ----

namespace model {

struct Tool {
    std::string name;
    std::optional<std::string> title;
    std::optional<std::string> description;
    JsonObject input_schema;
    Json raw; // the whole wire object
    [[nodiscard]] static Result<Tool> from_json(const Json& value);
    friend bool operator==(const Tool&, const Tool&) = default;
};

struct Resource {
    std::string uri;
    std::string name;
    std::optional<std::string> description;
    std::optional<std::string> mime_type;
    Json raw;
    [[nodiscard]] static Result<Resource> from_json(const Json& value);
    friend bool operator==(const Resource&, const Resource&) = default;
};

struct ResourceContents {
    std::string uri;
    std::optional<std::string> mime_type;
    std::string data;    // the text, or base64 when `blob`
    bool blob = false;
    [[nodiscard]] static Result<ResourceContents> from_json(const Json& value);
    friend bool operator==(const ResourceContents&, const ResourceContents&) = default;
};

struct CallToolResult {
    runtime::json::Array content; // blocks as sent, tagged by `type`
    std::optional<Json> structured_content;
    bool is_error = false;
    [[nodiscard]] static Result<CallToolResult> from_json(const Json& value);
    // What a model can read: images decoded, other blocks as placeholders; structured content when there is nothing else.
    [[nodiscard]] contracts::ToolOutput to_output() const;
    friend bool operator==(const CallToolResult&, const CallToolResult&) = default;
};

} // namespace model

// Whether a tool of a server may be listed and called: the project toggles, or a peer's grant.
using ToolFilter = std::function<bool(std::string_view server, std::string_view tool)>;
struct AllowAll {
    bool operator()(std::string_view, std::string_view) const noexcept { return true; }
};
// The MCP tool toggles of one project.
[[nodiscard]] ToolFilter project_filter(settings::app::ProjectSettings settings);
// Claude Code's `mcp__server__tool`.
[[nodiscard]] std::string harness_tool_name(std::string_view server, std::string_view tool);
// Built in tools as they are, MCP tools as `harness_tool_name`s.
[[nodiscard]] std::vector<std::string> session_disabled_tools(const settings::app::ProjectSettings& settings);
// `server__tool` with characters model APIs refuse replaced by `_`.
[[nodiscard]] std::string host_tool_name(std::string_view server, std::string_view tool);
// The `surface://` uri a resource declares, if it is a surface.
[[nodiscard]] std::optional<contracts::surface::SurfaceUri> surface_uri(const model::Resource& resource);

// ---- imports from Claude Code, Cursor and Codex (files are only read) ----

namespace import {

enum class App : std::uint8_t { Claude, Cursor, Codex };

// One server entry of a config file: its spec, or why it can't be used.
struct Found {
    App app = App::Claude;
    std::filesystem::path file;
    std::string name;
    std::expected<ServerSpec, std::string> spec;
    friend bool operator==(const Found&, const Found&) = default;
};

// `mcpServers` of a Claude/Cursor JSON file (with `project`, also `projects.<project>.mcpServers`),
// or Codex's `[mcp_servers.<name>]` TOML tables.
struct Source {
    App app = App::Claude;
    std::filesystem::path path;
    std::optional<std::filesystem::path> project;
    // A missing file has no entries.
    [[nodiscard]] Result<std::vector<Found>> read() const;
};

// The usual config locations under a home directory and, optionally, a project directory.
[[nodiscard]] std::vector<Source> defaults(const std::filesystem::path& home, const std::optional<std::filesystem::path>& project = {});

enum class Outcome : std::uint8_t { imported, duplicate, unsupported };
struct Entry {
    Found found;
    Outcome outcome = Outcome::unsupported;
    std::string detail; // the existing server's name, or why it's unsupported
};
struct Report {
    std::vector<Entry> entries;
    std::vector<std::pair<std::filesystem::path, std::string>> file_errors; // files that failed; the rest still import
    [[nodiscard]] std::vector<ServerSpec> imported() const;
};

// Every entry of `files`, plus the files that failed.
[[nodiscard]] Report scan(std::span<const Source> files);
// Decides the picked entries against the `existing` servers: same name or same server is a duplicate.
[[nodiscard]] Report plan(std::span<const ServerSpec> existing, std::vector<Found> found);

} // namespace import

// ---- running servers ----

// Restart delay: doubles per failure up to `max`; a connection that stayed up `max` resets it.
struct Backoff {
    std::chrono::milliseconds initial{500};
    std::chrono::milliseconds max{30'000};
    [[nodiscard]] std::chrono::milliseconds delay(std::uint32_t attempt) const;
};

struct Options {
    Backoff backoff;
    std::chrono::milliseconds connect_timeout{30'000}; // reaching a server and finishing the handshake
};

struct Status {
    // `stopped`: disabled, stopped or shut down. `error`: the start failed or the server went away.
    enum class Kind : std::uint8_t { starting, running, stopped, error };
    Kind kind = Kind::stopped;
    std::string message; // `error` only
    friend bool operator==(const Status&, const Status&) = default;
};

struct Event {
    enum class Kind : std::uint8_t { status, tools_changed, resources_changed, removed };
    Kind kind = Kind::status;
    std::string server;
    Status status; // `status` only
    friend bool operator==(const Event&, const Event&) = default;
};
using EventSink = std::function<void(const Event&)>;

struct ToolView {
    model::Tool tool;
    bool allowed = false;
};
struct ServerView {
    ServerSpec spec;
    Status status;
    std::vector<ToolView> tools;
};

// Runs the registered servers: each enabled one has a supervisor thread keeping it connected and
// restarting it with backoff. Calls block the calling thread. With a config store, the server list
// is loaded from and saved to its `mcp_servers` table. Copies share the same servers.
class Manager {
  public:
    [[nodiscard]] static Manager make(Options options = {}, std::optional<settings::app::ConfigStore> store = {});

    // Called on supervisor threads for each event, after it happened.
    void subscribe(EventSink sink) const;

    // Registers (and saves) a server, started when enabled.
    [[nodiscard]] Result<> add(ServerSpec spec) const;
    // Checks `spec` answers (`probe`) before `add`/`replace`; returns its tools.
    [[nodiscard]] Result<std::vector<model::Tool>> install(ServerSpec spec, std::string_view replacing = {}) const;
    [[nodiscard]] Result<> remove(std::string_view name) const;
    // Swaps the server `name` for `spec`, which may carry a new name.
    [[nodiscard]] Result<> replace(std::string_view name, ServerSpec spec) const;
    // Saved; starts or stops it.
    [[nodiscard]] Result<> set_enabled(std::string_view name, bool enabled) const;
    // Stops and starts now, skipping any pending backoff.
    [[nodiscard]] Result<> restart(std::string_view name) const;
    // Adds the entries `plan` imports.
    [[nodiscard]] Result<import::Report> import_found(std::vector<import::Found> found) const;
    // Stops every server and waits for the children to exit.
    void shutdown() const;

    [[nodiscard]] std::vector<ServerSpec> specs() const; // sorted by name
    [[nodiscard]] std::optional<Status> status(std::string_view name) const;
    // Waits until `wanted` holds for `name`; none on timeout or unknown server.
    [[nodiscard]] std::optional<Status> wait_for(std::string_view name, const std::function<bool(const Status&)>& wanted,
                                                 std::chrono::milliseconds timeout) const;

    [[nodiscard]] std::vector<ServerView> view(const ToolFilter& filter) const;
    [[nodiscard]] Result<std::vector<model::Tool>> tools(std::string_view server, const ToolFilter& filter) const;
    // Refused without contacting the server when `filter` doesn't allow it.
    [[nodiscard]] Result<model::CallToolResult> call_tool(std::string_view server, std::string_view tool,
                                                          std::optional<JsonObject> arguments, const ToolFilter& filter) const;
    // Empty without the resources capability.
    [[nodiscard]] Result<std::vector<model::Resource>> list_resources(std::string_view server) const;
    [[nodiscard]] Result<std::vector<model::ResourceContents>> read_resource(std::string_view server, std::string_view uri) const;
    [[nodiscard]] Result<std::vector<std::pair<contracts::surface::SurfaceUri, model::Resource>>> surfaces(std::string_view server) const;
    // Connects to `spec` once and lists its tools.
    [[nodiscard]] Result<std::vector<model::Tool>> probe(const ServerSpec& spec) const;

    struct Inner;

  private:
    explicit Manager(std::shared_ptr<Inner> inner) : inner_(std::move(inner)) {}
    std::shared_ptr<Inner> inner_;
};

// The allowed tools of every running server as host tools (`host_tool_name`), for harnesses that take
// the app's tools that way (omp). A snapshot taken at construction; calls go through the `Manager`.
class HostTools final : public contracts::HostTools {
  public:
    HostTools(Manager manager, ToolFilter filter);
    [[nodiscard]] std::span<const contracts::HostToolSpec> specs() const noexcept { return specs_; }
    [[nodiscard]] bool empty() const noexcept { return specs_.empty(); }
    // Runs on the calling thread; an `isError` result is an error with its text.
    [[nodiscard]] std::expected<contracts::ToolOutput, std::string> run(std::string_view tool, std::string_view args) const;

    [[nodiscard]] contracts::Awaitable<std::expected<std::string, std::string>> call(std::string session_id, std::string tool,
                                                                                    std::string args) const override;
    [[nodiscard]] contracts::Awaitable<std::expected<std::vector<contracts::OutputBlock>, std::string>> call_content(
        std::string session_id, std::string tool, std::string args) const override;

  private:
    Manager manager_;
    ToolFilter filter_;
    std::vector<contracts::HostToolSpec> specs_;
    std::map<std::string, std::pair<std::string, std::string>, std::less<>> routes_;
};

} // namespace loa::mcp
