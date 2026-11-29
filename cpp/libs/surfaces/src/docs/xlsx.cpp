// The workbook reader follows calamine 0.38: worksheets from the workbook
// relationships, shared strings, number formats for date and duration
// detection, cell types, error values and shared formulas, with calamine's
// error texts.
#include "loa/surfaces/docs/xlsx.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <unordered_map>
#include <utility>

#include <pugixml.hpp>

#include "loa/surfaces/docs/ooxml.hpp"

namespace loa::surfaces::docs {

namespace {

using xlsx::MAX_COLUMNS;
using xlsx::MAX_ROWS;

// Most `#` shown instead of a number too wide for its cell, as Excel does.
constexpr std::size_t MAX_HASHES = 64;

// Horizontal alignment as the fraction of the free cell width left of the text.
constexpr float LEFT = 0.0F;
constexpr float CENTER = 0.5F;
constexpr float RIGHT = 1.0F;

// A 0-based (row, column) cell position.
using Pos = std::pair<std::uint32_t, std::uint32_t>;

struct Area {
    Pos start;
    Pos end;
    [[nodiscard]] std::uint64_t len() const {
        return (std::uint64_t{end.first} - start.first + 1) * (std::uint64_t{end.second} - start.second + 1);
    }
    [[nodiscard]] Area include(Pos p) const {
        return {{std::min(start.first, p.first), std::min(start.second, p.second)},
                {std::max(end.first, p.first), std::max(end.second, p.second)}};
    }
};

std::uint64_t key(Pos p) { return (std::uint64_t{p.first} << 32) | p.second; }

[[noreturn]] void fail(std::string message) { throw DocsError::invalid(Format::Xlsx, std::move(message)); }

// Rust's saturating float casts.
std::uint64_t sat_u64(double v) {
    if (!(v > 0)) return 0;
    return v >= 18446744073709551615.0 ? std::numeric_limits<std::uint64_t>::max() : static_cast<std::uint64_t>(v);
}

std::int64_t sat_i64(double v) {
    if (std::isnan(v)) return 0;
    if (v >= 9223372036854775807.0) return std::numeric_limits<std::int64_t>::max();
    return v <= -9223372036854775808.0 ? std::numeric_limits<std::int64_t>::min() : static_cast<std::int64_t>(v);
}

// Rust `f64::fract`.
double fract(double v) { return v - std::trunc(v); }

// calamine `excel_to_standard_datetime` in ISO 8601; serial 60 is Excel's fictional 1900-02-29.
std::string iso_datetime(double v, bool is_1904) {
    const double time = fract(v);
    std::uint64_t milli = sat_u64(std::round(fract(time * 86400.0) * 1000.0));
    std::uint64_t secs = sat_u64(time * 86400.0);
    if (milli == 1000) {
        secs += 1;
        milli = 0;
    }
    if (secs == 86400) return iso_datetime(std::floor(v) + 1.0, is_1904);
    using namespace std::chrono;
    const std::uint64_t n = std::min<std::uint64_t>(sat_u64(std::floor(v)), is_1904 ? 2'957'003 : 2'958'465);
    year_month_day d = 1900y / 2 / 29;
    if (is_1904 || n != 60)
        d = sys_days(is_1904 ? 1904y / 1 / 1 : n < 60 ? 1899y / 12 / 31 : 1899y / 12 / 30) + days(static_cast<int>(n));
    return std::format("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}{}", static_cast<int>(d.year()), static_cast<unsigned>(d.month()),
                       static_cast<unsigned>(d.day()), secs / 3600, secs / 60 % 60, secs % 60,
                       milli == 0 ? std::string() : std::format(".{:03}", milli));
}

struct Hms {
    const char* sign;
    std::uint64_t h, m, s, ms;
};

// Sign, hours, minutes, seconds and milliseconds of a span of `ms` milliseconds.
Hms hms(std::int64_t ms) {
    const std::uint64_t abs = ms < 0 ? 0 - static_cast<std::uint64_t>(ms) : static_cast<std::uint64_t>(ms);
    return {ms < 0 ? "-" : "", abs / 3'600'000, abs / 60'000 % 60, abs / 1000 % 60, abs % 1000};
}

Cell duration(double v) {
    const auto t = hms(sat_i64(std::round(v * 86'400'000.0)));
    const std::string frac = t.ms == 0 ? std::string() : std::format(".{:03}", t.ms);
    return {Cell::Duration{v, std::format("{}PT{}H{}M{}{}S", t.sign, t.h, t.m, t.s, frac)}};
}

// The text a cell shows and its alignment, Excel style: numbers and dates
// right, booleans and errors centered, text left.
std::pair<std::string, float> display(const Cell& cell) {
    return std::visit(
        [](const auto& x) -> std::pair<std::string, float> {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Cell::Empty>) {
                return {"", LEFT};
            } else if constexpr (std::is_same_v<T, Cell::String>) {
                return {x.value, LEFT};
            } else if constexpr (std::is_same_v<T, Cell::Float>) {
                return {xlsx::general(x.value), RIGHT};
            } else if constexpr (std::is_same_v<T, Cell::Int>) {
                return {std::to_string(x.value), RIGHT};
            } else if constexpr (std::is_same_v<T, Cell::Bool>) {
                return {x.value ? "TRUE" : "FALSE", CENTER};
            } else if constexpr (std::is_same_v<T, Cell::Error>) {
                return {x.value, CENTER};
            } else if constexpr (std::is_same_v<T, Cell::Duration>) {
                // Rounded to whole seconds, unlike the ISO text.
                std::int64_t ms = 0;
                const std::int64_t secs = sat_i64(std::round(x.serial.value_or(0.0) * 86'400.0));
                if (__builtin_mul_overflow(secs, std::int64_t{1000}, &ms))
                    ms = secs < 0 ? std::numeric_limits<std::int64_t>::min() : std::numeric_limits<std::int64_t>::max();
                const auto t = hms(ms);
                return {std::format("{}{}:{:02}:{:02}", t.sign, t.h, t.m, t.s), RIGHT};
            } else {
                // The ISO text (`YYYY-MM-DDTHH:MM:SS`) holds the parts a stored serial shows.
                if (!x.serial) return {x.iso, RIGHT};
                const std::string date = x.iso.substr(0, 10), time = x.iso.substr(11, 8);
                if (*x.serial < 1.0) return {time, RIGHT};
                return {fract(*x.serial) == 0.0 ? date : date + " " + time, RIGHT};
            }
        },
        cell.v);
}

// ---------------------------------------------------------------------------
// Number formats, as calamine `formats.rs`.

enum class CellFormat : std::uint8_t { Other, DateTime, TimeDelta };

std::vector<char32_t> code_points(std::string_view s) {
    std::vector<char32_t> out;
    for (std::size_t i = 0; i < s.size();) {
        const auto b = static_cast<unsigned char>(s[i]);
        const std::size_t n = std::min<std::size_t>(b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4, s.size() - i);
        char32_t c = n == 1 ? b : n == 2 ? (b & 0x1F) : n == 3 ? (b & 0x0F) : (b & 0x07);
        for (std::size_t k = 1; k < n; ++k) c = (c << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        out.push_back(c);
        i += n;
    }
    return out;
}

char32_t ascii_lower(char32_t c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

CellFormat detect_custom_number_format(std::string_view format) {
    bool escaped = false, is_quote = false, hms_ = false, ap = false;
    std::uint8_t brackets = 0;
    char32_t prev = ' ';
    for (const char32_t s : code_points(format)) {
        if (escaped) escaped = false;
        else if (s == '_' || s == '\\' || s == '*') escaped = true;
        else if (s == '"' && is_quote) is_quote = false;
        else if (is_quote) {
        } else if (s == '"') is_quote = true;
        else if (s == ';') return CellFormat::Other;
        else if (s == '[') brackets = static_cast<std::uint8_t>(brackets + 1);
        else if (s == ']' && brackets == 1 && hms_) return CellFormat::TimeDelta;
        else if (s == ']') brackets = brackets == 0 ? 0 : static_cast<std::uint8_t>(brackets - 1);
        else if ((s == 'a' || s == 'A') && !ap && brackets == 0) ap = true;
        else if ((s == 'p' || s == 'm' || s == '/' || s == 'P' || s == 'M') && ap && brackets == 0)
            return CellFormat::DateTime;
        else if (std::u32string_view(U"dmhysDMHYS").find(s) != std::u32string_view::npos && !ap && brackets == 0)
            return CellFormat::DateTime;
        else if (hms_ && ascii_lower(s) == ascii_lower(prev)) {
        } else {
            hms_ = prev == '[' && std::u32string_view(U"mhsMHS").find(s) != std::u32string_view::npos;
        }
        prev = s;
    }
    return CellFormat::Other;
}

CellFormat builtin_format_by_id(std::string_view id) {
    static constexpr std::string_view dates[] = {"14", "15", "16", "17", "18", "19", "20", "21", "22", "45", "47",
                                                 "27", "28", "29", "30", "31", "32", "33", "34", "35", "36", "50",
                                                 "51", "52", "53", "54", "55", "56", "57", "58"};
    if (std::ranges::find(dates, id) != std::end(dates)) return CellFormat::DateTime;
    return id == "46" ? CellFormat::TimeDelta : CellFormat::Other;
}

// ---------------------------------------------------------------------------
// XML helpers.

// Calls `f` on the elements below `n` in document order, descending where it returns true.
template <typename F>
void each(const pugi::xml_node& n, F&& f) {
    for (const auto& c : n.children())
        if (c.type() == pugi::node_element && f(c)) each(c, f);
}

std::string_view lname(const pugi::xml_node& n) { return ooxml::local_name(n); }

// All text below `node`, as quick-xml's text events up to its end tag.
std::string text_of(const pugi::xml_node& node) {
    std::string out;
    for (const auto& c : node.children()) {
        if (c.type() == pugi::node_pcdata || c.type() == pugi::node_cdata) out += c.value();
        else out += text_of(c);
    }
    return out;
}

// An attribute by its exact (prefixed) name.
std::optional<std::string_view> raw_attr(const pugi::xml_node& n, const char* name) {
    const auto a = n.attribute(name);
    return a ? std::optional<std::string_view>(a.value()) : std::nullopt;
}

// `atoi_simd::parse::<usize>`: ASCII digits only.
std::optional<std::size_t> parse_usize(std::string_view s) {
    std::size_t v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc() || p != s.data() + s.size()) return std::nullopt;
    return v;
}

// One `_xHHHH_` UTF-16 escape at `i`.
std::optional<std::uint16_t> parse_xml_escape(std::string_view s, std::size_t i) {
    std::uint16_t v = 0;
    if (i + 7 > s.size() || s[i] != '_' || s[i + 1] != 'x' || s[i + 6] != '_') return std::nullopt;
    const auto [p, ec] = std::from_chars(s.data() + i + 2, s.data() + i + 6, v, 16);
    if (ec != std::errc() || p != s.data() + i + 6) return std::nullopt;
    return v;
}

void push_utf8(std::string& out, char32_t c) {
    if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) c = 0xFFFD;
    const int n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    static constexpr unsigned char LEAD[] = {0, 0, 0xC0, 0xE0, 0xF0};
    out += static_cast<char>(LEAD[n] | (c >> (6 * (n - 1))));
    for (int k = n - 2; k >= 0; --k) out += static_cast<char>(0x80 | ((c >> (6 * k)) & 0x3F));
}

// calamine `unescape_xml`: Excel's `_xHHHH_` UTF-16 escapes.
std::string unescape_xml(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        const auto unit = parse_xml_escape(s, i);
        if (!unit) {
            out += s[i++];
            continue;
        }
        i += 7;
        if (*unit < 0xD800 || *unit > 0xDBFF) {
            push_utf8(out, *unit);
        } else if (const auto low = parse_xml_escape(s, i); low && *low >= 0xDC00 && *low <= 0xDFFF) {
            push_utf8(out, 0x10000 + ((char32_t{*unit} - 0xD800) << 10) + (char32_t{*low} - 0xDC00));
            i += 7;
        } else {
            push_utf8(out, 0xFFFD);
        }
    }
    return out;
}

// calamine `read_string_with_bufs`: plain or rich text, phonetic runs skipped.
void read_string(const pugi::xml_node& node, std::optional<std::string>& rich, bool phonetic) {
    each(node, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (name == "rPh" && !phonetic) {
            read_string(e, rich, true);
            return false;
        }
        if (name == "r" && !rich) rich = std::string();
        if (name != "t" || phonetic) return true;
        const std::string value = text_of(e);
        std::string_view v = value;
        if (raw_attr(e, "xml:space") != "preserve") {
            constexpr std::string_view ws = " \t\r\n";
            v.remove_prefix(std::min(v.find_first_not_of(ws), v.size()));
            v = v.substr(0, v.find_last_not_of(ws) + 1);
        }
        rich = rich.value_or(std::string()) + unescape_xml(v);
        return false;
    });
}

std::string read_string(const pugi::xml_node& node) {
    std::optional<std::string> rich;
    read_string(node, rich, false);
    return rich.value_or(std::string());
}

// ---------------------------------------------------------------------------
// Cell references, as calamine's `get_row_and_optional_column` and `Reference`.

std::pair<std::uint32_t, std::optional<std::uint32_t>> row_and_optional_column(std::string_view range) {
    std::size_t i = 0;
    std::uint32_t col = 0, row = 0;
    const auto alnum = [](unsigned char c) { fail(std::format("Expecting alphanumeric character, got {:X}", c)); };
    for (; i < range.size(); ++i) {
        const auto c = static_cast<unsigned char>(range[i]);
        if (c >= 'A' && c <= 'Z') col = col * 26 + (c - 'A') + 1;
        else if (c >= 'a' && c <= 'z') col = col * 26 + (c - 'a') + 1;
        else if (c >= '0' && c <= '9') break;
        else alnum(c);
    }
    for (; i < range.size(); ++i) {
        const auto c = static_cast<unsigned char>(range[i]);
        if (c < '0' || c > '9') alnum(c);
        row = row * 10 + (c - '0');
    }
    if (row == 0) fail("Range is missing the expected row component.");
    return {row - 1, col == 0 ? std::nullopt : std::optional<std::uint32_t>(col - 1)};
}

Pos get_row_column(std::string_view range) {
    const auto [row, col] = row_and_optional_column(range);
    if (!col) fail("Range is missing the expected column component.");
    return {row, *col};
}

Area get_dimension(std::string_view dimension) {
    std::vector<Pos> parts;
    for (std::size_t from = 0;;) {
        const auto colon = dimension.find(':', from);
        parts.push_back(get_row_column(dimension.substr(from, colon == std::string_view::npos ? colon : colon - from)));
        if (colon == std::string_view::npos) break;
        from = colon + 1;
    }
    if (parts.size() > 2) fail(std::format("Range dimension must be lower than 2. Got {}", parts.size()));
    return {parts.front(), parts.back()};
}

struct Reference {
    enum class Kind : std::uint8_t { Cell, Row, Column } kind;
    std::uint32_t row = 0, col = 0;
    bool absolute_row = false, absolute_col = false;

