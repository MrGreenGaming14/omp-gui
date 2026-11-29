#pragma once

// Strict UTF-8 validation, as Rust's `str::from_utf8` does it.

#include <string_view>

namespace loa::runtime::text {

// True when `s` is well-formed UTF-8 (no overlongs, surrogates or code points above U+10FFFF).
[[nodiscard]] bool valid_utf8(std::string_view s) noexcept;

} // namespace loa::runtime::text
