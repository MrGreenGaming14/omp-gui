#pragma once

// Internal: text helpers shared by the omp file editors.

#include <cctype>

#include "loa/settings/models.hpp"

namespace loa::settings::omp {

inline std::unexpected<Error> invalid(std::string_view field, std::string_view reason) {
    return fail(Errc::invalid_argument, std::string(field) + ": " + std::string(reason));
}
inline std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}
inline std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    for (std::size_t at = 0; (at = s.find(from, at)) != s.npos; at += to.size()) s.replace(at, from.size(), to);
    return s;
}
// Comma separated candidate lists -> selectors; blank parts are skipped.
inline Result<std::vector<Selector>> selectors(std::span<const std::string> lists) {
    std::vector<Selector> out;
    for (std::string_view text : lists)
        for (auto comma = text.find(',');; comma = text.find(',')) {
            if (auto part = text.substr(0, comma); !trim(part).empty()) {
                auto s = Selector::parse(part);
                if (!s) return std::unexpected(std::move(s.error()));
                out.push_back(std::move(*s));
            }
            if (comma == text.npos) break;
            text.remove_prefix(comma + 1);
        }
    return out;
}

} // namespace loa::settings::omp
