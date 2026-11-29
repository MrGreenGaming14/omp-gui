#pragma once

// Small text, time and version helpers: UTF-8, paging, escaping, random ids, MIME, timestamps, semver.

#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "loa/runtime/error.hpp"

namespace loa::runtime {

// `s` single-quoted for a POSIX shell.
[[nodiscard]] std::string shell_quote(std::string_view s);
// The first dotted version in `text`, optionally after `v`, with any `-pre`/`+build` suffix.
[[nodiscard]] std::optional<std::string> parse_version(std::string_view text);
// Whether this process may read and write `/dev/kvm`.
[[nodiscard]] bool kvm_available() noexcept;

namespace text {

// Rejects overlong forms, surrogates, code points above U+10FFFF and truncated sequences.
[[nodiscard]] bool valid_utf8(std::string_view s) noexcept;
[[nodiscard]] inline bool valid_utf8(std::span<const std::uint8_t> s) noexcept {
    return valid_utf8(std::string_view(reinterpret_cast<const char*>(s.data()), s.size()));
}
[[nodiscard]] bool is_char_boundary(std::string_view s, std::size_t i) noexcept;
// Decodes the char starting at `i`; `width` gets its byte length (1 for invalid bytes).
[[nodiscard]] char32_t decode(std::string_view s, std::size_t i, std::size_t& width) noexcept;
// Unicode White_Space.
[[nodiscard]] bool is_whitespace(char32_t c) noexcept;
// `s` without leading and trailing Unicode whitespace.
[[nodiscard]] std::string_view trim(std::string_view s) noexcept;
// Split on `\n`, a trailing `\r` dropped, no final empty line.
[[nodiscard]] std::vector<std::string_view> lines(std::string_view s);

// `s` with each maximal invalid UTF-8 sequence replaced by U+FFFD.
[[nodiscard]] std::string lossy(std::string_view s);

// The largest char boundary of `s` at or below `i`.
[[nodiscard]] std::size_t floor_boundary(std::string_view s, std::size_t i) noexcept;
// The smallest char boundary of `s` at or above `i`.
[[nodiscard]] std::size_t ceil_boundary(std::string_view s, std::size_t i) noexcept;
// The longest prefix of `s` that is at most `max` bytes and ends on a char boundary.
[[nodiscard]] std::string_view clip(std::string_view s, std::size_t max) noexcept;
// `s` clipped to `max` bytes with a marker saying how much was cut: `… [N more bytes]`.
[[nodiscard]] std::string clip_marked(std::string_view s, std::size_t max);

struct ByteRange {
    std::size_t start = 0;
    std::size_t end = 0;
    [[nodiscard]] std::size_t size() const noexcept { return end - start; }
    [[nodiscard]] bool empty() const noexcept { return start == end; }
    friend bool operator==(const ByteRange&, const ByteRange&) = default;
};
// A page of text and the next page's offset (none on the last page).
struct Page {
    ByteRange range;
    std::optional<std::size_t> next;
};
// Page sizes: a request of 0 gets `default_size`, any other is capped at `max`.
struct Paginator {
    std::size_t default_size = 0;
    std::size_t max = 0;
    [[nodiscard]] std::size_t size(std::size_t requested) const noexcept;
    // Pages end on char boundaries, on a line break when one is in the page's second half, and always advance.
    [[nodiscard]] Page bytes(std::string_view text, std::size_t offset, std::size_t requested) const noexcept;
    friend bool operator==(const Paginator&, const Paginator&) = default;
};

// The first non-blank line of `s`, trimmed and cut to `max` chars with a trailing `…`.
[[nodiscard]] std::string first_line(std::string_view s, std::size_t max);
// `s` with every byte outside RFC 3986 unreserved characters written as `%XX`.
[[nodiscard]] std::string percent_encode(std::string_view s);
// `bytes` random bytes (OpenSSL RAND_bytes) as lowercase hex.
[[nodiscard]] std::string random_hex(std::size_t bytes);
// A random (version 4) UUID in lowercase hex, hyphenated unless `simple`.
[[nodiscard]] std::string uuid_v4(bool simple = false);
// The MIME type of png, jpg, jpeg, gif, webp, svg and pdf files (extension case-insensitive).
[[nodiscard]] std::optional<std::string_view> mime_of(const std::filesystem::path& p);

} // namespace text

namespace time {

[[nodiscard]] std::int64_t now_ms() noexcept;
[[nodiscard]] std::uint64_t now_secs() noexcept;
[[nodiscard]] std::uint64_t now_us() noexcept;
// "just now", "5m ago", "3h ago", "2d ago" for `then_ms` seen at `now_ms`.
[[nodiscard]] std::string ago(std::int64_t now_ms, std::int64_t then_ms);
// "35m", "4h 35m", "2d 12h" for a span of `ms` milliseconds.
[[nodiscard]] std::string until(std::int64_t ms);
// An RFC 3339 timestamp (offsets allowed) as Unix milliseconds.
[[nodiscard]] std::optional<std::int64_t> parse_iso_ms(std::string_view s) noexcept;
// Unix milliseconds as `YYYY-MM-DDTHH:MM:SS.mmmZ`; empty outside years -9999..=9999.
[[nodiscard]] std::string format_iso_ms(std::int64_t ms);

} // namespace time

namespace semver {

// `MAJOR.MINOR.PATCH[-pre][+build]`.
struct Version {
    std::uint64_t major = 0;
    std::uint64_t minor = 0;
    std::uint64_t patch = 0;
    std::string pre;   // without the leading '-'
    std::string build; // without the leading '+'

    [[nodiscard]] static Result<Version> parse(std::string_view text);
    [[nodiscard]] std::string to_string() const;
    // SemVer 2.0 precedence: build metadata ignored.
    [[nodiscard]] std::strong_ordering cmp_precedence(const Version& other) const noexcept;
    // Precedence, then build metadata.
    friend std::strong_ordering operator<=>(const Version& a, const Version& b) noexcept;
    friend bool operator==(const Version& a, const Version& b) noexcept = default;
};

} // namespace semver

} // namespace loa::runtime
