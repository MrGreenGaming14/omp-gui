#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string_view>

namespace loa::runtime {

// The enumerator whose index in `names` holds `s`, for enums numbered 0..N-1.
template <typename E, std::size_t N>
[[nodiscard]] constexpr std::optional<E> parse_name(const std::array<std::string_view, N>& names, std::string_view s) noexcept {
    for (std::size_t i = 0; i < N; ++i) {
        if (names[i] == s) return static_cast<E>(i);
    }
    return std::nullopt;
}

} // namespace loa::runtime
