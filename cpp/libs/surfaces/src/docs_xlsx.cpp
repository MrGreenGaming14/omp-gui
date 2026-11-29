// XLSX: shared strings, number formats (dates, durations), shared formulas, cell blocks for the
// agent and a grid rendering of each sheet's top-left corner.

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <unordered_map>

#include "loa/surfaces/docs.hpp"
#include "ooxml.hpp"

namespace loa::surfaces::docs::detail {

namespace {

constexpr std::uint32_t MAX_ROWS = 1'048'576, MAX_COLUMNS = 16'384, RENDER_ROWS = 50, RENDER_COLUMNS = 20;
constexpr float COLUMN_WIDTH = 64.0F, ROW_HEIGHT = 20.0F, ROW_HEADER_WIDTH = 40.0F, CELL_PADDING = 3.0F;
constexpr std::uint64_t MAX_BLOCK_CELLS = 10'000;

struct Failure {
    Error error;
};
[[noreturn]] void invalid(std::string msg) { throw Failure{Error(Errc::parse, std::move(msg))}; }
[[noreturn]] void reject(std::string msg) { throw Failure{Error(Errc::invalid_argument, std::move(msg))}; }

using Pos = std::pair<std::uint32_t, std::uint32_t>; // row, column
std::uint64_t key(Pos p) { return std::uint64_t{p.first} << 32 | p.second; }

std::string column_name(std::uint32_t col) { return (col < 26 ? "" : column_name(col / 26 - 1)) + char('A' + col % 26); }
std::string address(Pos p) { return column_name(p.second) + std::to_string(std::uint64_t{p.first} + 1); }

// `B3`, `$B$3`, `b3` -> (2, 1).
std::optional<Pos> parse_cell(std::string_view s) {
    if (s.starts_with('$')) s.remove_prefix(1);
    std::uint64_t col = 0;
    std::size_t i = 0;
    for (; i < s.size() && std::isalpha(static_cast<unsigned char>(s[i])); ++i) col = std::min<std::uint64_t>(col * 26 + (std::toupper(s[i]) - 'A') + 1, UINT32_MAX);
    if (i < s.size() && s[i] == '$') ++i;
    std::uint32_t row = 0;
    const auto [end, ec] = std::from_chars(s.data() + i, s.data() + s.size(), row);
    if (i == s.size() || ec != std::errc{} || end != s.data() + s.size() || row < 1 || row > MAX_ROWS || col < 1 || col > MAX_COLUMNS) return std::nullopt;
    return Pos{row - 1, std::uint32_t(col - 1)};
}

// ---- cells --------------------------------------------------------------------------------

struct Cell {
    enum class Kind : std::uint8_t { Empty, String, Float, Bool, Error, DateTime, Duration } kind = Kind::Empty;
    double num = 0;
    std::string text; // string, error, ISO date or duration
    bool serial = true; // date times from `t="d"` have no serial
};

std::string iso_datetime(double v, bool is_1904) {
    const double time = v - std::trunc(v);
    auto ms = std::uint64_t(std::llround(time * 86'400'000.0));
    if (ms >= 86'400'000) return iso_datetime(std::floor(v) + 1.0, is_1904);
    using namespace std::chrono;
    const auto n = std::min<std::int64_t>(std::max<std::int64_t>(std::int64_t(std::floor(v)), 0), is_1904 ? 2'957'003 : 2'958'465);
    year_month_day d = 1900y / 2 / 29; // Excel's phantom leap day
    if (is_1904 || n != 60) d = sys_days(is_1904 ? 1904y / 1 / 1 : n < 60 ? 1899y / 12 / 31 : 1899y / 12 / 30) + days(n);
    return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}{}", int(d.year()), unsigned(d.month()), unsigned(d.day()), ms / 3'600'000, ms / 60'000 % 60,
                       ms / 1000 % 60, ms % 1000 ? std::format(".{:03}", ms % 1000) : "");
}

