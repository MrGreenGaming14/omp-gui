#include "loa/trust/error.hpp"

#include <format>

namespace loa::trust {
namespace {

// Rust `{:?}` of a string.
std::string debug_quoted(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) out += std::format("\\u{{{:x}}}", static_cast<unsigned>(c));
                else out += c;
        }
    }
    return out + "\"";
}

// By `Kind`; `{0}` is the message, `{1}` the detail.
constexpr std::string_view FORMATS[] = {
    "key store: {0}",
    "os keychain unavailable: {0}",
    "stored node key has {0} bytes, expected 32",
    "os random source: {0}",
    "invalid key: {0}",
    "grant database: {0}",
    "grant encoding: {0}",
    "biscuit: {0}",
    "{1} grants don't support `{0}`",
    "a grant needs at least one scope",
    "a scope needs at least one action",
    "token lifetime must be positive, got {0} ms",
    "node id {0} doesn't fit a grant",
    "a folder grant needs a normalized absolute path, got {0}",
    "unknown grant {0}",
    "grant {0} is revoked",
    "grant {0} has ended",
    "the requester doesn't hold grant {0}",
    "grant {0} may not be re-shared",
    "the grant {0} this one was re-shared from has no current token",
    "malformed grant token: {0}",
};

} // namespace

std::string TrustError::to_string() const {
    const auto message = kind_ == Kind::folder_path ? debug_quoted(message_) : message_;
    return std::vformat(FORMATS[static_cast<std::size_t>(kind_)], std::make_format_args(message, detail_));
}

} // namespace loa::trust