    [[nodiscard]] bool valid() const {
        return (kind == Kind::Row || col < MAX_COLUMNS) && (kind == Kind::Column || row < MAX_ROWS);
    }

    static std::optional<Reference> parse(std::string_view name) {
        std::uint32_t col = 0, row = 0;
        bool absolute_col = false, absolute_row = false;
        const auto alpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
        const auto digit = [](char c) { return c >= '0' && c <= '9'; };
        for (std::size_t i = 0; i < name.size(); ++i) {
            const char c = name[i];
            const bool has_next = i + 1 < name.size();
            if (c == '$' && has_next && alpha(name[i + 1])) {
                if (row > 0 || col > 0) return std::nullopt;
                absolute_col = true;
            } else if (c == '$' && has_next && digit(name[i + 1])) {
                if (row > 0) return std::nullopt;
                absolute_row = true;
            } else if (alpha(c) && row == 0) {
                col = col * 26 + static_cast<std::uint32_t>((c >= 'a' ? c - 32 : c) - 'A') + 1;
            } else if (digit(c)) {
                row = row * 10 + static_cast<std::uint32_t>(c - '0');
            } else {
                return std::nullopt;
            }
        }
        if (col == 0 && row == 0) return std::nullopt;
        const Kind kind = col > 0 && row > 0 ? Kind::Cell : col > 0 ? Kind::Column : Kind::Row;
        Reference r{kind, row == 0 ? 0 : row - 1, col == 0 ? 0 : col - 1, absolute_row, absolute_col};
        return r.valid() ? std::optional(r) : std::nullopt;
    }

