#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace loa::surfaces::vnc::keysym {

inline constexpr std::uint32_t SHIFT_L = 0xffe1;
inline constexpr std::uint32_t CONTROL_L = 0xffe3;
inline constexpr std::uint32_t ALT_L = 0xffe9;
inline constexpr std::uint32_t SUPER_L = 0xffeb;
inline constexpr std::uint32_t RETURN = 0xff0d;
inline constexpr std::uint32_t TAB = 0xff09;
inline constexpr std::uint32_t BACKSPACE = 0xff08;

[[nodiscard]] std::optional<std::uint32_t> keysym(std::string_view key, std::string_view code);

[[nodiscard]] std::optional<std::uint32_t> char_keysym(char32_t c);

[[nodiscard]] bool is_modifier(std::string_view key);

} // namespace loa::surfaces::vnc::keysym
