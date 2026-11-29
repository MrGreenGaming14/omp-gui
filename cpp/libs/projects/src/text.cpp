#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cwctype>
#include <locale.h>

#include "loa/projects/projects.hpp"

namespace loa::projects {

std::string Error::to_string() const {
    switch (kind) {
        case ErrorKind::Port:
        case ErrorKind::Commit:
        case ErrorKind::Io: return detail;
        case ErrorKind::SessionNotFound: return "session " + detail + " not found";
        case ErrorKind::NodeNotFound: return "node " + std::to_string(node) + " not found in session " + detail;
        case ErrorKind::Summarizer: return "summarizer failed: " + detail;
        case ErrorKind::InvalidAnswer: return "invalid digest answer: " + detail;
        case ErrorKind::NothingToDigest: return "the session has no turns to digest";
        case ErrorKind::Arguments: return "invalid tool arguments: " + detail;
        case ErrorKind::EmptyName: return "the project name is empty";
        case ErrorKind::ProjectExists: return "a project named " + detail + " already exists";
        case ErrorKind::ChangedOnDisk: return path.string() + " was changed outside Loa since it was loaded";
    }
    return detail;
}

loa::Error Error::to_error() const {
    static constexpr ErrorCode CODES[] = {
        ErrorCode::io,               // Port
        ErrorCode::not_found,        // SessionNotFound
        ErrorCode::not_found,        // NodeNotFound
        ErrorCode::internal,         // Summarizer
        ErrorCode::invalid_argument, // InvalidAnswer
        ErrorCode::invalid_argument, // NothingToDigest
        ErrorCode::invalid_argument, // Arguments
        ErrorCode::invalid_argument, // EmptyName
        ErrorCode::already_exists,   // ProjectExists
        ErrorCode::io,               // ChangedOnDisk
        ErrorCode::internal,         // Commit
        ErrorCode::io,               // Io
    };
    return loa::Error(CODES[static_cast<std::size_t>(kind)], to_string());
}

namespace text {

namespace {

// glibc's C.UTF-8 carries the full Unicode case and class tables.
locale_t unicode_locale() {
    static const locale_t loc = [] {
        locale_t l = newlocale(LC_CTYPE_MASK, "C.UTF-8", static_cast<locale_t>(nullptr));
        if (!l) l = newlocale(LC_CTYPE_MASK, "en_US.UTF-8", static_cast<locale_t>(nullptr));
        return l;
    }();
    return loc;
}

bool is_ascii_alpha(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

bool is_alpha(char32_t c) {
    if (c < 0x80) return is_ascii_alpha(c);
    return unicode_locale() && iswalpha_l(static_cast<wint_t>(c), unicode_locale());
}

char32_t lower(char32_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? c + 32 : c;
    return unicode_locale() ? static_cast<char32_t>(towlower_l(static_cast<wint_t>(c), unicode_locale())) : c;
}

} // namespace

char32_t decode(std::string_view s, std::size_t& i) noexcept {
    const auto b0 = static_cast<unsigned char>(s[i]);
    const int n = (b0 >> 5) == 0x6 ? 1 : (b0 >> 4) == 0xe ? 2 : (b0 >> 3) == 0x1e ? 3 : 0;
    if (n == 0 || i + n >= s.size()) {
        i += 1;
        return b0;
    }
    char32_t c = b0 & (0x3f >> n);
    for (int k = 1; k <= n; ++k) c = (c << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3f);
    i += n + 1;
    return c;
}

void encode(char32_t c, std::string& out) {
    if (c < 0x80) return out.push_back(static_cast<char>(c));
    const int n = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    out.push_back(static_cast<char>(((0xff00 >> (n + 1)) & 0xff) | (c >> (6 * n))));
    for (int k = n - 1; k >= 0; --k) out.push_back(static_cast<char>(0x80 | ((c >> (6 * k)) & 0x3f)));
}

bool is_whitespace(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0d) || c == 0x20 || c == 0x85 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) ||
           c == 0x2028 || c == 0x2029 || c == 0x202f || c == 0x205f || c == 0x3000;
}

bool is_alphanumeric(char32_t c) noexcept {
    if (c < 0x80) return (c >= '0' && c <= '9') || is_ascii_alpha(c);
    return unicode_locale() && iswalnum_l(static_cast<wint_t>(c), unicode_locale());
}

std::string to_lowercase(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    char32_t prev = 0;
    for (std::size_t i = 0; i < s.size();) {
        const char32_t c = decode(s, i);
        if (c == 0x130) {
            // `İ` lowercases to `i` and a combining dot above.
            encode(U'i', out);
            encode(0x307, out);
        } else if (c == 0x3a3) {
            // Final sigma: after a letter and not before one.
            std::size_t j = i;
            const bool next_alpha = j < s.size() && is_alpha(decode(s, j));
            encode(prev != 0 && is_alpha(prev) && !next_alpha ? 0x3c2 : 0x3c3, out);
        } else {
            encode(lower(c), out);
        }
        prev = c;
    }
    return out;
}

std::vector<std::string_view> lines(std::string_view s) {
    std::vector<std::string_view> out;
    for (std::size_t start = 0; start < s.size();) {
        const auto end = std::min(s.find('\n', start), s.size());
        auto line = s.substr(start, end - start);
        if (line.ends_with('\r')) line.remove_suffix(1);
        out.push_back(line);
        start = end + 1;
    }
    return out;
}

std::vector<std::string_view> split_whitespace(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t word = std::string_view::npos;
    for (std::size_t i = 0; i < s.size();) {
        const std::size_t at = i;
        if (is_whitespace(decode(s, i))) {
            if (word != std::string_view::npos) out.push_back(s.substr(word, at - word));
            word = std::string_view::npos;
        } else if (word == std::string_view::npos) {
            word = at;
        }
    }
    if (word != std::string_view::npos) out.push_back(s.substr(word));
    return out;
}

std::string_view trim(std::string_view s) {
    std::size_t start = 0;
    for (std::size_t i = 0; start < s.size() && is_whitespace(decode(s, i));) start = i;
    std::size_t end = s.size();
    while (end > start) {
        std::size_t back = end - 1;
        while (back > start && (static_cast<unsigned char>(s[back]) & 0xc0) == 0x80) --back;
        std::size_t i = back;
        if (!is_whitespace(decode(s, i))) break;
        end = back;
    }
    return s.substr(start, end - start);
}

std::string one_line(std::string_view s) {
    std::string out;
    for (auto word : split_whitespace(s)) out += (out.empty() ? "" : " ") + std::string(word);
    return out;
}

std::string debug_str(std::string_view s) {
    std::string out = "\"";
    for (std::size_t i = 0; i < s.size();) {
        const char32_t c = decode(s, i);
        switch (c) {
            case U'\0': out += "\\0"; break;
            case U'\t': out += "\\t"; break;
            case U'\r': out += "\\r"; break;
            case U'\n': out += "\\n"; break;
            case U'\\': out += "\\\\"; break;
            case U'"': out += "\\\""; break;
            default:
                if (c < 0x20 || (c >= 0x7f && c < 0xa0)) {
                    char buf[16];
                    std::snprintf(buf, sizeof buf, "\\u{%x}", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    encode(c, out);
                }
        }
    }
    return out + "\"";
}

std::optional<std::size_t> parse_usize(std::string_view s) {
    if (s.starts_with('+')) s.remove_prefix(1);
    std::size_t n = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return n;
}

} // namespace text

} // namespace loa::projects
