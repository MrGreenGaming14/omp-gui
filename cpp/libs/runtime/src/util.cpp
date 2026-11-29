#include "loa/runtime/util.hpp"

#include <openssl/rand.h>

#ifdef __linux__
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <tuple>

namespace loa::runtime {

std::string shell_quote(std::string_view s) {
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'') out += R"('\'')";
        else out += c;
    }
    return out + "'";
}
std::optional<std::string> parse_version(std::string_view text) {
    const auto alnum = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; };
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto word_start = [&](std::size_t i) { return i == 0 || !alnum(text[i - 1]); };
    const auto trim_dots = [](std::string_view s) {
        while (s.ends_with('.')) s.remove_suffix(1);
        return s;
    };
    for (std::size_t start = 0; start < text.size(); ++start) {
        if (!digit(text[start]) || !(word_start(start) || (text[start - 1] == 'v' && word_start(start - 1)))) continue;
        const auto rest = text.substr(start);
        std::size_t core = 0;
        while (core < rest.size() && (digit(rest[core]) || rest[core] == '.')) ++core;
        const auto numbers = trim_dots(rest.substr(0, core));
        if (numbers.find('.') == std::string_view::npos) continue;
        const auto tail = rest.substr(core);
        if (numbers.size() == core && (tail.starts_with('-') || tail.starts_with('+'))) {
            std::size_t suffix = 0;
            while (suffix < tail.size() && (alnum(tail[suffix]) || tail[suffix] == '-' || tail[suffix] == '+' || tail[suffix] == '.'))
                ++suffix;
            return std::string(trim_dots(rest.substr(0, core + suffix)));
        }
        return std::string(numbers);
    }
    return std::nullopt;
}

bool kvm_available() noexcept {
#ifndef __linux__
    return false;
#else
    const int fd = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    ::close(fd);
    return true;
#endif
}

namespace text {

bool is_char_boundary(std::string_view s, std::size_t i) noexcept {
    if (i == 0 || i >= s.size()) return i <= s.size();
    return (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80;
}

char32_t decode(std::string_view s, std::size_t i, std::size_t& width) noexcept {
    const auto b = static_cast<unsigned char>(s[i]);
    std::size_t n = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xE ? 3 : (b >> 3) == 0x1E ? 4 : 1;
    if (i + n > s.size()) n = 1;
    width = n;
    if (n == 1) return b;
    char32_t c = b & (0xFF >> (n + 1));
    for (std::size_t k = 1; k < n; ++k) c = (c << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
    return c;
}

bool is_whitespace(char32_t c) noexcept {
    return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

std::string_view trim(std::string_view s) noexcept {
    std::size_t b = 0;
    while (b < s.size()) {
        std::size_t w = 0;
        if (!is_whitespace(decode(s, b, w))) break;
        b += w;
    }
    std::size_t e = s.size();
    while (e > b) {
        std::size_t start = e - 1;
        while (start > b && !is_char_boundary(s, start)) --start;
        std::size_t w = 0;
        if (!is_whitespace(decode(s, start, w))) break;
        e = start;
    }
    return s.substr(b, e - b);
}

std::vector<std::string_view> lines(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos < s.size()) {
        auto nl = s.find('\n', pos);
        auto end = nl == std::string_view::npos ? s.size() : nl;
        auto line = s.substr(pos, end - pos);
        if (nl != std::string_view::npos && line.ends_with('\r')) line.remove_suffix(1);
        out.push_back(line);
        pos = nl == std::string_view::npos ? s.size() : nl + 1;
    }
    return out;
}

bool valid_utf8(std::string_view s) noexcept {
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned c = p[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t n = 0;
        std::uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) n = 1, cp = c & 0x1F;
        else if ((c & 0xF0) == 0xE0) n = 2, cp = c & 0x0F;
        else if ((c & 0xF8) == 0xF0) n = 3, cp = c & 0x07;
        else return false;
        if (i + n >= s.size()) return false;
        for (std::size_t k = 1; k <= n; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF))
            return false;
        i += n + 1;
    }
    return true;
}

std::string lossy(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<unsigned char>(s[i]);
        std::size_t need = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (b < 0x80) need = 0;
        else if (b >= 0xC2 && b <= 0xDF) need = 1;
        else if (b >= 0xE0 && b <= 0xEF) {
            need = 2;
            if (b == 0xE0) lo = 0xA0;
            if (b == 0xED) hi = 0x9F;
        } else if (b >= 0xF0 && b <= 0xF4) {
            need = 3;
            if (b == 0xF0) lo = 0x90;
            if (b == 0xF4) hi = 0x8F;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        std::size_t k = 1;
        for (; k <= need; ++k) {
            if (i + k >= s.size()) break;
            const auto c = static_cast<unsigned char>(s[i + k]);
            if (c < (k == 1 ? lo : 0x80) || c > (k == 1 ? hi : 0xBF)) break;
        }
        if (k == need + 1) {
            out.append(s.substr(i, need + 1));
            i += need + 1;
        } else {
            out += "\xEF\xBF\xBD";
            i += k;
        }
    }
    return out;
}

std::size_t floor_boundary(std::string_view s, std::size_t i) noexcept {
    for (std::size_t k = std::min(i, s.size());; --k) {
        if (is_char_boundary(s, k)) return k;
        if (k == 0) return 0;
    }
}

std::size_t ceil_boundary(std::string_view s, std::size_t i) noexcept {
    for (std::size_t k = std::min(i, s.size()); k <= s.size(); ++k)
        if (is_char_boundary(s, k)) return k;
    return s.size();
}

std::string_view clip(std::string_view s, std::size_t max) noexcept { return s.substr(0, floor_boundary(s, max)); }

std::string clip_marked(std::string_view s, std::size_t max) {
    const auto kept = clip(s, max);
    if (kept.size() == s.size()) return std::string(s);
    return std::string(kept) + "… [" + std::to_string(s.size() - kept.size()) + " more bytes]";
}

std::size_t Paginator::size(std::size_t requested) const noexcept {
    return requested == 0 ? default_size : std::min(requested, max);
}

Page Paginator::bytes(std::string_view text, std::size_t offset, std::size_t requested) const noexcept {
    const auto limit = size(requested);
    const auto start = floor_boundary(text, offset);
    const auto sum = start + limit < start ? SIZE_MAX : start + limit;
    auto end = floor_boundary(text, sum);
    if (end < text.size()) {
        const auto nl = text.substr(start, end - start).rfind('\n');
        if (nl != std::string_view::npos && nl > limit / 2) end = start + nl + 1;
        if (end == start) end = ceil_boundary(text, start + 1);
    }
    return {{start, end}, end < text.size() ? std::optional<std::size_t>(end) : std::nullopt};
}

std::string first_line(std::string_view s, std::size_t max) {
    std::string_view line;
    for (auto l : lines(s)) {
        l = trim(l);
        if (!l.empty()) {
            line = l;
            break;
        }
    }
    std::size_t chars = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (!is_char_boundary(line, i)) continue;
        if (chars++ == max) return std::string(line.substr(0, i)) + "…";
    }
    return std::string(line);
}

