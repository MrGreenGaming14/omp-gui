#pragma once

// MCP protocol versions and their negotiation, as rmcp 3.11 (`model::ProtocolVersion`,
// `service::server::negotiate_protocol_version`, `RequestMetaObject`, SEP-2243 headers) does them.
//
// 2026-07-28 drops the `initialize` handshake (SEP-2567): every request carries its version, the
// client's info and capabilities in `_meta`, and `server/discover` lists what a server supports.
// A server answering `initialize` therefore never names it; it names 2025-11-25 instead.

#include <array>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/runtime/json.hpp"

namespace loa::mcp::protocol {

inline constexpr std::string_view V_2024_11_05 = "2024-11-05";
inline constexpr std::string_view V_2025_03_26 = "2025-03-26";
inline constexpr std::string_view V_2025_06_18 = "2025-06-18";
inline constexpr std::string_view V_2025_11_25 = "2025-11-25";
inline constexpr std::string_view V_2026_07_28 = "2026-07-28";

// The newest version known; what a client puts in `initialize`.
inline constexpr std::string_view LATEST = V_2026_07_28;
// First version without `initialize`; its lifecycle lives in per-request `_meta`.
inline constexpr std::string_view NO_INITIALIZE = V_2026_07_28;
// First version whose HTTP requests carry `Mcp-Method` and `Mcp-Name` (SEP-2243).
inline constexpr std::string_view STANDARD_HEADERS = V_2026_07_28;
// The newest version a server can answer `initialize` with.
inline constexpr std::string_view LATEST_WITH_INITIALIZE = V_2025_11_25;
// Every version known, oldest first.
inline constexpr std::array<std::string_view, 5> KNOWN_VERSIONS = {V_2024_11_05, V_2025_03_26, V_2025_06_18, V_2025_11_25,
                                                                    V_2026_07_28};

// Whether `version` negotiates over `initialize`. Versions are dated, so they compare lexically.
[[nodiscard]] constexpr bool has_initialize(std::string_view version) noexcept { return version < NO_INITIALIZE; }
[[nodiscard]] bool is_known(std::string_view version) noexcept;

// The version a server answers `initialize` with: `requested` when it has a handshake and is in
// `supported`; else `preferred` when that has one; else the newest of `supported` that has one.
// Without any, the `unsupported_version` error object.
[[nodiscard]] std::expected<std::string, runtime::json::Value> negotiate(std::string_view requested, std::string_view preferred,
                                                                         std::span<const std::string_view> supported);

// The `-32022` error object naming `requested` and `supported`.
[[nodiscard]] runtime::json::Value unsupported_version(std::string_view requested, std::span<const std::string_view> supported);

inline constexpr std::string_view META_PROTOCOL_VERSION = "io.modelcontextprotocol/protocolVersion";
inline constexpr std::string_view META_CLIENT_INFO = "io.modelcontextprotocol/clientInfo";
inline constexpr std::string_view META_CLIENT_CAPABILITIES = "io.modelcontextprotocol/clientCapabilities";
inline constexpr std::string_view META_SERVER_INFO = "io.modelcontextprotocol/serverInfo";

// The `_meta` of a request message; null when it has none.
[[nodiscard]] const runtime::json::Value* request_meta(const runtime::json::Value& message) noexcept;
// The protocol version a request `_meta` names; null when absent or not a string.
[[nodiscard]] const std::string* meta_version(const runtime::json::Value* meta) noexcept;
// The 2026-07-28 required `_meta` keys that are absent or malformed in `meta`, in schema order.
[[nodiscard]] std::vector<std::string_view> missing_required_keys(const runtime::json::Value* meta);
// "request _meta is missing or has malformed required fields: <keys>".
[[nodiscard]] std::string missing_metadata_message(std::span<const std::string_view> missing);

// A header value as SEP-2243 sends it: `=?base64?…?=` when it can't travel as is.
[[nodiscard]] std::string encode_header_value(std::string_view value);
// `Mcp-Method` and `Mcp-Name` for an outgoing message on a version from `STANDARD_HEADERS` on.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> standard_request_headers(const runtime::json::Value& message);

} // namespace loa::mcp::protocol
