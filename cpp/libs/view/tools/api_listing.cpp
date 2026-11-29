#include "api_listing.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <tuple>
#include <vector>

namespace loa::view::api {

namespace {

constexpr std::string_view HEADER = "version = ";

// Drops comments and preprocessor lines (with their `\` continuations), keeping literals.
std::string strip(std::string_view in) {
    std::string out;
    bool line_start = true;
    for (std::size_t i = 0; i < in.size();) {
        const char c = in[i];
        if (line_start && c == '#') {
            while (i < in.size() && (in[i] != '\n' || in[i - 1] == '\\')) ++i;
            continue;
        }
        if (c == '/' && i + 1 < in.size() && in[i + 1] == '/') {
            while (i < in.size() && in[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < in.size() && in[i + 1] == '*') {
            const auto end = in.find("*/", i + 2);
            i = end == std::string_view::npos ? in.size() : end + 2;
            out += ' ';
            continue;
        }
        if (c == '"' || c == '\'') {
            out += c;
            for (++i; i < in.size() && in[i] != c; ++i) {
                if (in[i] == '\\' && i + 1 < in.size()) out += in[i++];
                out += in[i];
            }
            if (i < in.size()) out += in[i++];
            line_start = false;
            continue;
        }
        if (c == '\n') line_start = true;
        else if (!std::isspace(static_cast<unsigned char>(c))) line_start = false;
        out += c;
        ++i;
    }
    return out;
}

// Collapses whitespace and drops it next to brackets and before `,` and `;`.
std::string normalize(std::string_view in) {
    std::string out;
    bool space = false;
    for (char c : in) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            space = !out.empty();
            continue;
        }
        if (space && !std::string_view("),;]").contains(c) && !std::string_view("([").contains(out.back())) out += ' ';
        space = false;
        out += c;
    }
    return out;
}

// Adds the public declarations of one header to `lines`, each prefixed with its enclosing scopes.
void list(std::string_view text, std::set<std::string>& lines) {
    struct Scope {
        std::string path;
        bool parent_visible = true;
        bool public_access = true;
        bool is_enum = false;
        [[nodiscard]] bool visible() const { return parent_visible && public_access; }
    };
    std::vector<Scope> scopes{{}};
    std::string stmt;
    int depth = 0;
    auto add = [&](std::string_view s) {
        if (auto n = normalize(s); !n.empty() && scopes.back().visible()) lines.insert(scopes.back().path + " › " + n);
    };
    auto flush = [&] {
        auto s = normalize(stmt);
        stmt.clear();
        for (std::string_view access : {"public:", "private:", "protected:"})
            if (s.starts_with(access)) {
                scopes.back().public_access = access == "public:";
                s = normalize(std::string_view(s).substr(access.size()));
            }
        return s;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '"' || c == '\'') {
            stmt += c;
            for (++i; i < text.size() && text[i] != c; ++i) {
                if (text[i] == '\\') stmt += text[i++];
                stmt += text[i];
            }
            stmt += c;
            continue;
        }
        if (c == '(' || c == '[') ++depth;
        if (c == ')' || c == ']') --depth;
        if (depth > 0 || (c != ';' && c != '{' && c != '}')) {
            stmt += c;
            continue;
        }
        const auto s = flush();
        if (c == '{') {
            const bool is_class = s.starts_with("class ") || (s.contains(" class ") && !s.contains("enum class"));
            scopes.push_back({scopes.back().path.empty() ? s : scopes.back().path + " › " + s, scopes.back().visible(),
                              !is_class, s.starts_with("enum")});
            continue;
        }
        if (scopes.back().is_enum) {
            for (std::size_t from = 0; from <= s.size();) {
                const auto comma = std::min(s.find(',', from), s.size());
                add(std::string_view(s).substr(from, comma - from));
                from = comma + 1;
            }
        } else {
            add(s);
        }
        if (c == '}' && scopes.size() > 1) scopes.pop_back();
    }
}

using Semver = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;

std::optional<Semver> semver(std::string_view v) {
    std::array<std::uint64_t, 3> parts{};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto end = i < 2 ? v.find('.') : v.size();
        if (end == std::string_view::npos) return std::nullopt;
        const auto piece = v.substr(0, end);
        const auto [ptr, ec] = std::from_chars(piece.data(), piece.data() + piece.size(), parts[i]);
        if (piece.empty() || ec != std::errc{} || ptr != piece.data() + piece.size()) return std::nullopt;
        v.remove_prefix(i < 2 ? end + 1 : end);
    }
    return Semver{parts[0], parts[1], parts[2]};
}

