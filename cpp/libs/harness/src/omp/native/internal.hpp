#pragma once

// Private: shared by the omp native import and export.

#include <string>
#include <string_view>

#include "../native.hpp"

namespace loa::harness::omp::native::detail {

inline constexpr std::string_view HARNESS = "omp";
// The exact JSON line of the entry an element stands for.
inline constexpr std::string_view X_ENTRY = "x-omp-entry";
// The position of that line among the file's non-blank, valid lines.
inline constexpr std::string_view X_LINE = "x-omp-line";

// One compact JSON line, as serde_json writes it.
[[nodiscard]] inline std::string to_line(const loa::runtime::json::Value& value) { return loa::runtime::json::dump(value); }

} // namespace loa::harness::omp::native::detail
