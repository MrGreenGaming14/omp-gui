#pragma once

// Private to loa::mcp: JSON-RPC 2.0 framing and MCP version rules (as rmcp 3.11 applies them),
// shared by the server (`toolkit.cpp`) and the client connection (`rpc.cpp`, `transport.cpp`).

#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "loa/mcp/model.hpp"
#include "loa/mcp/spec.hpp"

namespace loa::mcp::rpc {

namespace json = runtime::json;
using Json = json::Value;

inline constexpr std::string_view V_2025_03_26 = "2025-03-26";
inline constexpr std::string_view V_2025_11_25 = "2025-11-25";
// 2026-07-28 drops `initialize` (SEP-2567): requests carry version, client info and capabilities in
// `_meta`, and HTTP requests name `Mcp-Method`/`Mcp-Name` (SEP-2243).
inline constexpr std::string_view MODERN = "2026-07-28";
inline constexpr std::array<std::string_view, 5> KNOWN = {"2024-11-05", V_2025_03_26, "2025-06-18", V_2025_11_25, MODERN};
inline constexpr std::string_view META_VERSION = "io.modelcontextprotocol/protocolVersion";
inline constexpr std::string_view META_CLIENT_INFO = "io.modelcontextprotocol/clientInfo";
inline constexpr std::string_view META_CLIENT_CAPS = "io.modelcontextprotocol/clientCapabilities";
inline constexpr std::string_view META_SERVER_INFO = "io.modelcontextprotocol/serverInfo";

// Versions are dated, so they compare lexically.
[[nodiscard]] constexpr bool has_initialize(std::string_view v) noexcept { return v < MODERN; }
[[nodiscard]] bool known(std::string_view v) noexcept;
// What a server answers `initialize` with: the request's version when known and handshaking, else 2025-11-25.
[[nodiscard]] std::string negotiate(std::string_view requested);

[[nodiscard]] const std::string* str(const Json* object, std::string_view key) noexcept;
// A request has `method` and `id`; notifications and responses don't.
[[nodiscard]] bool is_request(const Json& message) noexcept;
[[nodiscard]] Json reply(const Json& id, Json result);
[[nodiscard]] Json error_reply(const Json& id, Json error);
[[nodiscard]] Json failure(const Json& id, std::int64_t code, std::string message);
// The `-32022` error naming `requested` and the known versions.
[[nodiscard]] Json unsupported(const Json& id, std::string_view requested);

[[nodiscard]] const Json* request_meta(const Json& message) noexcept;
[[nodiscard]] const std::string* meta_version(const Json* meta) noexcept;
// "request _meta is missing or has malformed required fields: …"; none when `meta` has them all.
[[nodiscard]] std::optional<std::string> missing_meta(const Json* meta);

// A SEP-2243 header value: `=?base64?…?=` when it can't travel as is.
[[nodiscard]] std::string header_value(std::string_view value);
// The `Mcp-Method: …` and `Mcp-Name: …` header lines of an outgoing message.
[[nodiscard]] std::vector<std::string> standard_headers(const Json& message);

using Clock = std::chrono::steady_clock;

// When an operation gives up: on a stop request or past the deadline.
struct Cancel {
    std::stop_token stop;
    std::optional<Clock::time_point> deadline;
    [[nodiscard]] bool expired() const { return stop.stop_requested() || (deadline && Clock::now() >= *deadline); }
};

// Where a transport hands each received message, and its end.
struct Sink {
    std::function<void(std::string_view)> message;
    std::function<void()> closed;
};

class Transport {
  public:
    explicit Transport(Sink sink) : sink(std::move(sink)) {}
    Sink sink;
    virtual ~Transport() = default;
    // Sends one message; HTTP hands the reply to the sink before returning.
    [[nodiscard]] virtual std::expected<void, std::string> send(const std::string& message, const Cancel& cancel) = 0;
    [[nodiscard]] virtual bool synchronous() const noexcept { return false; }
    // The handshake agreed on `version`.
    virtual void initialized(std::string /*version*/) {}
    // Ends the connection (a child's whole process group); idempotent.
    virtual void close() = 0;
    // The child's last non-empty stderr line once the stream closed.
    [[nodiscard]] virtual std::optional<std::string> last_line() { return std::nullopt; }
};

[[nodiscard]] std::expected<std::unique_ptr<Transport>, std::string> spawn_stdio(const StdioSpec& spec, Sink sink);
[[nodiscard]] std::unique_ptr<Transport> open_http(const HttpSpec& spec, Sink sink);
[[nodiscard]] std::expected<void, std::string> init_http();
[[nodiscard]] std::optional<std::string> last_nonempty_line(std::string_view text);

// One client connection after its handshake; thread-safe.
class Connection {
  public:
    enum class Wake { Notification, Closed, Stopped };

    [[nodiscard]] static Result<std::shared_ptr<Connection>> open(const ServerSpec& spec, std::chrono::milliseconds timeout,
                                                                  std::stop_token stop);
    ~Connection() { close(); }

    // A request's result; the error is the service failure text.
    [[nodiscard]] std::expected<Json, std::string> request(std::string_view method, Json params, const Cancel& cancel = {});
    // Every page of `method`'s `key` list, each item read by `T::from_json`.
    template <typename T>
    [[nodiscard]] std::expected<std::vector<T>, std::string> list(std::string_view method, std::string_view key, const Cancel& cancel = {});
    [[nodiscard]] std::expected<model::CallToolResult, std::string> call_tool(std::string_view name, std::optional<model::JsonObject> args);
    [[nodiscard]] std::expected<std::vector<model::ResourceContents>, std::string> read_resource(std::string_view uri);

    [[nodiscard]] const Json& capabilities() const noexcept { return capabilities_; }
    // Blocks until a server notification (its method in `method`), the close, or `stop`.
    [[nodiscard]] Wake wait(std::stop_token stop, std::string& method);
    [[nodiscard]] std::optional<std::string> last_line() { return transport_ ? transport_->last_line() : std::nullopt; }
    void close();

  private:
    struct Pending {
        bool done = false;
        std::expected<Json, std::string> result;
    };
    Connection() = default;
    [[nodiscard]] std::expected<Json, std::string> exchange(std::string_view method, Json params, const Cancel& cancel);
    void send(Json message);
    void dispatch(const Json& message);
    void on_closed();

    std::unique_ptr<Transport> transport_;
    Json capabilities_;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    std::int64_t next_id_ = 0;
    std::int64_t next_progress_ = 0;
    // The client context requests carry in `_meta` once the agreed version has no handshake.
    std::optional<json::Object> client_meta_;
    std::map<std::int64_t, std::shared_ptr<Pending>> pending_;
    std::deque<std::string> notifications_;
    bool closed_ = false;
};

template <typename T>
std::expected<std::vector<T>, std::string> Connection::list(std::string_view method, std::string_view key, const Cancel& cancel) {
    std::vector<T> out;
    std::optional<std::string> cursor;
    do {
        json::Object params;
        if (cursor) params.emplace_back("cursor", *cursor);
        auto result = request(method, std::move(params), cancel);
        if (!result) return std::unexpected(result.error());
        if (const auto* items = result->find(key); items && items->as_array())
            for (const auto& item : *items->as_array()) {
                auto parsed = T::from_json(item);
                if (!parsed) return std::unexpected(parsed.error());
                out.push_back(std::move(*parsed));
            }
        const auto* next = str(&*result, "nextCursor");
        cursor = next ? std::optional(*next) : std::nullopt;
    } while (cursor);
    return out;
}

} // namespace loa::mcp::rpc
