#pragma once

// Strict UTF-8 validation, as Rust's `std::str::from_utf8`.

#include <cstdint>
#include <span>
#include <string_view>

namespace loa::runtime::text {

// Rejects overlong forms, surrogates, code points above U+10FFFF and truncated sequences.
[[nodiscard]] bool valid_utf8(std::string_view s) noexcept;

[[nodiscard]] inline bool valid_utf8(std::span<const std::uint8_t> s) noexcept {
    return valid_utf8(std::string_view(reinterpret_cast<const char*>(s.data()), s.size()));
}

} // namespace loa::runtime::text
