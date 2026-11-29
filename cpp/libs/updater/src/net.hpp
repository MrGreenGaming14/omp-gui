#pragma once

// Internal: the HTTP client and hex helpers shared by the updater sources.

#include <functional>
#include <span>

#include "loa/runtime/fs.hpp"
#include "loa/updater/updater.hpp"

namespace loa::updater {

// Lowercase names.
using Headers = std::vector<std::pair<std::string, std::string>>;
struct Response {
    long status = 0;
    Headers headers;
    std::string body;
};
// Called once the final response's headers arrived; an error aborts the transfer.
using OnHead = std::function<std::optional<Error>(long status, const Headers&, std::optional<std::uint64_t> length)>;
using OnChunk = std::function<std::optional<Error>(std::span<const char>)>;

[[nodiscard]] std::optional<std::string> header_value(const Headers& headers, std::string_view name);
[[nodiscard]] std::optional<std::uint64_t> header_number(const Headers& headers, std::string_view name);
[[nodiscard]] Result<> http_stream(const std::string& url, const Headers& request, const OnHead& on_head, const OnChunk& on_chunk);
[[nodiscard]] Result<Response> http_get(const std::string& url, const Headers& request);
// `busy` with the reset time for a rate limit, else `rejected`.
[[nodiscard]] Error http_status(const std::string& url, long status, const Headers& headers);

[[nodiscard]] std::string to_hex(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::optional<std::vector<std::uint8_t>> from_hex(std::string_view text);
// `staged` that must exist: `not_found` otherwise.
[[nodiscard]] Result<Staged> staged_required(const Path& root, std::string_view product, const Version& version);

// A JSON file through `T`'s field table; none when missing, `corrupt` when it doesn't decode.
template <class T>
Result<std::optional<T>> read_json(const Path& path) {
    auto bytes = runtime::fs::read_optional(path);
    if (!bytes) return std::unexpected(bytes.error());
    if (!*bytes) return std::optional<T>();
    auto value = json::parse(**bytes);
    auto decoded = value ? settings::from_json<T>(*value) : std::unexpected(value.error());
    if (!decoded) return fail(Errc::corrupt, path.string() + " is not valid: " + decoded.error().msg);
    return std::optional(std::move(*decoded));
}

} // namespace loa::updater