std::string percent_encode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        const auto b = static_cast<unsigned char>(ch);
        const bool keep = (b >= '0' && b <= '9') || (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '-' || b == '.' ||
                          b == '_' || b == '~';
        if (keep) {
            out += ch;
        } else {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", b);
            out += buf;
        }
    }
    return out;
}

std::string random_hex(std::size_t bytes) {
    std::vector<unsigned char> buf(bytes);
    // The Rust code panics when the OS random source fails; exceptions stay out of the API, so abort.
    if (bytes > 0 && RAND_bytes(buf.data(), static_cast<int>(bytes)) != 1) std::abort();
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes * 2);
    for (const auto b : buf) {
        out += hex[b >> 4];
        out += hex[b & 0xF];
    }
    return out;
}

std::string uuid_v4(bool simple) {
    unsigned char b[16];
    if (RAND_bytes(b, sizeof b) != 1) std::abort();
    b[6] = (b[6] & 0x0f) | 0x40;
    b[8] = (b[8] & 0x3f) | 0x80;
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(simple ? 32 : 36);
    for (unsigned i = 0; i < 16; ++i) {
        if (!simple && (i == 4 || i == 6 || i == 8 || i == 10)) out += '-';
        out += hex[b[i] >> 4];
        out += hex[b[i] & 15];
    }
    return out;
}

std::optional<std::string_view> mime_of(const std::filesystem::path& p) {
    if (!p.has_extension()) return std::nullopt;
    auto ext = p.extension().string().substr(1);
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
    if (ext == "png") return "image/png";
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "gif") return "image/gif";
    if (ext == "webp") return "image/webp";
    if (ext == "svg") return "image/svg+xml";
    if (ext == "pdf") return "application/pdf";
    return std::nullopt;
}

} // namespace text

namespace time {
namespace {

std::chrono::nanoseconds since_epoch() noexcept {
    const auto d = std::chrono::system_clock::now().time_since_epoch();
    return std::max(std::chrono::duration_cast<std::chrono::nanoseconds>(d), std::chrono::nanoseconds::zero());
}

constexpr std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept { return a / b - ((a % b != 0) && ((a < 0) != (b < 0))); }

struct Cursor {
    std::string_view s;
    std::size_t i = 0;