    [[nodiscard]] std::optional<Reference> offset(std::int64_t rows, std::int64_t cols) const {
        Reference r = *this;
        if (kind != Kind::Row && !absolute_col) r.col = static_cast<std::uint32_t>(static_cast<std::int64_t>(col) + cols);
        if (kind != Kind::Column && !absolute_row) r.row = static_cast<std::uint32_t>(static_cast<std::int64_t>(row) + rows);
        return r.valid() ? std::optional(r) : std::nullopt;
    }

    void format(std::string& out) const {
        if (kind != Kind::Row) out += (absolute_col ? "$" : "") + xlsx::column_name(col);
        if (kind != Kind::Column) out += (absolute_row ? "$" : "") + std::to_string(std::uint64_t{row} + 1);
    }
};

// Shifts a cell or range reference token, none when it is not one or leaves the sheet.
std::optional<std::string> offset_range(std::string_view range, std::int64_t rows, std::int64_t cols) {
    const auto colon = range.find(':');
    const auto a = Reference::parse(range.substr(0, colon));
    const auto b = colon == std::string_view::npos ? a : Reference::parse(range.substr(colon + 1));
    if (!a || !b || a->kind != b->kind || (colon == std::string_view::npos && a->kind != Reference::Kind::Cell)) return std::nullopt;
    const auto oa = a->offset(rows, cols), ob = b->offset(rows, cols);
    if (!oa || !ob) return std::nullopt;
    std::string out;
    oa->format(out);
    if (colon == std::string_view::npos) return out;
    out += ':';
    ob->format(out);
    return out;
}

// calamine `expand_shared_formula`.
std::string expand_shared_formula(std::string_view formula, Pos start, Pos end) {
    const std::int64_t rows = static_cast<std::int64_t>(end.first) - start.first;
    const std::int64_t cols = static_cast<std::int64_t>(end.second) - start.second;
    std::string res;
    bool in_quote = false;
    std::size_t token_start = 0, token_end = 0;
    const auto token = [&](bool next_is_paren) {
        const auto t = formula.substr(token_start, token_end - token_start);
        const auto shifted = next_is_paren ? std::nullopt : offset_range(t, rows, cols);
        res += shifted ? std::string_view(*shifted) : t;
    };
    for (std::size_t i = 0; i < formula.size(); ++i) {
        const auto c = static_cast<unsigned char>(formula[i]);
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (!in_quote && (alnum || c == '\\' || c == '.' || c == '_' || c == '$' || c == ':')) {
            token_end = i + 1;
            continue;
        }
        if (token_start < token_end) token(c == '(');
        res += static_cast<char>(c);
        token_start = token_end = i + 1;
        if (c == '"') in_quote = !in_quote;
    }
    if (token_start < token_end) token(false);
    return res;
}

// ---------------------------------------------------------------------------
// The workbook reader. Errors are thrown as `DocsError`.

struct Sheet {
    std::string name;
    std::unordered_map<std::uint64_t, Cell> values;
    // Formula text without the leading `=`, only where a cell has one.
    std::unordered_map<std::uint64_t, std::string> formulas;
    // Bounding box of the non-empty values and formulas.
    std::optional<Area> used;