std::string iso_duration(double v) {
    const auto ms = std::llround(v * 86'400'000.0);
    const auto a = std::uint64_t(std::llabs(ms));
    return std::format("{}PT{}H{}M{}{}S", ms < 0 ? "-" : "", a / 3'600'000, a / 60'000 % 60, a / 1000 % 60, a % 1000 ? std::format(".{:03}", a % 1000) : "");
}

// Excel's General format, roughly: integers plain, tiny and huge numbers in scientific notation.
std::string general(double v) {
    if (std::isnan(v)) return "NaN";
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    if (v == std::trunc(v) && std::abs(v) < 1e15) return std::format("{:.0f}", v);
    if (v != 0.0 && (std::abs(v) >= 1e15 || std::abs(v) < 1e-4)) {
        std::string s = std::format("{:.4e}", v);
        const auto e = s.find('e');
        const bool neg = s[e + 1] == '-';
        std::string exp = s.substr(e + 2);
        exp.erase(0, std::min(exp.find_first_not_of('0'), exp.size() - 1));
        return s.substr(0, e + 1) + (neg ? "-" : "") + exp;
    }
    std::string s = std::format("{:.9f}", v);
    s.erase(s.find_last_not_of('0') + 1);
    if (s.ends_with('.')) s.pop_back();
    return s;
}

// The shown text and its alignment (0 left, 0.5 center, 1 right).
std::pair<std::string, float> display(const Cell& c) {
    switch (c.kind) {
    case Cell::Kind::Empty: return {"", 0.0F};
    case Cell::Kind::String: return {c.text, 0.0F};
    case Cell::Kind::Float: return {general(c.num), 1.0F};
    case Cell::Kind::Bool: return {c.num != 0 ? "TRUE" : "FALSE", 0.5F};
    case Cell::Kind::Error: return {c.text, 0.5F};
    case Cell::Kind::Duration: {
        const auto s = std::llround(c.num * 86'400.0);
        const auto a = std::uint64_t(std::llabs(s));
        return {std::format("{}{}:{:02}:{:02}", s < 0 ? "-" : "", a / 3600, a / 60 % 60, a % 60), 1.0F};
    }
    case Cell::Kind::DateTime:
        if (!c.serial) return {c.text, 1.0F};
        if (c.num < 1.0) return {c.text.substr(11, 8), 1.0F};
        return {c.num == std::trunc(c.num) ? c.text.substr(0, 10) : c.text.substr(0, 10) + " " + c.text.substr(11, 8), 1.0F};
    }
    return {"", 0.0F};
}

json::Value cell_json(const Cell& c) {
    static constexpr std::string_view TYPES[] = {"empty", "string", "float", "bool", "error", "date_time", "duration"};
    json::Value out = json::Object{{"type", TYPES[std::size_t(c.kind)]}};
    if (c.kind == Cell::Kind::String || c.kind == Cell::Kind::Error) out.set("value", c.text);
    if (c.kind == Cell::Kind::Float) out.set("value", c.num);
    if (c.kind == Cell::Kind::Bool) out.set("value", c.num != 0);
    if (c.kind == Cell::Kind::DateTime || c.kind == Cell::Kind::Duration)
        out.set("value", json::Object{{"serial", c.serial ? json::Value(c.num) : json::Value(nullptr)}, {"iso", c.text}});
    return out;
}

enum class NumFormat : std::uint8_t { Other, DateTime, Duration };

// Date and time codes outside quotes, escapes and brackets; `[h]`-style elapsed time is a duration.
NumFormat custom_format(std::string_view f) {
    bool escaped = false, quoted = false, ampm = false, elapsed = false;
    int brackets = 0;
    char prev = ' ';
    for (const char c : f) {
        const char lower = char(std::tolower(static_cast<unsigned char>(c)));
        if (escaped) escaped = false;
        else if (quoted) quoted = c != '"';
        else if (c == '_' || c == '\\' || c == '*') escaped = true;
        else if (c == '"') quoted = true;
        else if (c == ';') return NumFormat::Other;
        else if (c == '[') ++brackets;
        else if (c == ']' && brackets == 1 && elapsed) return NumFormat::Duration;
        else if (c == ']') brackets = std::max(brackets - 1, 0);
        else if (lower == 'a' && !ampm && brackets == 0) ampm = true;
        else if (std::string_view("pm/").find(lower) != std::string_view::npos && ampm && brackets == 0) return NumFormat::DateTime;
        else if (std::string_view("dmhys").find(lower) != std::string_view::npos && !ampm && brackets == 0) return NumFormat::DateTime;
        else if (!(elapsed && lower == std::tolower(prev))) elapsed = prev == '[' && std::string_view("mhs").find(lower) != std::string_view::npos;
        prev = c;
    }
    return NumFormat::Other;
}

NumFormat builtin_format(std::size_t id) {
    if ((id >= 14 && id <= 22) || (id >= 27 && id <= 36) || id == 45 || id == 47 || (id >= 50 && id <= 58)) return NumFormat::DateTime;
    return id == 46 ? NumFormat::Duration : NumFormat::Other;
}

// `_xHHHH_` escapes (with surrogate pairs) as UTF-8.
std::string unescape(std::string_view s) {
    std::string out;
    const auto unit = [&](std::size_t i) -> std::optional<std::uint32_t> {
        std::uint32_t v = 0;
        if (i + 7 > s.size() || s[i] != '_' || s[i + 1] != 'x' || s[i + 6] != '_') return std::nullopt;
        if (std::from_chars(s.data() + i + 2, s.data() + i + 6, v, 16).ptr != s.data() + i + 6) return std::nullopt;
        return v;
    };
    for (std::size_t i = 0; i < s.size();) {
        auto u = unit(i);
        if (!u) {
            out += s[i++];
            continue;
        }
        i += 7;
        if (*u >= 0xD800 && *u <= 0xDBFF) {
            const auto low = unit(i);
            if (low && *low >= 0xDC00 && *low <= 0xDFFF) *u = 0x10000 + ((*u - 0xD800) << 10) + (*low - 0xDC00), i += 7;
            else *u = 0xFFFD;
        }
        if (*u >= 0xDC00 && *u <= 0xDFFF) *u = 0xFFFD;
        const int n = *u < 0x80 ? 1 : *u < 0x800 ? 2 : *u < 0x10000 ? 3 : 4;
        out += char((n == 1 ? 0 : 0xF00 >> n) | (*u >> (6 * (n - 1))));
        for (int k = n - 2; k >= 0; --k) out += char(0x80 | ((*u >> (6 * k)) & 0x3F));
    }
    return out;
}

// A shared string or inline string: its `t` runs, phonetic runs left out.
std::string read_string(const pugi::xml_node& node) {
    std::string out;
    ooxml::each(node, [&](const pugi::xml_node& e) {
        if (ooxml::local_name(e) == "rPh") return false;
        if (ooxml::local_name(e) != "t") return true;
        std::string_view v = e.text().get();
        if (std::string_view(e.attribute("xml:space").value()) != "preserve") {
            v.remove_prefix(std::min(v.find_first_not_of(" \t\r\n"), v.size()));
            v = v.substr(0, v.find_last_not_of(" \t\r\n") + 1);
        }
        out += unescape(v);
        return false;
    });
    return out;
}

// ---- shared formulas ----------------------------------------------------------------------

// A reference token moved by (rows, cols); `$` parts stay. None when it isn't a reference.
std::optional<std::string> shift(std::string_view token, std::int64_t rows, std::int64_t cols) {
    std::string out;
    for (std::size_t from = 0, part = 0;; ++part) {
        const auto colon = token.find(':', from);
        std::string_view r = token.substr(from, colon == std::string_view::npos ? colon : colon - from);
        std::size_t i = 0;
        const bool abs_col = i < r.size() && r[i] == '$' && (i += 1);
        std::uint64_t col = 0;
        const std::size_t letters = i;
        for (; i < r.size() && std::isalpha(static_cast<unsigned char>(r[i])); ++i) col = col * 26 + (std::toupper(r[i]) - 'A') + 1;
        const bool has_col = i > letters;
        const bool abs_row = (i < r.size() && r[i] == '$' && (i += 1)) || (abs_col && !has_col);
        std::uint64_t row = 0;
        const std::size_t digits = i;
        for (; i < r.size() && std::isdigit(static_cast<unsigned char>(r[i])); ++i) row = row * 10 + (r[i] - '0');
        const bool has_row = i > digits;
        if (i != r.size() || (!has_col && !has_row) || (has_col && col > MAX_COLUMNS) || row > MAX_ROWS || (part > 0 && colon != std::string_view::npos))
            return std::nullopt;
        if (has_col && !abs_col) col += cols;
        if (has_row && !abs_row) row += rows;
        if ((has_col && (col < 1 || col > MAX_COLUMNS)) || (has_row && (row < 1 || row > MAX_ROWS))) return std::nullopt;
        out += (part ? ":" : "") + std::string(abs_col && has_col ? "$" : "") + (has_col ? column_name(std::uint32_t(col - 1)) : "") + (abs_row ? "$" : "") +
               (has_row ? std::to_string(row) : "");
        if (colon == std::string_view::npos) return part == 0 && !(has_col && has_row) ? std::nullopt : std::optional(out);
        from = colon + 1;
    }
}

// The formula of a shared group's anchor, rewritten for the cell `rows` x `cols` away.
std::string expand(std::string_view formula, std::int64_t rows, std::int64_t cols) {
    std::string out;
    bool quoted = false;
    std::size_t start = 0;
    const auto flush = [&](std::size_t end, bool call) {
        const auto t = formula.substr(start, end - start);
        const auto moved = call || t.empty() ? std::nullopt : shift(t, rows, cols);
        out += moved ? *moved : std::string(t);
    };
    for (std::size_t i = 0; i < formula.size(); ++i) {
        const char c = formula[i];
        if (!quoted && (std::isalnum(static_cast<unsigned char>(c)) || std::string_view("\\._$:").find(c) != std::string_view::npos)) continue;
        flush(i, c == '(');
        out += c;
        start = i + 1;
        quoted ^= c == '"';
    }
    flush(formula.size(), false);
    return out;
}

// ---- reading ------------------------------------------------------------------------------

struct Sheet {
    std::string name;
    std::unordered_map<std::uint64_t, Cell> values;
    std::unordered_map<std::uint64_t, std::string> formulas;
    std::optional<std::pair<Pos, Pos>> used;
    const Cell& value(Pos p) const {
        static const Cell empty;
        const auto it = values.find(key(p));
        return it == values.end() ? empty : it->second;
    }
};

class Reader {
  public:
    explicit Reader(ooxml::Package pkg) : pkg_(std::move(pkg)) {}

    std::vector<Sheet> read() {
        std::string workbook = "xl/workbook.xml";
        for (const auto& rel : take(pkg_.rels("")))
            if (rel.kind.ends_with("/officeDocument")) workbook = rel.target;
        const auto rels = take(pkg_.rels(workbook));
        const auto part = [&](std::string_view kind, std::string_view fallback) { // the usual name when unrelated
            const auto it = std::ranges::find_if(rels, [&](const ooxml::Rel& r) { return r.kind.ends_with(kind); });
            return take(pkg_.xml(it != rels.end() ? it->target : ooxml::resolve_target(workbook, fallback)));
        };
        if (auto doc = part("/sharedStrings", "sharedStrings.xml"))
            ooxml::each(*doc, [&](const pugi::xml_node& e) {
                if (ooxml::local_name(e) == "si") strings_.push_back(read_string(e));
                return ooxml::local_name(e) != "si";
            });
        if (auto doc = part("/styles", "styles.xml")) read_styles(*doc);
        auto book = take(pkg_.xml(workbook));
        if (!book) invalid(workbook + " is missing");
        std::vector<Sheet> sheets;
        ooxml::each(*book, [&](const pugi::xml_node& e) {
            if (ooxml::local_name(e) == "workbookPr") is_1904_ = ooxml::attr(e, "date1904") == "1" || ooxml::attr(e, "date1904") == "true";
            if (ooxml::local_name(e) != "sheet") return true;
            const auto id = ooxml::attr(e, "id"); // `r:id`
            const auto rel = std::ranges::find_if(rels, [&](const ooxml::Rel& r) { return id && r.id == *id; });
            if (rel == rels.end()) invalid("sheet relationship not found");
            if (rel->kind.ends_with("/worksheet")) sheets.push_back(read_sheet(std::string(ooxml::attr(e, "name").value_or("")), rel->target));
            return false;
        });
        return sheets;
    }

  private:
    template <typename T>
    static T take(Result<T> r) {
        if (!r) throw Failure{std::move(r.error())};
        return std::move(*r);
    }

    void read_styles(const pugi::xml_document& doc) {
        std::unordered_map<std::size_t, NumFormat> custom;
        ooxml::each(doc, [&](const pugi::xml_node& e) {
            const auto id = ooxml::attr(e, "numFmtId").transform([](auto v) { return std::size_t(std::strtoul(std::string(v).c_str(), nullptr, 10)); });
            if (ooxml::local_name(e) == "numFmt" && id) custom[*id] = custom_format(ooxml::attr(e, "formatCode").value_or(""));
            if (ooxml::local_name(e) == "cellXfs")
                for (const auto& xf : e.children())
                    if (ooxml::local_name(xf) == "xf") {
                        const auto xid = ooxml::attr(xf, "numFmtId").transform([](auto v) { return std::size_t(std::strtoul(std::string(v).c_str(), nullptr, 10)); });
                        formats_.push_back(!xid ? NumFormat::Other : custom.contains(*xid) ? custom[*xid] : builtin_format(*xid));
                    }
            return ooxml::local_name(e) != "cellXfs";
        });
    }

    Cell value(std::string_view v, std::string_view type, std::optional<std::string_view> style) const {
        if (type == "s") {
            const auto i = std::strtoul(std::string(v).c_str(), nullptr, 10);
            if (i >= strings_.size()) invalid("cell string index not found in the shared strings");
            return {Cell::Kind::String, 0, strings_[i]};
        }
        if (type == "b") return {Cell::Kind::Bool, double(v == "1" || v == "true")};
        if (type == "e") return {Cell::Kind::Error, 0, std::string(v)};
        if (type == "d") return {Cell::Kind::DateTime, 0, std::string(v), false};
        if (type == "str" || type == "inlineStr") return {Cell::Kind::String, 0, unescape(v)};
        if (v.empty()) return {};
        double n = 0;
        if (std::from_chars(v.data() + (v.starts_with('+')), v.data() + v.size(), n).ptr != v.data() + v.size()) return {Cell::Kind::String, 0, std::string(v)};
        const auto xf = style ? std::strtoul(std::string(*style).c_str(), nullptr, 10) : 0;
        const auto format = xf < formats_.size() ? formats_[xf] : NumFormat::Other;
        if (format == NumFormat::DateTime) return {Cell::Kind::DateTime, n, iso_datetime(n, is_1904_)};
        if (format == NumFormat::Duration) return {Cell::Kind::Duration, n, iso_duration(n)};
        return {Cell::Kind::Float, n};
    }

    Sheet read_sheet(std::string name, const std::string& path) {
        auto doc = take(pkg_.xml(path));
        if (!doc) invalid("worksheet " + name + " not found");
        Sheet sheet{std::move(name), {}, {}, std::nullopt};
        std::unordered_map<std::string, std::pair<std::string, Pos>> shared; // si -> anchor formula and cell
        Pos at{0, 0};
        ooxml::each(*doc, [&](const pugi::xml_node& e) {
            const auto n = ooxml::local_name(e);
            if (n == "row") {
                if (const auto r = ooxml::attr(e, "r")) at.first = std::uint32_t(std::strtoul(std::string(*r).c_str(), nullptr, 10)) - 1;
                at.second = 0;
                return true;
            }
            if (n != "c") return n != "sheetData" ? n == "worksheet" : true;
            Pos pos = at;
            if (const auto r = ooxml::attr(e, "r")) pos = parse_cell(*r).value_or(at);
            at = {pos.first, pos.second + 1};
            const auto type = ooxml::attr(e, "t").value_or("n");
            Cell cell;
            for (const auto& c : e.children()) {
                const auto cn = ooxml::local_name(c);
                if (cn == "v") cell = value(c.text().get(), type, ooxml::attr(e, "s"));
                if (cn == "is") cell = {Cell::Kind::String, 0, read_string(c)};
                if (cn != "f") continue;
                std::string formula = c.text().get();
                if (ooxml::attr(c, "t") == "shared") {
                    const std::string si(ooxml::attr(c, "si").value_or(""));
                    if (ooxml::attr(c, "ref")) shared[si] = {formula, pos};
                    else if (const auto it = shared.find(si); it != shared.end())
                        formula = expand(it->second.first, std::int64_t(pos.first) - it->second.second.first, std::int64_t(pos.second) - it->second.second.second);
                }
                if (!formula.empty()) sheet.formulas[key(pos)] = std::move(formula);
            }
            if (cell.kind != Cell::Kind::Empty) sheet.values[key(pos)] = std::move(cell);
            if (cell.kind != Cell::Kind::Empty || sheet.formulas.contains(key(pos))) {
                auto& u = sheet.used;
                u = u ? std::pair{Pos{std::min(u->first.first, pos.first), std::min(u->first.second, pos.second)},
                                  Pos{std::max(u->second.first, pos.first), std::max(u->second.second, pos.second)}}
                      : std::pair{pos, pos};
            }
            return false;
        });
        return sheet;
    }

    ooxml::Package pkg_;
    std::vector<std::string> strings_;
    std::vector<NumFormat> formats_;
    bool is_1904_ = false;
};

// ---- the document -------------------------------------------------------------------------

class XlsxDoc final : public Paged {
  public:
    std::vector<Sheet> sheets;

    std::size_t page_count() const override { return sheets.size(); }
    Result<PageSize> page_size(std::size_t index) const override {
        if (index >= sheets.size()) return page_range(index, sheets.size());
        const auto [rows, cols] = extent(sheets[index]);
        return PageSize{ROW_HEADER_WIDTH + float(cols) * COLUMN_WIDTH, float(rows + 1) * ROW_HEIGHT};
    }
    std::optional<Result<json::Value>> query(const DataQuery& q) const override {
        try {
            if (q.kind == "sheets") {
                json::Array out;
                for (const auto& s : sheets) {
                    const auto [first, last] = s.used.value_or(std::pair{Pos{}, Pos{}});
                    out.emplace_back(json::Object{{"name", s.name}, {"rows", std::uint64_t(s.used ? last.first - first.first + 1 : 0)},
                                                  {"columns", std::uint64_t(s.used ? last.second - first.second + 1 : 0)},
                                                  {"start", s.used ? json::Value(address(first)) : json::Value(nullptr)}});
                }
                return json::Value(std::move(out));
            }
            if (q.kind == "cells") return cells(q.sheet, q.range);
        } catch (Failure& f) {
            return std::unexpected(std::move(f.error));
        }
        return std::nullopt;
    }
    Result<Rgba> render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const override;

  private:
    static std::pair<std::uint32_t, std::uint32_t> extent(const Sheet& s) {
        if (!s.used) return {1, 1};
        return {std::min(s.used->second.first + 1, RENDER_ROWS), std::min(s.used->second.second + 1, RENDER_COLUMNS)};
    }

    const Sheet& sheet(const std::optional<std::string>& name) const {
        if (sheets.empty()) reject("the workbook has no sheets");
        if (!name) return sheets.front();
        const auto lower = [](std::string s) {
            std::ranges::transform(s, s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return s;
        };
        for (const auto& s : sheets)
            if (s.name == *name || lower(s.name) == lower(*name)) return s;
        std::string names;
        for (const auto& s : sheets) names += (names.empty() ? "" : ", ") + s.name;
        reject(std::format("no sheet named `{}`, the sheets are: {}", *name, names));
    }

    json::Value cells(const std::optional<std::string>& sheet_name, std::string_view range) const {
        const Sheet& s = sheet(sheet_name);
        const auto colon = range.find(':');
        const auto parse = [&](std::string_view t) {
            const auto p = parse_cell(t.substr(std::min(t.find_first_not_of(' '), t.size()), t.find_last_not_of(' ') + 1));
            if (!p) reject(std::format("`{}` is not a cell in A1 notation such as B3", t));
            return *p;
        };
        const Pos a = parse(range.substr(0, colon)), b = colon == std::string_view::npos ? a : parse(range.substr(colon + 1));
        Pos first{std::min(a.first, b.first), std::min(a.second, b.second)}, last{std::max(a.first, b.first), std::max(a.second, b.second)};
        const Pos used_end = s.used ? s.used->second : first; // clipped to the used area
        last = {std::max(std::min(last.first, used_end.first), first.first), std::max(std::min(last.second, used_end.second), first.second)};
        const std::string name = address(first) + (first == last ? "" : ":" + address(last));
        const auto count = (std::uint64_t{last.first} - first.first + 1) * (std::uint64_t{last.second} - first.second + 1);
        if (count > MAX_BLOCK_CELLS) reject(std::format("range {} has {} cells, request at most {} at a time", name, count, MAX_BLOCK_CELLS));
        json::Array rows;
        for (auto r = first.first; r <= last.first; ++r) {
            json::Array row;
            for (auto c = first.second; c <= last.second; ++c) {
                const auto f = s.formulas.find(key({r, c}));
                row.emplace_back(json::Object{{"address", address({r, c})}, {"value", cell_json(s.value({r, c}))},
                                              {"formula", f == s.formulas.end() ? json::Value(nullptr) : json::Value(f->second)}});
            }
            rows.emplace_back(std::move(row));
        }
        return json::Object{{"sheet", s.name}, {"range", name}, {"rows", std::move(rows)}};
    }
};

Result<Rgba> XlsxDoc::render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const {
    auto size = page_size(index);
    if (!size) return std::unexpected(size.error());
    const Sheet& sheet = sheets[index];
    const auto [rows, cols] = extent(sheet);
    const auto [width, height] = size->pixels(scale);
    const float w = float(width), h = float(height), col_w = COLUMN_WIDTH * scale, row_h = ROW_HEIGHT * scale, head_w = ROW_HEADER_WIDTH * scale;
    const float px = opts.typography.cell * scale, pad = CELL_PADDING * scale, avail = col_w - 2.0F * pad;
    const float top = (row_h - fonts.line_height(px)) / 2.0F;
    const auto& pal = opts.palette;
    const auto width_of = [&](std::string_view t) { return fonts.text_width(t, px, false); };
    Canvas canvas(width, height, pal.page);
    canvas.fill_rect(0, 0, w, row_h, pal.header);
    canvas.fill_rect(0, 0, head_w, h, pal.header);
    for (std::uint32_t c = 1; c <= cols; ++c) canvas.fill_rect(std::min(head_w + float(c) * col_w, w - 1), 0, 1, h, pal.grid);
    for (std::uint32_t r = 1; r <= rows; ++r) canvas.fill_rect(0, std::min(float(r + 1) * row_h, h - 1), w, 1, pal.grid);
    canvas.fill_rect(head_w, 0, 1, h, pal.rule);
    canvas.fill_rect(0, row_h, w, 1, pal.rule);
    for (std::uint32_t c = 0; c < cols; ++c) {
        const auto name = column_name(c);
        canvas.draw_text(fonts, px, false, pal.header_text, head_w + float(c) * col_w + (col_w - width_of(name)) / 2, top, name);
    }
    for (std::uint32_t r = 0; r < rows; ++r) {
        const float y = float(r + 1) * row_h + top;
        const auto number = std::to_string(r + 1);
        canvas.draw_text(fonts, px, false, pal.header_text, (head_w - width_of(number)) / 2, y, number);
        for (std::uint32_t c = 0; c < cols; ++c) {
            auto [text, align] = display(sheet.value({r, c}));
            text = text.substr(0, text.find('\n'));
            if (align == 1.0F && width_of(text) > avail) { // numbers that don't fit show as ###
                text.assign(std::min<std::size_t>(std::size_t(std::max(avail / std::max(width_of("#"), 1.0F), 0.0F)), 64), '#');
            } else {
                while (!text.empty() && width_of(text) > avail) { // clip whole UTF-8 characters
                    text.pop_back();
                    while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0) == 0x80) text.pop_back();
                }
            }
            canvas.draw_text(fonts, px, false, pal.text, head_w + float(c) * col_w + pad + (avail - width_of(text)) * align, y, text);
        }
    }
    return std::move(canvas).into_rgba();
}

} // namespace

Result<std::unique_ptr<Paged>> open_xlsx(std::span<const std::uint8_t> bytes) {
    try {
        auto pkg = ooxml::Package::open(bytes);
        if (!pkg) return std::unexpected(pkg.error());
        auto doc = std::make_unique<XlsxDoc>();
        doc->sheets = Reader(std::move(*pkg)).read();
        return std::unique_ptr<Paged>(std::move(doc));
    } catch (Failure& f) {
        return std::unexpected(std::move(f.error));
    } catch (const std::exception&) {
        return fail(Errc::parse, "malformed workbook part");
    }
}

} // namespace loa::surfaces::docs::detail
