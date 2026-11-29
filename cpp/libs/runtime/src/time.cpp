#include "loa/runtime/time.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace loa::runtime::time {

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

// Follows the `time` crate's `Rfc3339` parser: any one-byte date/time separator,
// any number of fraction digits, `Z`/`z` or `±HH:MM`, a leap second allowed.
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

} // namespace loa::runtime::time