    [[nodiscard]] const Cell& value(std::uint32_t row, std::uint32_t col) const {
        static const Cell empty;
        const auto it = values.find(key({row, col}));
        return it == values.end() ? empty : it->second;
    }

    [[nodiscard]] std::optional<std::string> formula(std::uint32_t row, std::uint32_t col) const {
        const auto it = formulas.find(key({row, col}));
        return it == formulas.end() ? std::nullopt : std::optional(it->second);
    }

    // Rows and columns drawn, from A1 to the end of the used range, capped.
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> render_extent() const {
        if (!used) return {1, 1};
        return {std::min(used->end.first + 1, xlsx::RENDER_ROWS), std::min(used->end.second + 1, xlsx::RENDER_COLUMNS)};
    }
};

using Doc = std::unique_ptr<pugi::xml_document>;

struct SharedFormula {
    std::string formula;
    Area range;
};

class Reader {
  public:
    explicit Reader(ooxml::Package package) : package_(std::move(package)) {}

    std::vector<Sheet> read() {
        read_package_relationships();
        read_shared_strings();
        read_styles();
        read_workbook(read_relationships());
        std::vector<Sheet> sheets;
        for (const auto& [name, path] : worksheets_) sheets.push_back(read_sheet(name, path));
        return sheets;
    }

  private:
    using Rels = std::unordered_map<std::string, std::pair<std::string, std::string>>;

    // The part as XML, none when the zip lacks it.
    Doc load(const std::string& path) {
        auto bytes = package_.read(path);
        if (!bytes) throw std::move(bytes.error());
        if (!*bytes) return nullptr;
        auto doc = ooxml::xml_reader(std::string_view(reinterpret_cast<const char*>((*bytes)->data()), (*bytes)->size()));
        if (!doc) fail("Xml error: " + doc.error());
        return std::move(*doc);
    }

    // Each `Relationship` element of a rels part.
    template <typename F>
    void each_relationship(const std::string& path, F&& f) {
        const Doc xml = load(path);
        if (!xml) fail(std::format("File not found '{}'", path));
        each(*xml, [&](const pugi::xml_node& e) {
            if (lname(e) == "Relationship") f(e);
            return true;
        });
    }

    void read_package_relationships() {
        std::optional<std::string> target;
        each_relationship("_rels/.rels", [&](const pugi::xml_node& e) {
            const auto t = raw_attr(e, "Target");
            if (raw_attr(e, "Type").value_or("").ends_with("/relationships/officeDocument") && t) target = std::string(*t);
        });
        if (!target) fail("Relationship not found");
        const auto slash = target->rfind('/');
        std::string_view dir = slash == std::string::npos ? std::string_view() : std::string_view(*target).substr(0, slash + 1);
        const std::string_view name = std::string_view(*target).substr(slash == std::string::npos ? 0 : slash + 1);
        if (dir.starts_with('/')) dir.remove_prefix(1);
        xl_path_ = std::string(dir);
        if (!name.empty()) workbook_name_ = std::string(name);
    }

    void read_shared_strings() {
        const Doc xml = load(xl_path_ + "sharedStrings.xml");
        if (!xml) return;
        each(*xml, [&](const pugi::xml_node& e) {
            if (lname(e) != "si") return true;
            strings_.push_back(read_string(e));
            return false;
        });
    }

    void read_styles() {
        const Doc xml = load(xl_path_ + "styles.xml");
        if (!xml) return;
        std::unordered_map<std::string, std::string> number_formats;
        each(*xml, [&](const pugi::xml_node& e) {
            if (lname(e) == "numFmts") {
                each(e, [&](const pugi::xml_node& f) {
                    const auto id = raw_attr(f, "numFmtId");
                    const auto code = raw_attr(f, "formatCode");
                    if (lname(f) == "numFmt" && id && code) number_formats.insert_or_assign(std::string(*id), std::string(*code));
                    return true;
                });
                return false;
            }
            if (lname(e) != "cellXfs") return true;
            each(e, [&](const pugi::xml_node& x) {
                if (lname(x) != "xf") return true;
                const auto id = raw_attr(x, "numFmtId");
                const auto it = id ? number_formats.find(std::string(*id)) : number_formats.end();
                formats_.push_back(!id                         ? CellFormat::Other
                                   : it != number_formats.end() ? detect_custom_number_format(it->second)
                                                                : builtin_format_by_id(*id));
                return false;
            });
            return false;
        });
    }

