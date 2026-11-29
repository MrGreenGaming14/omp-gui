#pragma once

// The MCP server side: tools served over stdio or streamable HTTP, the small HTTP server it runs
// on, and the omp bridge serving omp's own tools to other harnesses.

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/contracts/tools.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"

namespace loa::mcp {

using loa::Result;

// ---- protocol versions ----

namespace protocol {
inline constexpr std::string_view V_2025_03_26 = "2025-03-26";
inline constexpr std::string_view V_2025_11_25 = "2025-11-25";
// 2026-07-28 drops `initialize`: requests carry version, client info and capabilities in `_meta`, and
// HTTP requests name `Mcp-Method`/`Mcp-Name`.
inline constexpr std::string_view MODERN = "2026-07-28";
inline constexpr std::array<std::string_view, 5> KNOWN = {"2024-11-05", V_2025_03_26, "2025-06-18", V_2025_11_25, MODERN};
inline constexpr std::string_view META_VERSION = "io.modelcontextprotocol/protocolVersion";
inline constexpr std::string_view META_CLIENT_INFO = "io.modelcontextprotocol/clientInfo";
inline constexpr std::string_view META_CLIENT_CAPS = "io.modelcontextprotocol/clientCapabilities";
inline constexpr std::string_view META_SERVER_INFO = "io.modelcontextprotocol/serverInfo";
// Versions are dated, so they compare lexically.
[[nodiscard]] constexpr bool has_initialize(std::string_view v) noexcept { return v < MODERN; }
[[nodiscard]] constexpr bool known(std::string_view v) noexcept {
    for (auto k : KNOWN)
        if (k == v) return true;
    return false;
}
} // namespace protocol

// ---- HTTP/1.1 server (cpp-httplib) ----

struct HttpRequest {
    std::string method, path;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    // The first header named `name` (case-insensitive).
    [[nodiscard]] const std::string* header(std::string_view name) const;
};

struct HttpResponse {
    int status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string content_type; // empty: no body
};

// Serves every method and path through `handler` on its own threads; stops when destroyed.
class HttpServer {
  public:
    using Handler = std::function<HttpResponse(const HttpRequest&)>;
    // Binds `host:port` (`0`: a free port) and listens.
    [[nodiscard]] static Result<std::unique_ptr<HttpServer>> start(const std::string& host, std::uint16_t port, Handler handler);
    ~HttpServer();
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }
    void stop();
    struct Impl;

  private:
    explicit HttpServer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    std::uint16_t port_ = 0;
};

// ---- tools over MCP ----

// Standard base64; none when `text` isn't valid.
[[nodiscard]] std::optional<std::string> base64_decode(std::string_view text);
// An image block from base64 `data`; none when it doesn't decode.
[[nodiscard]] std::optional<contracts::OutputBlock> image(std::string_view data, std::string_view mime);
// The MCP `CallToolResult` wire object for `output`.
[[nodiscard]] runtime::json::Value to_result(const contracts::ToolOutput& output);

using HttpHeaders = std::vector<std::pair<std::string, std::string>>;
// Admits an HTTP request and names its caller; none answers 401.
using HttpAuth = std::function<std::optional<contracts::CallCtx>(const HttpHeaders&)>;

// One connection's protocol state: before `initialize`, in the session it opened, or per request
// (2026-07-28, version and client in each request's `_meta`).
struct McpLifecycle {
    enum class Phase { Fresh, Session, Inline };
    Phase phase = Phase::Fresh;
    std::string version;
};

class ToolSetMcpHttp;

// An MCP server offering `tools`. Copies share the tools.
class ToolSetMcp {
  public:
    ToolSetMcp(std::vector<contracts::ToolSpec> tools, std::string_view name)
        : tools_(std::make_shared<const std::vector<contracts::ToolSpec>>(std::move(tools))), name_(name) {}
    [[nodiscard]] ToolSetMcp with_instructions(std::string_view text) const {
        auto out = *this;
        out.instructions_ = std::string(text);
        return out;
    }
    [[nodiscard]] const std::string& name() const noexcept { return name_; }

    // Answers one JSON-RPC message at `lifecycle`, which it advances, running a called tool on the
    // calling thread; none for notifications and responses.
    [[nodiscard]] std::optional<runtime::json::Value> handle(const runtime::json::Value& message, const contracts::CallCtx& ctx,
                                                             McpLifecycle& lifecycle) const;
    // Newline-delimited JSON-RPC on `in_fd`/`out_fd` until the client leaves, each call on its own
    // thread. `notifications/cancelled` answers the call with "tool call cancelled" at once and
    // drops its eventual result.
    [[nodiscard]] Result<> serve(int in_fd, int out_fd) const;
    // Streamable HTTP (JSON responses) at `http://host:port/mcp` (`0`: a free port).
    [[nodiscard]] Result<ToolSetMcpHttp> serve_http(const std::string& host, std::uint16_t port, HttpAuth auth = {}) const;

