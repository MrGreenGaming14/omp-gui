#pragma once

// A `ToolSet` served over MCP (stdio or streamable HTTP), and MCP tool results <-> `ToolOutput`.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/output.hpp"
#include "loa/contracts/tools.hpp"
#include "loa/mcp/error.hpp"
#include "loa/runtime/json.hpp"

namespace loa::runtime {
class Executor;
}

namespace loa::mcp {

// An image block from base64 `data`; none when it doesn't decode.
[[nodiscard]] std::optional<contracts::OutputBlock> image(std::string_view data, std::string_view mime);
// The MCP `CallToolResult` wire object for `output`.
[[nodiscard]] runtime::json::Value to_result(const contracts::ToolOutput& output);

using HttpHeaders = std::vector<std::pair<std::string, std::string>>;
// Admits an HTTP request and names its caller; none answers 401.
using HttpAuth = std::function<std::optional<contracts::CallCtx>(const HttpHeaders&)>;

// A running streamable HTTP endpoint (`POST /mcp`); stops when destroyed.
class ToolSetMcpHttp {
  public:
    struct Impl;
    explicit ToolSetMcpHttp(std::unique_ptr<Impl> impl);
    ~ToolSetMcpHttp();
    ToolSetMcpHttp(ToolSetMcpHttp&&) noexcept;
    ToolSetMcpHttp& operator=(ToolSetMcpHttp&&) noexcept;
    [[nodiscard]] std::uint16_t port() const noexcept;
    // `http://<host>:<port>/mcp`.
    [[nodiscard]] const std::string& url() const noexcept;
    void stop();

  private:
    std::unique_ptr<Impl> impl_;
};

// A connection's place in rmcp's server lifecycle: before any, in the session `initialize` opened,
// or in the 2026-07-28 lifecycle a request's `_meta` opened; `version` is the one in use.
struct McpLifecycle {
    enum class Phase { Fresh, Session, Inline };
    Phase phase = Phase::Fresh;
    std::string version;
    // The first message was no request; rmcp ends such a connection.
    bool ended = false;
};

// An MCP server offering the tools of a `ToolSet`. Copies share the tools.
class ToolSetMcp {
  public:
    ToolSetMcp(contracts::ToolSet tools, std::string_view name)
        : tools_(std::make_shared<const contracts::ToolSet>(std::move(tools))), name_(name) {}

    [[nodiscard]] ToolSetMcp with_instructions(std::string_view text) const {
        auto out = *this;
        out.instructions_ = std::string(text);
        return out;
    }
    [[nodiscard]] const std::string& name() const noexcept { return name_; }
    [[nodiscard]] const std::optional<std::string>& instructions() const noexcept { return instructions_; }

    // Answers one JSON-RPC message at `lifecycle`, which it advances; none for notifications and
    // responses. `ctx` names the caller. Messages of one connection go in order.
    [[nodiscard]] contracts::Awaitable<std::optional<runtime::json::Value>> handle(runtime::json::Value message, contracts::CallCtx ctx,
                                                                                  McpLifecycle& lifecycle) const;
    // Newline-delimited JSON-RPC on `in_fd`/`out_fd` until the client leaves, calls running on `exec`.
    // `notifications/cancelled` answers the call with "tool call cancelled" and cancels it.
    [[nodiscard]] Result<void> serve(runtime::Executor& exec, int in_fd, int out_fd) const;
    [[nodiscard]] Result<void> serve_stdio(runtime::Executor& exec) const;
    // Streamable HTTP (JSON responses) on `host:port` (`0`: a free port).
    [[nodiscard]] Result<ToolSetMcpHttp> serve_http(runtime::Executor& exec, const std::string& host, std::uint16_t port,
                                                    HttpAuth auth = {}) const;

  private:
    friend struct ToolSetServer;
    std::shared_ptr<const contracts::ToolSet> tools_;
    std::string name_;
    std::optional<std::string> instructions_;
};

} // namespace loa::mcp
