#include "loa/runtime/error.hpp"

#include <array>

namespace loa {

std::string_view to_string(Errc code) noexcept {
    static constexpr std::array<std::string_view, 20> names = {
        "unknown",  "invalid_argument", "parse",  "io",     "not_found", "already_exists", "permission_denied",
        "timeout",  "cancelled",        "unsupported", "internal", "busy", "locked",     "closed",
        "conflict", "corrupt",          "protocol", "rejected", "not_addressable", "auth"};
    const auto i = static_cast<std::size_t>(code);
    return i < names.size() ? names[i] : "unknown";
}

std::string Error::to_string() const {
    std::string out = msg;
    for (const Error* e = source(); e != nullptr; e = e->source()) {
        out += ": ";
        out += e->msg;
    }
    return out;
}

bool operator==(const Error& a, const Error& b) noexcept {
    if (a.code.value != b.code.value || a.msg != b.msg) return false;
    if (!a.cause || !b.cause) return !a.cause && !b.cause;
    return *a.cause == *b.cause;
}

} // namespace loa
