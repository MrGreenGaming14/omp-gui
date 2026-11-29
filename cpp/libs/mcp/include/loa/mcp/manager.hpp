#pragma once

// Running registered servers: each enabled server has a supervisor thread keeping it connected,
// restarting with backoff; calls block the calling thread until the server answers.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/contracts/surface.hpp"
#include "loa/mcp/error.hpp"
#include "loa/mcp/model.hpp"
#include "loa/mcp/spec.hpp"
#include "loa/mcp/tool_filter.hpp"

namespace loa::mcp {

// Restart delay: doubles per failure up to `max`; a connection that stayed up `max` resets it.
struct Backoff {
    std::chrono::milliseconds initial{500};
    std::chrono::milliseconds max{30'000};
    [[nodiscard]] std::chrono::milliseconds delay(std::uint32_t attempt) const;
    friend bool operator==(const Backoff&, const Backoff&) = default;
};

struct Options {
    Backoff backoff;
    // Limit for reaching a server and finishing the handshake.
    std::chrono::milliseconds connect_timeout{30'000};
};

struct Status {
    // `Stopped`: disabled, stopped or shut down. `Error`: the start failed or the server went away.
    enum class Kind : std::uint8_t { Starting, Running, Stopped, Error };
    Kind kind = Kind::Stopped;
    std::string message; // `Error` only

    [[nodiscard]] static Status starting() { return {Kind::Starting, {}}; }
    [[nodiscard]] static Status running() { return {Kind::Running, {}}; }
    [[nodiscard]] static Status stopped() { return {Kind::Stopped, {}}; }
    [[nodiscard]] static Status error(std::string message) { return {Kind::Error, std::move(message)}; }
    friend bool operator==(const Status&, const Status&) = default;
};

namespace event {
struct Status {
    std::string server;
    mcp::Status status;
    friend bool operator==(const Status&, const Status&) = default;
};
#define LOA_MCP_EVENT(Name)                                       \
    struct Name {                                                 \
        std::string server;                                       \
        friend bool operator==(const Name&, const Name&) = default; \
    }
LOA_MCP_EVENT(ToolsChanged);
LOA_MCP_EVENT(ResourcesChanged);
LOA_MCP_EVENT(Removed);
#undef LOA_MCP_EVENT
} // namespace event
using Event = std::variant<event::Status, event::ToolsChanged, event::ResourcesChanged, event::Removed>;

struct ToolView {
    model::Tool tool;
    bool allowed = false; // by the filter passed to `Manager::view`
};

struct ServerView {
    ServerSpec spec;
    Status status;
    std::vector<ToolView> tools;
};

// The `surface://` uri a resource declares, if it is a surface.
[[nodiscard]] std::optional<contracts::surface::SurfaceUri> surface_uri(const model::Resource& resource);

// Events published after `Manager::events` (holding up to 256; the oldest drop when it lags).
class EventReceiver {
  public:
    struct State;
    explicit EventReceiver(std::shared_ptr<State> state) : state_(std::move(state)) {}
    [[nodiscard]] std::optional<Event> recv(std::chrono::milliseconds timeout);

  private:
    std::shared_ptr<State> state_;
};

// A server's status as it changes.
class StatusWatch {
  public:
    struct State;
    explicit StatusWatch(std::shared_ptr<State> state) : state_(std::move(state)) {}
    [[nodiscard]] Status current() const;
    // Waits until `wanted` holds; none when `timeout` passes first.
    [[nodiscard]] std::optional<Status> wait_for(const std::function<bool(const Status&)>& wanted, std::chrono::milliseconds timeout) const;

  private:
    std::shared_ptr<State> state_;
};

// Runs the registered MCP servers. Copies share the same servers.
class Manager {
  public:
    [[nodiscard]] static Result<Manager> make(Options options = {});

    [[nodiscard]] EventReceiver events() const;
    // Registers a server, started when enabled.
    [[nodiscard]] Result<> add(ServerSpec spec) const;
    [[nodiscard]] Result<ServerSpec> remove(std::string_view name) const;
    // Swaps the server `name` (or none) for `spec`, which may carry a new name.
    [[nodiscard]] Result<> replace(std::string_view name, ServerSpec spec) const;
    [[nodiscard]] Result<> start(std::string_view name) const;
    // Stops a server and waits until its child has exited.
    [[nodiscard]] Result<> stop(std::string_view name) const;
    // Stops and starts now, skipping any pending backoff.
    [[nodiscard]] Result<> restart(std::string_view name) const;
    void shutdown() const;

    // Sorted by name.
    [[nodiscard]] std::vector<ServerSpec> specs() const;
    [[nodiscard]] std::optional<Status> status(std::string_view name) const;
    [[nodiscard]] std::optional<StatusWatch> watch(std::string_view name) const;

    [[nodiscard]] std::vector<ServerView> view(const ToolFilter& filter) const;
    [[nodiscard]] Result<std::vector<model::Tool>> tools(std::string_view server, const ToolFilter& filter) const;
    // Refused without contacting the server when `filter` doesn't allow it.
    [[nodiscard]] Result<model::CallToolResult> call_tool(std::string_view server, std::string_view tool,
                                                          std::optional<model::JsonObject> arguments, const ToolFilter& filter) const;
    // Empty without the resources capability.
    [[nodiscard]] Result<std::vector<model::Resource>> list_resources(std::string_view server) const;
    [[nodiscard]] Result<std::vector<model::ResourceContents>> read_resource(std::string_view server, std::string_view uri) const;
    [[nodiscard]] Result<std::vector<std::pair<contracts::surface::SurfaceUri, model::Resource>>> surfaces(std::string_view server) const;
    // Connects to `spec` once and lists its tools: the check before a server is saved.
    [[nodiscard]] Result<std::vector<model::Tool>> probe(const ServerSpec& spec) const;

    struct Inner;

  private:
    explicit Manager(std::shared_ptr<Inner> inner) : inner_(std::move(inner)) {}
    std::shared_ptr<Inner> inner_;
};

} // namespace loa::mcp