    bool digits(int n, int& out) noexcept {
        out = 0;
        for (int k = 0; k < n; ++k) {
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
            out = out * 10 + (s[i++] - '0');
        }
        return true;
    }
    bool lit(char c) noexcept {
        if (i < s.size() && s[i] == c) {
            ++i;
            return true;
        }
        return false;
    }
};

} // namespace

std::int64_t now_ms() noexcept { return std::chrono::duration_cast<std::chrono::milliseconds>(since_epoch()).count(); }
std::uint64_t now_secs() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(since_epoch()).count());
}
std::uint64_t now_us() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(since_epoch()).count());
}

std::string ago(std::int64_t now_ms, std::int64_t then_ms) {
    const auto minutes = std::max<std::int64_t>(now_ms - then_ms, 0) / 60'000;
    if (minutes == 0) return "just now";
    if (minutes < 60) return std::to_string(minutes) + "m ago";
    if (minutes < 1440) return std::to_string(minutes / 60) + "h ago";
    return std::to_string(minutes / 1440) + "d ago";
}

std::string until(std::int64_t ms) {
    const auto minutes = std::max<std::int64_t>(ms / 60'000, 0);
    const auto days = minutes / 1440, hours = (minutes / 60) % 24, mins = minutes % 60;
    if (days == 0 && hours == 0) return std::to_string(mins) + "m";
    if (days == 0) return std::to_string(hours) + "h " + std::to_string(mins) + "m";
    return std::to_string(days) + "d " + std::to_string(hours) + "h";
}

// Any one-byte date/time separator, any number of fraction digits, `Z`/`z` or `±HH:MM`, a leap second allowed.
std::optional<std::int64_t> parse_iso_ms(std::string_view s) noexcept {
    Cursor c{s};
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!c.digits(4, year) || !c.lit('-') || !c.digits(2, month) || !c.lit('-') || !c.digits(2, day)) return std::nullopt;
    if (c.i >= s.size()) return std::nullopt;
    ++c.i;
    if (!c.digits(2, hour) || !c.lit(':') || !c.digits(2, minute) || !c.lit(':') || !c.digits(2, second)) return std::nullopt;
    std::int64_t nanos = 0;
    if (c.lit('.')) {
        std::int64_t mult = 100'000'000;
        bool any = false;
        while (c.i < s.size() && s[c.i] >= '0' && s[c.i] <= '9') {
            nanos += (s[c.i++] - '0') * mult;
            mult /= 10;
            any = true;
        }
        if (!any) return std::nullopt;
    }
    int offset_minutes = 0;
    if (c.lit('Z') || c.lit('z')) {
    } else {
        int sign = 0;
        if (c.lit('+')) sign = 1;
        else if (c.lit('-')) sign = -1;
        else return std::nullopt;
        int oh = 0, om = 0;
        if (!c.digits(2, oh) || oh > 23 || !c.lit(':') || !c.digits(2, om) || om > 59) return std::nullopt;
        offset_minutes = sign * (oh * 60 + om);
    }
    if (c.i != s.size()) return std::nullopt;
    const auto date = std::chrono::year{year} / month / day;
    if (!date.ok() || hour > 23 || minute > 59 || second > 60)
        return std::nullopt;
    if (second == 60) {
        // A leap second reads as the last nanosecond of the minute before it, and only at 23:59 UTC.
        const int utc = ((hour * 60 + minute - offset_minutes) % 1440 + 1440) % 1440;
        if (utc != 23 * 60 + 59) return std::nullopt;
        second = 59;
        nanos = 999'999'999;
    }
    const std::int64_t days = std::chrono::sys_days(date).time_since_epoch().count();
    const auto secs = days * 86'400 + hour * 3600 + minute * 60 + second - offset_minutes * 60;
    const auto total_ns = static_cast<__int128>(secs) * 1'000'000'000 + nanos;
    return static_cast<std::int64_t>(total_ns / 1'000'000);
}

std::string format_iso_ms(std::int64_t ms) {
    const auto days = floor_div(ms, 86'400'000);
    const auto rem = ms - days * 86'400'000;
    using namespace std::chrono;
    if (days < sys_days(year{-9999} / 1 / 1).time_since_epoch().count() ||
        days > sys_days(year{9999} / 12 / 31).time_since_epoch().count())
        return {};
    const year_month_day civil{sys_days(std::chrono::days(days))};
    const int y = static_cast<int>(civil.year());
    const auto h = rem / 3'600'000, m = rem / 60'000 % 60, sec = rem / 1000 % 60, milli = rem % 1000;
    char buf[40];
    std::snprintf(buf, sizeof buf, "%s%04d-%02u-%02uT%02lld:%02lld:%02lld.%03lldZ", y < 0 ? "-" : "", y < 0 ? -y : y,
                  static_cast<unsigned>(civil.month()), static_cast<unsigned>(civil.day()), static_cast<long long>(h),
                  static_cast<long long>(m), static_cast<long long>(sec), static_cast<long long>(milli));
    return buf;
}

} // namespace time