  private:
    std::shared_ptr<const std::vector<contracts::ToolSpec>> tools_;
    std::string name_;
    std::optional<std::string> instructions_;
};

// A running streamable HTTP endpoint; stops when destroyed.
class ToolSetMcpHttp {
  public:
    ToolSetMcpHttp(std::unique_ptr<HttpServer> server, std::string url) : server_(std::move(server)), url_(std::move(url)) {}
    [[nodiscard]] std::uint16_t port() const noexcept { return server_->port(); }
    [[nodiscard]] const std::string& url() const noexcept { return url_; }
    void stop() { server_->stop(); }

  private:
    std::unique_ptr<HttpServer> server_;
    std::string url_;
};

// ---- omp bridge ----
// `omp --mode rpc` runs against a loopback model the bridge serves itself: each MCP call becomes a
// prompt the scripted model answers with exactly that tool call, and the `tool_execution_end`
// result goes back to the MCP client. No model is ever contacted.

namespace bridge {

inline constexpr std::array<std::string_view, 6> DEFAULT_TOOLS = {"read", "edit", "ast_grep", "ast_edit", "lsp", "debug"};
inline constexpr std::array<std::string_view, 5> MUTATING_TOOLS = {"edit", "ast_edit", "debug", "write", "bash"};
inline constexpr std::string_view SERVER_NAME = "omp"; // harnesses see `mcp__omp__read`
inline constexpr std::string_view INSTRUCTIONS =
    "omp's own tools. `edit` takes hashline patches: read a file with this server's `read` first and copy the `[path#TAG]` "
    "header it returns.";
inline constexpr std::string_view USAGE =
    "usage: loa omp-bridge --state-dir DIR [--cwd DIR] [--omp PATH] [--tools a,b,...] [--config FILE]...";

struct OmpBridgeConfig {
    std::filesystem::path program = "omp";
    std::filesystem::path cwd;
    std::filesystem::path state_dir; // owned by the bridge; omp's agent directory lives inside it
    std::vector<std::string> tools;
    std::vector<std::filesystem::path> config_overlays; // extra `--config` files (the user's omp config for LSP)
    std::vector<std::pair<std::string, std::string>> env;

    // `omp` from `PATH` with `DEFAULT_TOOLS`.
    [[nodiscard]] static OmpBridgeConfig make(std::filesystem::path cwd, std::filesystem::path state_dir);
    [[nodiscard]] static std::expected<OmpBridgeConfig, std::string> parse(std::span<const std::string> args);
    // The arguments `parse` reads back.
    [[nodiscard]] std::vector<std::string> args() const;
    // The stdio MCP server running this bridge as `program` with `prefix` arguments.
    [[nodiscard]] contracts::McpServerSpec session_spec(const std::filesystem::path& program,
                                                        std::span<const std::string_view> prefix) const;
};

// The chat completions event stream answering one request body; none when it isn't JSON.
[[nodiscard]] std::optional<std::string> completion(std::string_view body);
// Prompt text making the scripted model emit call `id` of `tool`.
[[nodiscard]] std::string call_prompt(std::string_view id, std::string_view tool, runtime::json::Object arguments);

// Runs omp's tools in an omp RPC process, one call at a time.
class OmpExecutor : public std::enable_shared_from_this<OmpExecutor> {
  public:
    struct Impl;
    // Starts the scripted provider and omp, reading each tool's schema from omp.
    [[nodiscard]] static Result<std::shared_ptr<OmpExecutor>> start(OmpBridgeConfig config);
    OmpExecutor(std::unique_ptr<Impl> impl, std::vector<contracts::ToolSpec> tools);
    ~OmpExecutor();
    // The selected tools, each running through this executor (which it keeps alive).
    [[nodiscard]] std::vector<contracts::ToolSpec> tools();
    // Blocks until omp's turn running the call ends.
    [[nodiscard]] Result<contracts::ToolOutput> call(const std::string& name, runtime::json::Object arguments);

  private:
    std::unique_ptr<Impl> impl_;
    std::vector<contracts::ToolSpec> tools_; // without `run`
};

// Every tool omp enables by default, with its schema and no `run`; `config.tools` is ignored.
[[nodiscard]] Result<std::vector<contracts::ToolSpec>> list_omp_tools(OmpBridgeConfig config);

// `loa omp-bridge`: serves on stdin and stdout until the client leaves; the exit code.
[[nodiscard]] int run_cli(std::span<const std::string> args);

} // namespace bridge

} // namespace loa::mcp