    Rels read_relationships() {
        Rels rels;
        each_relationship(xl_path_ + "_rels/" + workbook_name_ + ".rels", [&](const pugi::xml_node& e) {
            if (const auto id = raw_attr(e, "Id"))
                rels.insert_or_assign(std::string(*id), std::pair{std::string(raw_attr(e, "Target").value_or("")),
                                                                  std::string(raw_attr(e, "Type").value_or(""))});
        });
        return rels;
    }

    void read_workbook(const Rels& rels) {
        const Doc xml = load(xl_path_ + workbook_name_);
        if (!xml) return;
        each(*xml, [&](const pugi::xml_node& e) {
            const auto local = lname(e);
            if (local == "workbookPr") {
                if (const auto v = raw_attr(e, "date1904")) is_1904_ = *v == "1" || *v == "true";
            }
            if (local != "sheet") return true;
            std::string name;
            std::string_view rel_id;
            for (const auto& a : e.attributes()) {
                const std::string_view k = a.name(), v = a.value();
                if (k == "name") name = v;
                else if (k == "state" && v != "visible" && v != "hidden" && v != "veryHidden") fail(std::format("Unrecognized sheet:state: {}", v));
                else if (k == "id" || k.ends_with(":id")) rel_id = v;
            }
            const auto it = rels.find(std::string(rel_id));
            if (it == rels.end()) fail("Relationship not found");
            const auto& [target, rel_type] = it->second;
            std::string path = target.starts_with('/') ? target.substr(1) : xl_path_ + target;
            const std::string_view typ = std::string_view(rel_type).substr(rel_type.rfind('/') == std::string::npos ? 0 : rel_type.rfind('/') + 1);
            if (typ != "worksheet" && typ != "chartsheet" && typ != "dialogsheet") fail(std::format("Unrecognized sheet:type: {}", path));
            if (typ == "worksheet") worksheets_.emplace_back(std::move(name), std::move(path));
            return true;
        });
    }

    // Calls `on_cell(c, pos)` on the cells below `n` with calamine's row and column tracking.
    template <typename OnCell>
    static void each_cell(const pugi::xml_node& n, Pos& at, OnCell& on_cell) {
        for (const auto& e : n.children()) {
            if (e.type() != pugi::node_element) continue;
            if (lname(e) == "c") {
                Pos pos = at;
                if (const auto r = raw_attr(e, "r")) at.second = (pos = get_row_column(*r)).second;
                on_cell(e, pos);
                at.second += 1;
                continue;
            }
            const bool row = lname(e) == "row";
            if (row && raw_attr(e, "r")) at.first = row_and_optional_column(*raw_attr(e, "r")).first;
            each_cell(e, at, on_cell);
            if (row) at = {at.first + 1, 0};
        }
    }

    [[nodiscard]] Cell read_v(std::string_view v, std::optional<std::string_view> style, std::optional<std::string_view> type) const {
        if (type == "s") {
            if (v.empty()) return {};
            const std::size_t idx = parse_usize(v).value_or(0);
            if (idx >= strings_.size()) fail("Cell string index not found in shared strings table");
            return {Cell::String{strings_[idx]}};
        }
        if (type == "b") {
            constexpr std::string_view ws = " \t\r\n\f\v";
            std::string t(v.substr(std::min(v.find_first_not_of(ws), v.size())));
            t.erase(t.find_last_not_of(ws) + 1);
            for (char& c : t) c = static_cast<char>(ascii_lower(static_cast<unsigned char>(c)));
            if (t.empty()) return {};
            if (t == "0" || t == "false") return {Cell::Bool{false}};
            if (t == "1" || t == "true") return {Cell::Bool{true}};
            fail(std::format("Unrecognized boolean cell value: {}", v));
        }
        if (type == "d") return {Cell::DateTime{std::nullopt, std::string(v)}};
        if (type == "e") {
            static constexpr std::string_view errors[] = {"#DIV/0!", "#N/A", "#NAME?", "#NULL!", "#NUM!", "#REF!", "#VALUE!"};
            if (std::ranges::find(errors, v) == std::end(errors)) fail(std::format("Unsupported cell error value '{}'", v));
            return {Cell::Error{std::string(v)}};
        }
        if (type == "str") return {Cell::String{unescape_xml(v)}};
        if (type && type != "n") fail(std::format("Unknown cell 't' attribute: \"{}\"", *type));
        if (v.empty()) return {};
        std::string_view digits = v;
        if (digits.starts_with('+') && digits.size() > 1 && digits[1] != '-' && digits[1] != '+') digits.remove_prefix(1);
        double n = 0;
        const auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n);
        if (ec != std::errc() || p != digits.data() + digits.size()) {
            if (!type) return {Cell::String{std::string(v)}};
            fail("Parse float error: invalid float literal");
        }
        std::optional<CellFormat> format = CellFormat::Other;
        if (style) {
            const std::size_t id = parse_usize(*style).value_or(0);
            format = id < formats_.size() ? std::optional(formats_[id]) : std::nullopt;
        }
        if (format == CellFormat::DateTime) return {Cell::DateTime{n, iso_datetime(n, is_1904_)}};
        if (format == CellFormat::TimeDelta) return duration(n);
        return {Cell::Float{n}};
    }

    [[nodiscard]] Cell read_value(const pugi::xml_node& e, std::optional<std::string_view> style, std::optional<std::string_view> type) const {
        const auto name = lname(e);
        if (name == "is") return {Cell::String{read_string(e)}};
        if (name == "f") return {};
        if (name != "v") fail("Expecting 'v, f, or is' node");
        if (type == "inlineStr" || type == "is") return {};
        if (type && type != "n" && type != "s" && type != "b" && type != "e") return read_v(text_of(e), style, type);
        // calamine parses the first text event only.
        const auto first = e.first_child();
        if (!first || first.type() != pugi::node_pcdata) return {};
        return read_v(first.value(), style, type);
    }

