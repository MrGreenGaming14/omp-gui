#pragma once

// Private: serde-style field decoding for omp frames. Each `get` fails on a wrong JSON type.

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/harness/omp/rpc/command.hpp"

namespace loa::harness::omp::rpc::detail {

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

inline RpcError json_error(std::string_view what) { return RpcError::Json{"invalid " + std::string(what)}; }

// The index of `value` in `names`, as a serde unit-variant enum decodes.
template <typename E> bool name_of(const Json& obj, std::string_view key, std::initializer_list<std::string_view> names, E& out) {
    std::string s;
    if (!req(obj, key, s)) return false;
    auto it = std::ranges::find(names, s);
    if (it == names.end()) return false;
    out = static_cast<E>(it - names.begin());
    return true;
}

// serde_json's flattened unknown fields, preserving insertion order.
inline loa::runtime::json::Object extra(const Json& obj, std::initializer_list<std::string_view> known) {
    loa::runtime::json::Object out;
    if (!obj.as_object()) return out;
    for (const auto& [key, value] : *obj.as_object())
        if (std::ranges::find(known, key) == known.end()) out.emplace_back(key, value);
    return out;
}

} // namespace loa::harness::omp::rpc::detail
