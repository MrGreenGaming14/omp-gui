#pragma once

// JSON files and serde-style field access shared by the updater sources.

#include <limits>

#include "loa/runtime/fs.hpp"
#include "loa/updater/updater.hpp"

namespace loa::updater::detail {

using Object = loa::runtime::json::Object;
using Array = loa::runtime::json::Array;

// Reads JSON at `path` and decodes it; a missing file is none.
template <typename T, typename F>
Result<std::optional<T>> read_json(const Path& path, F&& decode) {
    auto bytes = loa::runtime::fs::read_optional(path);
    if (!bytes) return std::unexpected(Error::io(path, bytes.error()));
    if (!*bytes) return std::optional<T>{};
    auto value = loa::runtime::json::parse(**bytes);
    if (!value) return std::unexpected(Error::json(path, value.error().message()));
    Decoded<T> decoded = decode(*value);
    if (!decoded) return std::unexpected(Error::json(path, decoded.error()));
    return std::optional<T>{std::move(*decoded)};
}

// Replaces `path` with `value` as pretty JSON, atomically.
inline Result<> write_json(const Path& path, const Json& value) {
    if (auto r = loa::runtime::fs::write_json_atomic(path, value); !r) return std::unexpected(Error::io(path, r.error()));
    return {};
}

// Thrown by the field helpers on a shape mismatch; `decoding` turns it into an error value.
struct DecodeError {
    std::string message;
};

template <typename T>
T must(const T* v, const char* what) {
    if (!v) throw DecodeError{std::string("invalid type: expected ") + what};
    return *v;
}

inline const Object& object(const Json& v, std::string_view what) {
    if (const auto* o = v.as_object()) return *o;
    throw DecodeError{"invalid type: expected " + std::string(what)};
}
inline const Json* field(const Object& o, std::string_view key) {
    for (const auto& [k, v] : o)
        if (k == key) return &v;
    return nullptr;
}
inline const Json& required(const Object& o, std::string_view key) {
    if (const auto* v = field(o, key)) return *v;
    throw DecodeError{"missing field `" + std::string(key) + "`"};
}
inline std::string string(const Json& v) { return must(v.as_string(), "a string"); }
inline bool boolean(const Json& v) { return must(v.as_bool(), "a boolean"); }
inline const Array& array(const Json& v) {
    if (const auto* a = v.as_array()) return *a;
    throw DecodeError{"invalid type: expected a sequence"};
}
inline std::uint64_t u64(const Json& v) {
    if (auto n = v.as_u64()) return *n;
    throw DecodeError{"invalid type: expected u64"};
}
inline std::uint32_t u32(const Json& v) {
    const auto n = u64(v);
    if (n > std::numeric_limits<std::uint32_t>::max()) throw DecodeError{"invalid value: expected u32"};
    return static_cast<std::uint32_t>(n);
}
inline Version version(const Json& v) {
    auto parsed = Version::parse(string(v));
    if (!parsed) throw DecodeError{parsed.error().message()};
    return std::move(*parsed);
}
// Missing or null is none.
inline std::optional<std::string> opt_string(const Json* v) { return !v || v->is_null() ? std::nullopt : std::optional(string(*v)); }
inline Json opt(const std::optional<std::string>& v) { return v ? Json(*v) : Json(); }

template <typename F>
auto decoding(F&& f) -> Decoded<decltype(f())> {
    try {
        return f();
    } catch (const DecodeError& e) {
        return std::unexpected(e.message);
    }
}

// A settings decoder's value, or `DecodeError`.
template <typename T>
T settings_value(const Json& v) {
    auto r = loa::settings::from_json<T>(v);
    if (!r) throw DecodeError{r.error().message()};
    return std::move(*r);
}

// A `Decoded` value, or `DecodeError`.
template <typename T>
T value(Decoded<T> r) {
    if (!r) throw DecodeError{std::move(r.error())};
    return std::move(*r);
}

} // namespace loa::updater::detail