    // calamine `read_formula_record` with shared formulas expanded.
    static std::optional<std::string> read_formula(const pugi::xml_node& e, Pos pos, std::unordered_map<std::size_t, SharedFormula>& shared) {
        const auto name = lname(e);
        if (name != "f" && name != "is" && name != "v") fail("Expecting 'v, f, or is' node");
        std::optional<std::string> formula = name == "f" ? std::optional(text_of(e)) : std::nullopt;
        if (raw_attr(e, "t") != "shared") return formula;
        const auto si = raw_attr(e, "si");
        if (!si) fail("si attribute is mandatory if it is shared");
        const auto index = parse_usize(*si);
        if (!index) fail("si attribute must be a number");
        if (const auto ref = raw_attr(e, "ref")) {
            std::string text = formula.value_or(std::string());
            shared.insert_or_assign(*index, SharedFormula{text, get_dimension(*ref)});
            return text;
        }
        const auto it = shared.find(*index);
        if (it == shared.end()) return std::nullopt;
        return expand_shared_formula(it->second.formula, it->second.range.start, pos);
    }

    Sheet read_sheet(const std::string& name, const std::string& path) {
        const Doc xml = load(path);
        if (!xml) fail(std::format("Worksheet '{}' not found", name));
        Sheet sheet{name, {}, {}, std::nullopt};

        // Elements before `sheetData`: the dimension and the root's kind.
        pugi::xml_node sheet_data;
        std::optional<std::string> sh_type;
        each(*xml, [&](const pugi::xml_node& e) {
            if (sheet_data) return false;
            const auto local = lname(e);
            if (local == "dimension") {
                const auto ref = raw_attr(e, "ref");
                if (!ref) fail("Expecting 'dimension' node");
                (void)get_dimension(*ref);
            } else if (local == "sheetData") {
                sheet_data = e;
            } else if (!sh_type) {
                sh_type = std::string(local);
            }
            return !sheet_data;
        });
        if (!sheet_data) {
            if (sh_type) return sheet; // not a worksheet: calamine reads it as empty
            fail("Unexpected end of xml, expecting '</worksheet>'");
        }

        Pos at{0, 0};
        auto values = [&](const pugi::xml_node& c, Pos pos) {
            const auto style = raw_attr(c, "s");
            const auto type = raw_attr(c, "t");
            Cell value;
            for (const auto& child : c.children())
                if (child.type() == pugi::node_element) value = read_value(child, style, type);
            if (!std::holds_alternative<Cell::Empty>(value.v)) sheet.values.insert_or_assign(key(pos), std::move(value));
        };
        each_cell(sheet_data, at, values);

        std::unordered_map<std::size_t, SharedFormula> shared;
        at = {0, 0};
        auto formulas = [&](const pugi::xml_node& c, Pos pos) {
            std::optional<std::string> value;
            for (const auto& child : c.children())
                if (child.type() == pugi::node_element)
                    if (auto f = read_formula(child, pos, shared)) value = std::move(*f);
            if (value && !value->empty()) sheet.formulas.insert_or_assign(key(pos), std::move(*value));
        };
        each_cell(sheet_data, at, formulas);

        const auto include = [&](std::uint64_t k) {
            const Pos p{static_cast<std::uint32_t>(k >> 32), static_cast<std::uint32_t>(k)};
            sheet.used = sheet.used ? sheet.used->include(p) : Area{p, p};
        };
        for (const auto& [k, _] : sheet.values) include(k);
        for (const auto& [k, _] : sheet.formulas) include(k);
        return sheet;
    }

    ooxml::Package package_;
    std::string xl_path_ = "xl/";
    std::string workbook_name_ = "workbook.xml";
    std::vector<std::string> strings_;
    std::vector<CellFormat> formats_;
    bool is_1904_ = false;
    std::vector<std::pair<std::string, std::string>> worksheets_;
};

// A compound file (encrypted OOXML) holding an `EncryptedPackage` stream.
bool password_protected(std::span<const std::uint8_t> bytes) {
    static constexpr std::string_view MAGIC = "\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1";
    static constexpr std::string_view NAME{"E\0n\0c\0r\0y\0p\0t\0e\0d\0P\0a\0c\0k\0a\0g\0e\0", 32};
    const std::string_view hay(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return hay.starts_with(MAGIC) && hay.find(NAME) != std::string_view::npos;
}

// ---------------------------------------------------------------------------
// Ranges in A1 notation.

// A1 notation: `B3` for one cell, `B3:D5` otherwise.
std::string area_name(Area area) {
    std::string start = xlsx::address(area.start.first, area.start.second);
    if (area.start == area.end) return start;
    return start + ":" + xlsx::address(area.end.first, area.end.second);
}

// Parses an A1 cell reference (`$` markers allowed, case insensitive).
Pos parse_cell(std::string_view text) {
    constexpr std::string_view ws = " \t\n\r\f\v";
    std::string_view s = text.substr(std::min(text.find_first_not_of(ws), text.size()));
    s = s.substr(0, s.find_last_not_of(ws) + 1);
    if (s.starts_with('$')) s.remove_prefix(1);
    const auto n = std::min(s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"), s.size());
    std::string_view digits = s.substr(n);
    if (digits.starts_with('$')) digits.remove_prefix(1);
    std::uint64_t col = 0;
    for (const char c : s.substr(0, n)) col = std::min<std::uint64_t>(col * 26 + static_cast<std::uint64_t>((c >= 'a' ? c - 32 : c) - 'A') + 1, 0xFFFF'FFFF);
    std::uint32_t row = 0;
    const auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), row);
    const bool ok = !digits.empty() && ec == std::errc() && p == digits.data() + digits.size();
    if (ok && row >= 1 && row <= MAX_ROWS && col >= 1 && col <= MAX_COLUMNS) return Pos{row - 1, static_cast<std::uint32_t>(col - 1)};
    throw DocsError::request(std::format("`{}` is not a cell in A1 notation such as B3", text));
}

// The longest prefix of `text` no wider than `max` pixels.
template <typename WidthOf>
std::string_view fit(std::string_view text, float max, const WidthOf& width_of) {
    if (width_of(text) <= max) return text;
    float width = 0;
    for (std::size_t i = 0; i < text.size();) {
        const auto b = static_cast<unsigned char>(text[i]);
        const std::size_t n = std::min<std::size_t>(b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4, text.size() - i);
        width += width_of(text.substr(i, n));
        if (width > max) return text.substr(0, i);
        i += n;
    }
    return text;
}

json::Value opt_string(const std::optional<std::string>& s) { return s ? json::Value(*s) : json::Value(nullptr); }

json::Value cell_json(const Cell& cell) {
    static constexpr std::string_view TYPES[] = {"empty", "string", "float", "int", "bool", "error", "date_time", "duration"};
    json::Object out{{"type", TYPES[cell.v.index()]}};
    std::visit(
        [&](const auto& x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Cell::DateTime> || std::is_same_v<T, Cell::Duration>)
                out.emplace_back("value", json::Object{{"serial", x.serial ? json::Value(*x.serial) : json::Value(nullptr)}, {"iso", x.iso}});
            else if constexpr (!std::is_same_v<T, Cell::Empty>)
                out.emplace_back("value", x.value);
        },
        cell.v);
    return out;
}

} // namespace

