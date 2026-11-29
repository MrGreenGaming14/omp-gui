#pragma once

// Private: small helpers over `runtime::json` values shared by the adapters.

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>

#include "loa/runtime/json.hpp"

namespace loa::harness::kit::jx {

using J = loa::runtime::json::Value;
using Obj = loa::runtime::json::Object;

// Sorts object keys recursively (serde_json's default map order).
inline void sort_json(J& value) {
    if (auto* object = value.as_object()) {
        for (auto& [_, child] : *object) sort_json(child);
        std::ranges::sort(*object, {}, [](const auto& p) -> const std::string& { return p.first; });
    } else if (auto* array = value.as_array()) {
        for (auto& child : *array) sort_json(child);
    }
}
inline std::string canonical(J value) { sort_json(value); return loa::runtime::json::dump(value); }

template <typename O> auto* member(O& obj, std::string_view key) {
    auto it = std::ranges::find_if(obj, [&](const auto& p) { return p.first == key; });
    return it == obj.end() ? nullptr : &it->second;
}
inline void set_key(Obj& obj, std::string_view key, J value) {
    if (auto* old = member(obj, key)) *old = std::move(value);
    else obj.emplace_back(std::string(key), std::move(value));
}
inline std::optional<std::string_view> str_of(const J* v) {
    if (v) if (auto* s = v->as_string()) return *s;
    return std::nullopt;
}
inline std::optional<std::string_view> str_at(const J* v, std::string_view key) { return v ? str_of(v->find(key)) : std::nullopt; }

} // namespace loa::harness::kit::jx
