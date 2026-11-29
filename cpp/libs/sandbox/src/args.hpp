#pragma once

// Internal: serde-style argument decoding helpers.

#include <algorithm>
#include <cstdint>
#include <expected>
#include <format>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

#include "loa/contracts/tools.hpp"

// Assigns the value of an `expected` expression to `dst`, or returns its error.
#define LOA_ARG(dst, expr)                                                                                                                 \
    if (auto arg_ = (expr); !arg_) return std::unexpected(std::move(arg_).error());                                                        \
    else dst = std::move(*arg_)
#define LOA_CHECK(expr)                                                                                                                    \
    if (auto arg_ = (expr); !arg_) return std::unexpected(std::move(arg_).error())


namespace loa::sandbox::detail {

// `invalid type` unless `json` is an object, then serde's `unknown field` error for a key not in `known`.
inline std::expected<void, std::string> fields(const contracts::Json& json, std::string_view what,
                                               std::initializer_list<std::string_view> known) {
    if (auto ok = contracts::args::object(json, what); !ok) return ok;
    for (const auto& [key, _] : *json.as_object()) {
        if (std::ranges::find(known, key) != known.end()) continue;
        if (known.size() == 0) return std::unexpected(std::format("unknown field `{}`, there are no fields", key));
        std::string expected = known.size() > 2 ? "one of " : "";
        for (std::size_t i = 0; const auto k : known) expected += std::format("{}`{}`", i++ == 0 ? "" : known.size() == 2 ? " or " : ", ", k);
        return std::unexpected(std::format("unknown field `{}`, expected {}", key, expected));
    }
    return {};
}

inline std::expected<std::optional<std::uint32_t>, std::string> optional_u32(const contracts::Json& json, std::string_view name) {
    auto v = contracts::args::optional_u64(json, name);
    if (!v) return std::unexpected(v.error());
    if (!*v) return std::nullopt;
    if (**v > 0xffffffffu) return std::unexpected(std::format("invalid value: integer `{}`, expected u32", **v));
    return static_cast<std::uint32_t>(**v);
}

} // namespace loa::sandbox::detail