namespace xlsx {

std::string column_name(std::uint32_t col) {
    const char letter = static_cast<char>('A' + col % 26);
    return col < 26 ? std::string(1, letter) : column_name(col / 26 - 1) + letter;
}

std::string address(std::uint32_t row, std::uint32_t col) { return column_name(col) + std::to_string(std::uint64_t{row} + 1); }

std::string general(double v) {
    if (std::isfinite(v) && fract(v) == 0.0 && std::abs(v) < 1e15) return std::format("{:.0f}", v);
    if (std::isfinite(v) && v != 0.0 && (std::abs(v) >= 1e15 || std::abs(v) < 1e-4)) {
        // Rust `{:.4e}`: no `+` and no zero padding in the exponent.
        const std::string c = std::format("{:.4e}", v);
        const auto e = c.find('e');
        std::string_view exp = std::string_view(c).substr(e + 1);
        const bool negative = exp.starts_with('-');
        if (negative || exp.starts_with('+')) exp.remove_prefix(1);
        while (exp.size() > 1 && exp.front() == '0') exp.remove_prefix(1);
        return c.substr(0, e + 1) + (negative ? "-" : "") + std::string(exp);
    }
    if (std::isnan(v)) return "NaN";
    if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
    std::string text = std::format("{:.9f}", v);
    while (text.ends_with('0')) text.pop_back();
    if (text.ends_with('.')) text.pop_back();
    return text;
}

} // namespace xlsx

struct XlsxDoc::Impl {
    std::vector<Sheet> sheets;

    // The sheet called `name` (exact match first, then ignoring case), or the first sheet.
    [[nodiscard]] const Sheet& sheet(std::optional<std::string_view> name) const {
        if (!name) {
            if (sheets.empty()) throw DocsError::request("the workbook has no sheets");
            return sheets.front();
        }
        const auto lower = [](std::string_view s) {
            std::string out(s);
            for (char& c : out) c = static_cast<char>(ascii_lower(static_cast<unsigned char>(c)));
            return out;
        };
        if (const auto it = std::ranges::find(sheets, *name, &Sheet::name); it != sheets.end()) return *it;
        for (const auto& s : sheets)
            if (lower(s.name) == lower(*name)) return s;
        std::string names;
        for (const auto& s : sheets) names += (names.empty() ? "" : ", ") + s.name;
        throw DocsError::request(std::format("no sheet named `{}`, the sheets are: {}", *name, names));
    }
};

