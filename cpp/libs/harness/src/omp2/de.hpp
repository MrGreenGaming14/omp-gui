#pragma once

// Private: serde-style field decoding for omp2 frames. Each `get` fails on a wrong JSON type.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../kit.hpp"

namespace loa::harness::omp2::detail {

using Json = loa::runtime::json::Value;

inline bool get(const Json& v, std::string& out) {
    const auto* s = v.as_string();
    if (s) out = *s;
    return s;
}
inline bool get(const Json& v, bool& out) {
    const auto* b = v.as_bool();
    if (b) out = *b;
    return b;
}
inline bool get(const Json& v, std::uint64_t& out) {
    auto n = v.as_u64();
    if (n) out = *n;
    return n.has_value();
}
inline bool get(const Json& v, std::int64_t& out) {
    auto n = v.as_i64();
    if (n) out = *n;
    return n.has_value();
}
inline bool get(const Json& v, std::uint32_t& out) {
    std::uint64_t n = 0;
    if (!get(v, n) || n > std::numeric_limits<std::uint32_t>::max()) return false;
    out = static_cast<std::uint32_t>(n);
    return true;
}
inline bool get(const Json& v, Json& out) {
    out = v;
    return true;
}
template <typename T> bool get(const Json& v, std::vector<T>& out);
template <typename T> bool get(const Json& v, std::optional<T>& out) {
    if (v.is_null()) return out.reset(), true;
    return get(v, out.emplace());
}
template <typename T> bool get(const Json& v, std::vector<T>& out) {
    const auto* a = v.as_array();
    if (!a) return false;
    out.clear();
    for (const auto& item : *a)
        if (!get(item, out.emplace_back())) return false;
    return true;
}

template <typename T> constexpr bool is_optional = false;
template <typename T> constexpr bool is_optional<std::optional<T>> = true;

// A required field; a missing optional is `nullopt`.
template <typename T> bool req(const Json& obj, std::string_view key, T& out) {
    const auto* v = obj.find(key);
    if (!v) return is_optional<T>;
    return get(*v, out);
}
// `#[serde(default)]`: a missing field keeps `out`.
template <typename T> bool def(const Json& obj, std::string_view key, T& out) {
    const auto* v = obj.find(key);
    return !v || get(*v, out);
}

} // namespace loa::harness::omp2::detail