// The listing's lines, without the `VERSION` constant: the bump is checked against the header
// line, and its value changing is not an API change.
std::set<std::string> line_set(std::string_view listing) {
    std::set<std::string> out;
    while (!listing.empty()) {
        const auto nl = listing.find('\n');
        const auto line = listing.substr(0, nl);
        listing.remove_prefix(nl == std::string_view::npos ? listing.size() : nl + 1);
        if (!line.empty() && !line.contains("constexpr std::string_view VERSION =")) out.emplace(line);
    }
    return out;
}

// Lines only in `old` as `-`, only in `now` as `+`.
std::string diff(std::string_view old, std::string_view now) {
    const auto a = line_set(old), b = line_set(now);
    std::string out;
    for (const auto& l : a)
        if (!b.contains(l)) out += "-" + l + "\n";
    for (const auto& l : b)
        if (!a.contains(l)) out += "+" + l + "\n";
    return out;
}

} // namespace

std::string render(const std::filesystem::path& include_dir) {
    std::set<std::string> lines;
    for (const auto& e : std::filesystem::directory_iterator(include_dir)) {
        if (!e.is_regular_file() || e.path().extension() != ".hpp") continue;
        std::ifstream in(e.path(), std::ios::binary);
        list(strip(std::string{std::istreambuf_iterator<char>(in), {}}), lines);
    }
    std::string out;
    for (const auto& l : lines) out += l + '\n';
    return out;
}

GateResult gate(std::string_view saved, std::string_view rendered, std::string_view version, bool update) {
    std::string_view saved_version, saved_body;
    if (const auto nl = saved.find('\n'); nl != std::string_view::npos) {
        auto head = saved.substr(0, nl);
        saved_version = head.starts_with(HEADER) ? head.substr(HEADER.size()) : std::string_view{};
        saved_body = saved.substr(nl + 1);
    }
    if (rendered == saved_body && version == saved_version) return {true, false, {}};
    const auto d = diff(saved_body, rendered);
    if (rendered != saved_body && version == saved_version)
        return {false, false,
                "the loa::view API changed: bump loa::view::VERSION (major for removed or changed items, minor for "
                "additions), then run `UPDATE_VIEW_API=1 ctest -R loa_view_api`\n" + d};
    if (!saved_version.empty()) {
        const auto old = semver(saved_version), now = semver(version);
        if (!old || !now) return {false, false, "versions must be major.minor.patch"};
        if (!(*now > *old))
            return {false, false, std::format("loa::view::VERSION {} must be greater than api.txt's {}", version, saved_version)};
        const bool removed = d.starts_with('-') || d.contains("\n-");
        const bool added = d.starts_with('+') || d.contains("\n+");
        // On 0.x the minor part is the major one.
        auto major = [](Semver v) {
            return std::get<0>(v) == 0 ? std::pair{std::uint64_t{0}, std::get<1>(v)} : std::pair{std::get<0>(v), std::uint64_t{0}};
        };
        auto minor = [](Semver v) { return std::get<0>(v) == 0 ? v : Semver{std::get<0>(v), std::get<1>(v), 0}; };
        if (removed && !(major(*now) > major(*old)))
            return {false, false,
                    std::format("items were removed or changed, which needs a major bump of loa::view::VERSION (from {}, now {})\n{}",
                                saved_version, version, d)};
        if (added && !(minor(*now) > minor(*old)))
            return {false, false,
                    std::format("items were added, which needs at least a minor bump of loa::view::VERSION (from {}, now {})\n{}",
                                saved_version, version, d)};
    }
    if (!update)
        return {false, false,
                std::format("api.txt is stale for loa::view::VERSION {}: run `UPDATE_VIEW_API=1 ctest -R loa_view_api`\n{}", version, d)};
    return {true, true, {}};
}

} // namespace loa::view::api