XlsxDoc::XlsxDoc(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
XlsxDoc::~XlsxDoc() = default;

Result<std::unique_ptr<XlsxDoc>> XlsxDoc::parse(std::span<const std::uint8_t> bytes) {
    try {
        if (password_protected(bytes)) fail("Workbook is password protected");
        auto package = ooxml::Package::open(bytes, Format::Xlsx);
        if (!package) {
            // calamine wraps zip failures as `Zip error: ...`.
            std::string message = package.error().message();
            const std::string prefix = std::format("invalid {} file: ", to_string(Format::Xlsx));
            if (message.starts_with(prefix)) message.erase(0, prefix.size());
            fail("Zip error: " + message);
        }
        auto impl = std::make_unique<Impl>();
        impl->sheets = Reader(std::move(*package)).read();
        return std::unique_ptr<XlsxDoc>(new XlsxDoc(std::move(impl)));
    } catch (const DocsError& e) {
        return std::unexpected(e);
    } catch (...) {
        return std::unexpected(DocsError::invalid(Format::Xlsx, "malformed document part"));
    }
}

std::vector<SheetInfo> XlsxDoc::sheets() const {
    std::vector<SheetInfo> out;
    for (const auto& s : impl_->sheets) {
        SheetInfo& info = out.emplace_back(SheetInfo{s.name, 0, 0, std::nullopt});
        if (!s.used) continue;
        info.rows = s.used->end.first - s.used->start.first + 1;
        info.columns = s.used->end.second - s.used->start.second + 1;
        info.start = xlsx::address(s.used->start.first, s.used->start.second);
    }
    return out;
}

Result<CellBlock> XlsxDoc::cells(std::optional<std::string_view> sheet_name, std::string_view range) const {
    try {
        const Sheet& s = impl_->sheet(sheet_name);
        const auto colon = range.find(':');
        const Pos a = parse_cell(range.substr(0, colon));
        Area area = Area{a, a}.include(colon == std::string_view::npos ? a : parse_cell(range.substr(colon + 1)));
        const Pos last = s.used ? s.used->end : area.start;
        area.end = {std::max(std::min(area.end.first, last.first), area.start.first),
                    std::max(std::min(area.end.second, last.second), area.start.second)};
        if (area.len() > MAX_BLOCK_CELLS)
            throw DocsError::request(std::format("range {} has {} cells, request at most {} at a time", area_name(area), area.len(), MAX_BLOCK_CELLS));
        CellBlock block{s.name, area_name(area), {}};
        for (std::uint32_t row = area.start.first; row <= area.end.first; ++row) {
            auto& cells = block.rows.emplace_back();
            for (std::uint32_t col = area.start.second; col <= area.end.second; ++col)
                cells.push_back(CellOut{xlsx::address(row, col), s.value(row, col), s.formula(row, col)});
        }
        return block;
    } catch (const DocsError& e) {
        return std::unexpected(e);
    } catch (...) {
        return std::unexpected(DocsError::invalid(Format::Xlsx, "malformed document part"));
    }
}

std::size_t XlsxDoc::page_count() const { return impl_->sheets.size(); }

Result<PageSize> XlsxDoc::page_size(std::size_t index) const {
    if (index >= impl_->sheets.size()) return std::unexpected(DocsError::page_range(index, impl_->sheets.size()));
    const auto [rows, cols] = impl_->sheets[index].render_extent();
    return PageSize{xlsx::ROW_HEADER_WIDTH + static_cast<float>(cols) * xlsx::COLUMN_WIDTH, static_cast<float>(rows + 1) * xlsx::ROW_HEIGHT};
}

std::optional<Result<json::Value>> XlsxDoc::query(const DataQuery& query) const {
    if (std::holds_alternative<query::Sheets>(query.v)) {
        json::Array out;
        for (const auto& s : sheets())
            out.emplace_back(json::Object{
                {"name", s.name}, {"rows", std::uint64_t{s.rows}}, {"columns", std::uint64_t{s.columns}}, {"start", opt_string(s.start)}});
        return Result<json::Value>(json::Value(std::move(out)));
    }
    const auto* c = std::get_if<query::Cells>(&query.v);
    if (c == nullptr) return std::nullopt;
    auto block = cells(c->sheet ? std::optional<std::string_view>(*c->sheet) : std::nullopt, c->range);
    if (!block) return Result<json::Value>(std::unexpected(std::move(block.error())));
    json::Array rows;
    for (const auto& row : block->rows) {
        json::Array cells;
        for (const auto& cell : row)
            cells.emplace_back(json::Object{{"address", cell.address}, {"value", cell_json(cell.value)}, {"formula", opt_string(cell.formula)}});
        rows.emplace_back(std::move(cells));
    }
    return Result<json::Value>(json::Object{{"sheet", block->sheet}, {"range", block->range}, {"rows", std::move(rows)}});
}

Result<Rgba> XlsxDoc::render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const {
    auto size = page_size(index);
    if (!size) return std::unexpected(std::move(size.error()));
    const Sheet& sheet = impl_->sheets[index];
    const auto [rows, cols] = sheet.render_extent();
    const auto [width, height] = size->pixels(scale);
    const float w = static_cast<float>(width), h = static_cast<float>(height);
    const float col_w = xlsx::COLUMN_WIDTH * scale, row_h = xlsx::ROW_HEIGHT * scale, head_w = xlsx::ROW_HEADER_WIDTH * scale,
                pad = xlsx::CELL_PADDING * scale;
    const auto& palette = opts.palette;
    const TextStyle style = opts.text(opts.typography.cell * scale);
    TextStyle header_style = style;
    header_style.color = palette.header_text;
    const float text_top = (row_h - fonts.line_height(style.size)) / 2.0F;
    const auto width_of = [&](std::string_view text) { return fonts.text_width(text, style.size, false); };
    Canvas canvas(width, height, palette.page);

    canvas.fill_rect(0.0F, 0.0F, w, row_h, palette.header);
    canvas.fill_rect(0.0F, 0.0F, head_w, h, palette.header);
    for (std::uint32_t c = 1; c <= cols; ++c)
        canvas.fill_rect(std::min(head_w + static_cast<float>(c) * col_w, w - 1.0F), 0.0F, 1.0F, h, palette.grid);
    for (std::uint32_t r = 1; r <= rows; ++r)
        canvas.fill_rect(0.0F, std::min(static_cast<float>(r + 1) * row_h, h - 1.0F), w, 1.0F, palette.grid);
    canvas.fill_rect(head_w, 0.0F, 1.0F, h, palette.rule);
    canvas.fill_rect(0.0F, row_h, w, 1.0F, palette.rule);

    for (std::uint32_t c = 0; c < cols; ++c) {
        const std::string name = xlsx::column_name(c);
        canvas.draw_text(fonts, header_style, head_w + static_cast<float>(c) * col_w + (col_w - width_of(name)) / 2.0F, text_top, name);
    }
    const float avail = col_w - 2.0F * pad;
    for (std::uint32_t r = 0; r < rows; ++r) {
        const float y = static_cast<float>(r + 1) * row_h + text_top;
        const std::string number = std::to_string(std::uint64_t{r} + 1);
        canvas.draw_text(fonts, header_style, (head_w - width_of(number)) / 2.0F, y, number);
        for (std::uint32_t c = 0; c < cols; ++c) {
            const auto [full, align] = display(sheet.value(r, c));
            std::string text;
            if (align == RIGHT && width_of(full) > avail) {
                const float hashes = avail / std::max(width_of("#"), 1.0F);
                text.assign(std::min(hashes > 0 ? static_cast<std::size_t>(std::min(hashes, 1.8e19F)) : 0, MAX_HASHES), '#');
            } else {
                text = std::string(fit(std::string_view(full).substr(0, full.find('\n')), avail, width_of));
            }
            canvas.draw_text(fonts, style, head_w + static_cast<float>(c) * col_w + pad + (avail - width_of(text)) * align, y, text);
        }
    }
    return std::move(canvas).into_rgba();
}

} // namespace loa::surfaces::docs