namespace semver {
namespace {

std::unexpected<loa::Error> bad(std::string_view text, std::string_view why) {
    return loa::fail(Errc::parse, "invalid semver '" + std::string(text) + "': " + std::string(why));
}

bool all_digits(std::string_view s) { return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; }); }

std::optional<std::uint64_t> number(std::string_view s) {
    if (!all_digits(s) || (s.size() > 1 && s[0] == '0')) return std::nullopt;
    std::uint64_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return v;
}

// Dot-separated identifiers of [0-9A-Za-z-], none empty.
bool valid_idents(std::string_view s, bool no_leading_zero) {
    if (s.empty()) return false;
    for (;;) {
        const auto dot = s.find('.');
        const std::string_view id = s.substr(0, dot);
        if (id.empty()) return false;
        for (char c : id)
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-')) return false;
        if (no_leading_zero && all_digits(id) && id.size() > 1 && id[0] == '0') return false;
        if (dot == std::string_view::npos) return true;
        s.remove_prefix(dot + 1);
    }
}

// Compares two digit strings by numeric value without overflow.
std::strong_ordering cmp_numeric(std::string_view a, std::string_view b) {
    while (a.size() > 1 && a[0] == '0') a.remove_prefix(1);
    while (b.size() > 1 && b[0] == '0') b.remove_prefix(1);
    if (auto c = a.size() <=> b.size(); c != 0) return c;
    return a.compare(b) <=> 0;
}

// Identifier list order shared by prerelease and build metadata in semver 1.x:
// numeric < alphanumeric, numeric by value (then by length for leading zeros),
// alphanumeric lexically, and a shorter prefix sorts first.
std::strong_ordering cmp_idents(std::string_view a, std::string_view b) {
    for (;;) {
        if (a.empty() || b.empty()) return !a.empty() <=> !b.empty();
        const auto da = a.find('.'), db = b.find('.');
        const std::string_view ia = a.substr(0, da), ib = b.substr(0, db);
        const bool na = all_digits(ia), nb = all_digits(ib);
        std::strong_ordering c = std::strong_ordering::equal;
        if (na && nb) {
            c = cmp_numeric(ia, ib);
            if (c == 0) c = ia.size() <=> ib.size();
        } else if (na != nb) {
            c = na ? std::strong_ordering::less : std::strong_ordering::greater;
        } else {
            c = ia.compare(ib) <=> 0;
        }
        if (c != 0) return c;
        a = da == std::string_view::npos ? std::string_view{} : a.substr(da + 1);
        b = db == std::string_view::npos ? std::string_view{} : b.substr(db + 1);
    }
}

} // namespace

Result<Version> Version::parse(std::string_view text) {
    std::string_view rest = text;
    Version v;
    if (const auto plus = rest.find('+'); plus != std::string_view::npos) {
        v.build = rest.substr(plus + 1);
        rest = rest.substr(0, plus);
        if (!valid_idents(v.build, false)) return bad(text, "bad build metadata");
    }
    if (const auto dash = rest.find('-'); dash != std::string_view::npos) {
        v.pre = rest.substr(dash + 1);
        rest = rest.substr(0, dash);
        if (!valid_idents(v.pre, true)) return bad(text, "bad pre-release");
    }
    std::uint64_t* parts[] = {&v.major, &v.minor, &v.patch};
    for (int i = 0; i < 3; ++i) {
        const auto dot = rest.find('.');
        if ((i < 2) == (dot == std::string_view::npos)) return bad(text, "expected MAJOR.MINOR.PATCH");
        const auto n = number(rest.substr(0, dot));
        if (!n) return bad(text, "bad version number");
        *parts[i] = *n;
        rest = i < 2 ? rest.substr(dot + 1) : std::string_view{};
    }
    return v;
}

std::string Version::to_string() const {
    std::string out = std::to_string(major) + '.' + std::to_string(minor) + '.' + std::to_string(patch);
    if (!pre.empty()) out += '-' + pre;
    if (!build.empty()) out += '+' + build;
    return out;
}

std::strong_ordering Version::cmp_precedence(const Version& o) const noexcept {
    if (auto c = std::tie(major, minor, patch) <=> std::tie(o.major, o.minor, o.patch); c != 0) return c;
    // A release outranks any pre-release of the same triple.
    if (pre.empty() != o.pre.empty()) return pre.empty() ? std::strong_ordering::greater : std::strong_ordering::less;
    if (pre.empty()) return std::strong_ordering::equal;
    return cmp_idents(pre, o.pre);
}

std::strong_ordering operator<=>(const Version& a, const Version& b) noexcept {
    if (auto c = a.cmp_precedence(b); c != 0) return c;
    return cmp_idents(a.build, b.build);
}

} // namespace semver

} // namespace loa::runtime
