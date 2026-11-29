#pragma once

// A library `Result` (`std::expected` over an error with `to_string()`) as the
// `std::expected<T, std::string>` the areas' tasks report.

#include <expected>
#include <string>
#include <type_traits>
#include <utility>

namespace loa::app::areas {

template <class T, class E>
std::expected<T, std::string> to_status(std::expected<T, E> result) {
    if (!result) return std::unexpected(result.error().to_string());
    if constexpr (std::is_void_v<T>) return {};
    else return std::move(*result);
}

} // namespace loa::app::areas
