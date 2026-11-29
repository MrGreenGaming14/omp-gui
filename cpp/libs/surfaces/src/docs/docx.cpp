#include "loa/surfaces/docs/docx.hpp"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>

#include <pugixml.hpp>

#include "loa/surfaces/docs/ooxml.hpp"

// The reader follows docx-rs 0.4.22 `read_docx`: the parts it loads, the
// elements it reads (anything else is scanned through, so content nested in
// unknown elements still surfaces) and its value semantics. Its reader errors
// keep their texts; an element it would index without attributes is a
// "malformed document part".

namespace loa::surfaces::docs {

namespace docx {

namespace {

constexpr PageSize LETTER{612.0F, 792.0F};
constexpr float DEFAULT_MARGIN = 72.0F;
constexpr float TWIPS_PER_POINT = 20.0F;
constexpr float LIST_INDENT = 18.0F;
constexpr float CELL_PADDING = 4.0F;
// Advance of a tab, in ems, the box metric the layout is made with.
constexpr float TAB_EM = 0.6F;
constexpr std::size_t LIST_LEVELS = 9;
// Bound on `basedOn` chains, which a malformed file can make cyclic.
constexpr std::size_t MAX_STYLE_DEPTH = 16;

// A docx-rs `ReaderError`, by its text.
struct Fatal {
    std::string message;
};
// A docx-rs panic.
struct Panic {};

[[noreturn]] void fail(std::string_view message) { throw Fatal{std::string(message)}; }

constexpr std::string_view REL_PREFIX = "http://schemas.openxmlformats.org/officeDocument/2006/relationships/";

std::string_view lname(const pugi::xml_node& n) { return ooxml::local_name(n); }

std::optional<std::string_view> first_attr_opt(const pugi::xml_node& n) {
    for (const auto& a : n.attributes()) {
        const std::string_view name = a.name();
        if (name != "xmlns" && !name.starts_with("xmlns:")) return a.value();
    }
    return std::nullopt;
}

// `attributes[0].value`, which panics in docx-rs when the element has none.
std::string_view first_attr(const pugi::xml_node& n) {
    if (auto v = first_attr_opt(n)) return *v;
    throw Panic{};
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// `w:val`, else the first attribute; true without attributes.
bool read_bool(const pugi::xml_node& n) {
    auto v = ooxml::attr(n, "val");
    if (!v) v = first_attr_opt(n);
    if (!v) return true;
    const auto lower = ascii_lower(*v);
    return lower != "0" && lower != "false" && lower != "off";
}

// Rust's `usize::from_str`.
std::optional<std::size_t> parse_usize(std::string_view s) {
    if (s.starts_with('+')) s.remove_prefix(1);
    std::size_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

std::size_t usize_or_fail(std::string_view s) {
    auto v = parse_usize(s);
    if (!v) fail("Failed to parse int.");
    return *v;
}

// Rust's `f64::from_str`, which rounds out of range values to infinity or zero.
std::optional<double> parse_f64(std::string_view s) {
    if (s.starts_with('+') && !s.substr(1).starts_with('-') && !s.substr(1).starts_with('+')) s.remove_prefix(1);
    double v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || end != s.data() + s.size()) return std::nullopt;
    if (ec == std::errc::result_out_of_range) return std::strtod(std::string(s).c_str(), nullptr);
    if (ec != std::errc{}) return std::nullopt;
    return v;
}

// docx-rs `value_to_dax`: twips, or points with a `pt` suffix; Rust's saturating `as i32`.
std::int32_t value_to_dax(std::string_view v) {
    const auto number = [](std::string_view s) {
        const auto f = parse_f64(s);
        if (!f) fail("Failed to parse float.");
        return std::isnan(*f) ? 0 : static_cast<std::int32_t>(std::clamp(*f, -2147483648.0, 2147483647.0));
    };
    if (!v.ends_with("pt")) return number(v);
    std::string s(v);
    for (auto at = s.find("pt"); at != std::string::npos; at = s.find("pt", at)) s.erase(at, 2);
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(number(s)) * 20U);
}

// docx-rs `escape_owned`, applied to style ids, names and references.
std::string escape_owned(std::string_view text) {
    std::string out;
    for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        case '\n': out += "&#xA;"; break;
        case '\r': break;
        default: out.push_back(c);
        }
    }
    return out;
}

// docx-rs `replace_escaped`, which run text goes through after XML decoding.
void append_unescaped(std::string& out, std::string_view rest) {
    static constexpr std::pair<std::string_view, std::string_view> ENTITIES[] = {
        {"&lt;", "<"}, {"&gt;", ">"}, {"&amp;", "&"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&apos;", "'"}, {"&nbsp;", " "},
    };
    for (auto amp = rest.find('&'); amp != std::string_view::npos; amp = rest.find('&')) {
        out.append(rest.substr(0, amp));
        rest.remove_prefix(amp);
        const auto* hit = std::ranges::find_if(ENTITIES, [&](const auto& e) { return rest.starts_with(e.first); });
        out.append(hit == std::end(ENTITIES) ? "&" : hit->second);
        rest.remove_prefix(hit == std::end(ENTITIES) ? 1 : hit->first.size());
    }
    out.append(rest);
}

// Calls `f` on the element children of `n`; `f` returns whether it consumed
// the child, else the scan goes through it as docx-rs's flat event loops do.
template <typename F>
void scan(const pugi::xml_node& n, F&& f) {
    for (const auto& child : n.children())
        if (child.type() == pugi::node_element && !f(child)) scan(child, f);
}

bool is_marker(std::string_view name) {
    return name == "bookmarkStart" || name == "bookmarkEnd" || name == "commentRangeStart" || name == "commentRangeEnd";
}

// --- What docx-rs reads ------------------------------------------------------

struct RunProps {
    std::optional<std::string> style;
    std::optional<bool> bold, italic, underline;
};

struct NumPr {
    std::optional<std::size_t> id, level;
};

struct ParaProps {
    std::optional<std::string> style;
    std::optional<NumPr> numbering;
    bool page_break_before = false;
};

struct RawRun {
    std::string text;
    bool page_break = false;
    RunProps props;
};

// A paragraph's props and the runs docx-rs's `each_run` visits.
struct RawPara {
    ParaProps props;
    std::vector<RawRun> runs;
};

struct Section {
    std::uint32_t w = 11906, h = 16838;
    std::int32_t top = 1985, left = 1701, bottom = 1701, right = 1701, header = 851, footer = 992, gutter = 0;
    // Anything else docx-rs records (grid, references, type, title page, numbering).
    bool extra = false;
    friend bool operator==(const Section&, const Section&) = default;
};

struct Style {
    std::string id, name;
    std::optional<std::string> based_on;
    ParaProps paragraph;
    RunProps run;
};

struct Level {
    std::size_t level = 0;
    std::uint32_t start = 0;
    std::string format = "decimal";
    std::string text;
};

struct LevelOverride {
    std::size_t level = 0;
    std::optional<std::size_t> start;
    std::optional<Level> definition;
};

struct Num {
    std::size_t id = 0, abstract_id = 0;
    std::vector<LevelOverride> overrides;
};

struct AbstractNum {
    std::size_t id = 0;
    std::vector<Level> levels;
};

RunProps read_run_props(const pugi::xml_node& node) {
    RunProps rp;
    scan(node, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (name == "rStyle") {
            if (auto v = ooxml::attr(e, "val")) rp.style = escape_owned(*v);
        } else if (name == "b") {
            rp.bold = read_bool(e);
        } else if (name == "i" || name == "italic") {
            rp.italic = read_bool(e);
        } else if (name == "u") {
            rp.underline = first_attr(e) != "none";
        } else if (name == "highlight" || name == "vertAlign" || name == "sz") {
            (void)first_attr(e);
        } else {
            return name == "rPrChange" || name == "ptab" || name == "shd" || name == "ins" || name == "del";
        }
        return false;
    });
    return rp;
}

// None when an id doesn't parse.
std::optional<NumPr> read_num_pr(const pugi::xml_node& node) {
    NumPr np;
    bool ok = true;
    scan(node, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (!ok) return true;
        if (name != "ilvl" && name != "numId") return false;
        const auto v = parse_usize(first_attr(e));
        ok = v.has_value();
        if (ok) (name == "ilvl" ? np.level : np.id) = *v;
        return true;
    });
    return ok ? std::optional(np) : std::nullopt;
}

ParaProps read_para_props(const pugi::xml_node& node) {
    ParaProps pp;
    scan(node, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (name == "jc" || name == "textAlignment") {
            (void)first_attr(e);
        } else if (name == "pStyle") {
            pp.style = escape_owned(first_attr(e));
        } else if (name == "rPr") {
            (void)read_run_props(e);
        } else if (name == "numPr") {
            if (auto np = read_num_pr(e)) pp.numbering = *np;
        } else if (name == "pageBreakBefore") {
            pp.page_break_before |= read_bool(e);
            return false;
        } else {
            return name == "ind" || name == "spacing" || name == "pPrChange" || name == "sectPr" || name == "framePr" ||
                   name == "shd" || name == "pBdr" || name == "tabs";
        }
        return true;
    });
    return pp;
}

void scan_run(const pugi::xml_node& node, RawRun& run, bool in_text) {
    for (const auto& child : node.children()) {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
            if (in_text) append_unescaped(run.text, child.value());
            continue;
        }
        if (child.type() != pugi::node_element) continue;
        const std::string_view qname = child.name();
        const auto name = lname(child);
        const std::string_view prefix = qname.substr(0, qname.size() - name.size());
        bool text = in_text;
        if (prefix == "w:") {
            if (name == "rPrChange" || name == "drawing" || name == "instrText") continue;
            if (name == "ptab") {
                run.text.push_back('\t');
                continue;
            }
            if (name == "rPr") {
                run.props = read_run_props(child);
                continue;
            }
            if (name == "tab") {
                run.text.push_back('\t');
            } else if (name == "t" || name == "delText") {
                text = name == "t";
            } else if (name == "br" || name == "cr") {
                run.page_break |= name == "br" && first_attr_opt(child) == "page";
                run.text.push_back('\n');
            }
        } else if (qname == "mc:Fallback" || qname == "v:shape") {
            continue;
        }
        scan_run(child, run, text);
    }
}

RawRun read_run(const pugi::xml_node& node) {
    RawRun run;
    scan_run(node, run, false);
    return run;
}

// Direct, inserted, moved to and hyperlinked runs; deletions and moves away are skipped.
RawPara read_paragraph(const pugi::xml_node& node) {
    RawPara p;
    scan(node, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (name == "r") {
            p.runs.push_back(read_run(e));
        } else if (name == "pPr") {
            p.props = read_para_props(e);
        } else {
            return name == "del" || name == "moveFrom" || is_marker(name);
        }
        return true;
    });
    return p;
}

std::string plain(const RawPara& p) {
    std::string s;
    for (const auto& r : p.runs) s += r.text;
    return s;
}

std::string table_text(const Table& table) {
    std::string out;
    for (std::size_t r = 0; r < table.rows.size(); ++r) {
        if (r > 0) out.push_back('\n');
        for (std::size_t c = 0; c < table.rows[r].size(); ++c) out += (c > 0 ? "\t" : "") + table.rows[r][c];
    }
    return out;
}

Table read_table(const pugi::xml_node& node);

// A cell's paragraphs, tables and content controls (their leaves run together), joined by `\n`.
std::string read_cell(const pugi::xml_node& node) {
    std::string out;
    bool first = true;
    const auto leaf = [](const pugi::xml_node& e, std::string& s) {
        if (lname(e) == "p") s += plain(read_paragraph(e));
        else if (lname(e) == "tbl") s += table_text(read_table(e));
        else return false;
        return true;
    };
    scan(node, [&](const pugi::xml_node& e) {
        std::string piece;
        if (lname(e) == "sdt") {
            scan(e, [&](const pugi::xml_node& l) { return leaf(l, piece) || lname(l) == "r" || is_marker(lname(l)); });
        } else if (!leaf(e, piece)) {
            return lname(e) == "tcPr";
        }
        out += (first ? "" : "\n") + piece;
        first = false;
        return true;
    });
    return out;
}

Table read_table(const pugi::xml_node& node) {
    Table t;
    scan(node, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (name == "tr") {
            auto& row = t.rows.emplace_back();
            scan(e, [&](const pugi::xml_node& c) {
                const auto n = lname(c);
                if (n == "tc") row.push_back(read_cell(c));
                return n == "tc" || n == "trPrChange" || n == "del" || n == "ins";
            });
            return true;
        }
        return name == "tblPrChange" || name == "tblGridChange" || name == "tblPr" || name == "tblBorders" ||
               name == "tblCellMar" || name == "tblW" || name == "tblInd";
    });
    return t;
}

Section read_section(const pugi::xml_node& node) {
    static constexpr std::pair<std::string_view, std::int32_t Section::*> MARGINS[] = {
        {"top", &Section::top},       {"right", &Section::right},   {"bottom", &Section::bottom}, {"left", &Section::left},
        {"header", &Section::header}, {"footer", &Section::footer}, {"gutter", &Section::gutter},
    };
    const Section defaults;
    Section s;
    scan(node, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (name == "pgMar") {
            for (const auto& entry : MARGINS) s.*entry.second = defaults.*entry.second;
            for (const auto& a : e.attributes())
                for (const auto& [key, field] : MARGINS)
                    if (ooxml::local_name(a) == key) s.*field = value_to_dax(a.value());
        } else if (name == "pgSz") {
            s.w = defaults.w;
            s.h = defaults.h;
            for (const auto& a : e.attributes()) {
                const auto an = ooxml::local_name(a);
                if (an == "w" || an == "h") (an == "w" ? s.w : s.h) = static_cast<std::uint32_t>(value_to_dax(a.value()));
            }
        } else if (name == "docGrid") {
            bool ok = true;
            for (const auto& a : e.attributes()) {
                const auto an = ooxml::local_name(a);
                const std::string_view v = a.value();
                if (an == "type") ok &= v == "default" || v == "lines" || v == "linesAndChars" || v == "snapToChars";
                else if (an == "linePitch" || an == "charSpace") ok &= parse_f64(v).has_value();
            }
            s.extra |= ok;
        } else if (name == "pgNumType" || name == "titlePg") {
            s.extra = true;
        } else if (name == "headerReference" || name == "footerReference") {
            const auto kind = ooxml::attr(e, "type").value_or("default");
            s.extra |= kind == "default" || kind == "first" || kind == "even";
        } else if (name == "type") {
            s.extra |= ooxml::attr(e, "val").has_value();
        }
        return false;
    });
    return s;
}

std::vector<Style> read_styles(const pugi::xml_node& root) {
    std::vector<Style> styles;
    scan(root, [&](const pugi::xml_node& node) {
        if (lname(node) != "style") return lname(node) == "docDefaults";
        Style& style = styles.emplace_back();
        for (const auto& a : node.attributes())
            if (ooxml::local_name(a) == "styleId") style.id = a.value();
        style.id = escape_owned(style.id);
        scan(node, [&](const pugi::xml_node& e) {
            const auto name = lname(e);
            if (name == "name") style.name = escape_owned(first_attr(e));
            else if (name == "basedOn") style.based_on = ooxml::attr(e, "val").transform(escape_owned);
            else if (name == "pPr") style.paragraph = read_para_props(e);
            else if (name == "rPr") style.run = read_run_props(e);
            else return name == "link" || name == "tblPr" || name == "tcPr";
            return true;
        });
        return true;
    });
    return styles;
}

Level read_level(const pugi::xml_node& node) {
    Level level;
    for (const auto& a : node.attributes())
        if (ooxml::local_name(a) == "ilvl") level.level = usize_or_fail(a.value());
    scan(node, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (name == "pPr") (void)read_para_props(e);
        else if (name == "rPr") (void)read_run_props(e);
        else if (name == "pStyle" || name == "suff" || name == "lvlRestart" || name == "lvlJc") (void)first_attr(e);
        else if (name == "start") level.start = static_cast<std::uint32_t>(usize_or_fail(first_attr(e)));
        else if (name == "numFmt") level.format = first_attr(e);
        else if (name == "lvlText") level.text = first_attr(e);
        return name == "pPr" || name == "rPr";
    });
    return level;
}

struct Numberings {
    std::vector<AbstractNum> abstract_nums;
    std::vector<Num> nums;
};

Numberings read_numberings(const pugi::xml_node& root) {
    Numberings out;
    const auto id_attr = [](const pugi::xml_node& e, std::string_view key, std::size_t& id) {
        for (const auto& a : e.attributes())
            if (ooxml::local_name(a) == key) id = usize_or_fail(a.value());
    };
    scan(root, [&](const pugi::xml_node& e) {
        const auto name = lname(e);
        if (name == "abstractNum") {
            auto& abs = out.abstract_nums.emplace_back();
            id_attr(e, "abstractNumId", abs.id);
            scan(e, [&](const pugi::xml_node& c) {
                if (lname(c) == "lvl") abs.levels.push_back(read_level(c));
                else if (lname(c) == "styleLink" || lname(c) == "numStyleLink") (void)first_attr(c);
                return lname(c) == "lvl";
            });
        } else if (name == "num") {
            auto& num = out.nums.emplace_back();
            id_attr(e, "numId", num.id);
            scan(e, [&](const pugi::xml_node& c) {
                if (lname(c) == "abstractNumId") num.abstract_id = usize_or_fail(first_attr(c));
                if (lname(c) != "lvlOverride") return false;
                const auto level = parse_usize(first_attr(c));
                if (!level) return true;
                LevelOverride& o = num.overrides.emplace_back(LevelOverride{*level, std::nullopt, std::nullopt});
                scan(c, [&](const pugi::xml_node& x) {
                    if (lname(x) == "startOverride")
                        if (auto v = parse_usize(first_attr(x))) o.start = v;
                    if (lname(x) == "lvl") {
                        try {
                            o.definition = read_level(x);
                        } catch (const Fatal&) {
                        }
                    }
                    return lname(x) == "startOverride" || lname(x) == "lvl";
                });
                return true;
            });
        }
        return name == "abstractNum" || name == "num";
    });
    return out;
}

std::optional<std::uint8_t> heading_level_of(std::string_view label) {
    const std::string lower = ascii_lower(label);
    if (lower == "title") return 0;
    if (!lower.starts_with("heading")) return std::nullopt;
    std::string_view rest = std::string_view(lower).substr(7);
    constexpr std::string_view WS = " \t\n\r\f\v";
    rest.remove_prefix(std::min(rest.find_first_not_of(WS), rest.size()));
    rest = rest.substr(0, rest.find_last_not_of(WS) + 1);
    const auto level = parse_usize(rest);
    if (!level || *level < 1 || *level > 9) return std::nullopt;
    return static_cast<std::uint8_t>(*level);
}

// A list counter in an OOXML number format (`w:numFmt`).
std::string format_number(std::uint32_t n, std::string_view format) {
    static constexpr std::pair<std::uint32_t, std::string_view> NUMERALS[] = {
        {1000, "M"}, {900, "CM"}, {500, "D"}, {400, "CD"}, {100, "C"}, {90, "XC"}, {50, "L"},
        {40, "XL"},  {10, "X"},   {9, "IX"},  {5, "V"},    {4, "IV"},  {1, "I"},
    };
    if ((format == "lowerLetter" || format == "upperLetter") && n > 0)
        return std::string((n - 1) / 26 + 1, static_cast<char>((format == "upperLetter" ? 'A' : 'a') + (n - 1) % 26));
    if ((format == "lowerRoman" || format == "upperRoman") && n > 0) {
        std::string roman;
        for (const auto& [value, numeral] : NUMERALS)
            for (; n >= value; n -= value) roman += numeral;
        return format == "lowerRoman" ? ascii_lower(roman) : roman;
    }
    if (format == "decimalZero" && n < 10) return "0" + std::to_string(n);
    return std::to_string(n);
}

// --- Package -------------------------------------------------------------------

// docx-rs `read_zip`: leading `/` dropped, `\` turned into `/`.
std::string zip_name(std::string_view name) {
    std::string out(name);
    std::ranges::replace(out, '\\', '/');
    return out.substr(std::min(out.find_first_not_of('/'), out.size()));
}

std::string read_part(ooxml::Package& pkg, std::string_view name) {
    auto bytes = pkg.read(zip_name(name));
    if (!bytes || !*bytes) fail("Failed to read from zip.");
    return {(*bytes)->begin(), (*bytes)->end()};
}

std::unique_ptr<pugi::xml_document> parse_xml(std::string_view xml) {
    auto doc = ooxml::xml_reader(xml);
    if (!doc) fail("Failed to read xml.");
    return std::move(*doc);
}

// `Path::join`: an absolute `rel` replaces `dir`.
std::string join(std::string_view dir, std::string_view rel) {
    if (rel.starts_with('/') || dir.empty()) return std::string(rel);
    return std::string(dir) + (dir.ends_with('/') ? "" : "/") + std::string(rel);
}

// Relationship targets by type, each set ordered as docx-rs's `BTreeSet`.
using DocRels = std::map<std::string, std::set<std::pair<std::string, std::string>>, std::less<>>;

// `find_rels_filename`: `<dir>/_rels/<stem>.xml.rels`, read with targets resolved against `dir`.
DocRels read_document_rels(ooxml::Package& pkg, std::string_view path) {
    constexpr std::string_view NOT_FOUND = "Failed to find document rels.";
    if (path.empty()) fail(NOT_FOUND);
    const auto slash = path.rfind('/');
    const std::string dir = slash == std::string_view::npos ? "" : slash == 0 ? "/" : std::string(path.substr(0, slash));
    const std::string_view file = path.substr(slash == std::string_view::npos ? 0 : slash + 1);
    if (file.empty()) fail(NOT_FOUND);
    const auto strip_ext = [](std::string_view f) {
        const auto dot = f.rfind('.');
        return dot == std::string_view::npos || dot == 0 ? f : f.substr(0, dot);
    };
    const auto doc = parse_xml(read_part(pkg, join(join(dir, "_rels"), std::string(strip_ext(strip_ext(file))) + ".xml.rels")));
    DocRels rels;
    scan(*doc, [&](const pugi::xml_node& e) {
        if (lname(e) != "Relationship") return false;
        std::string type, id, target;
        for (const auto& a : e.attributes()) {
            const auto an = ooxml::local_name(a);
            if (an == "Type") type = a.value();
            else if (an == "Target") target = a.value();
            else if (an == "Id") id = a.value();
        }
        if (!type.ends_with("hyperlink")) target = join(dir, target);
        rels[type].emplace(std::move(id), std::move(target));
        return true;
    });
    return rels;
}

std::optional<std::string> first_target(const DocRels& rels, std::string_view type) {
    const auto it = rels.find(type);
    if (it == rels.end() || it->second.empty()) return std::nullopt;
    return it->second.begin()->second;
}

// --- Outline -------------------------------------------------------------------

// Builds the outline, resolving styles and list numbering.
class Reader {
  public:
    std::vector<Style> styles;
    Numberings numberings;

    // The body's blocks, in order; content controls give their paragraphs and tables.
    void body(const pugi::xml_node& root, Outline& out, Section& section) {
        scan(root, [&](const pugi::xml_node& e) {
            const auto name = lname(e);
            if (name == "p") out.blocks.push_back(Block{paragraph(read_paragraph(e))});
            else if (name == "tbl") out.blocks.push_back(Block{read_table(e)});
            else if (name == "sectPr") section = read_section(e);
            else return is_marker(name);
            return true;
        });
    }

  private:
    [[nodiscard]] const Style* find_style(std::string_view id) const {
        const auto it = std::ranges::find(styles, id, &Style::id);
        return it == styles.end() ? nullptr : &*it;
    }

    // The style `id` followed by the styles it is based on.
    [[nodiscard]] std::vector<const Style*> style_chain(const std::optional<std::string>& id) const {
        std::vector<const Style*> chain;
        for (const Style* s = id ? find_style(*id) : nullptr; s != nullptr && chain.size() < MAX_STYLE_DEPTH;
             s = s->based_on ? find_style(*s->based_on) : nullptr)
            chain.push_back(s);
        return chain;
    }

    Paragraph paragraph(const RawPara& p) {
        Paragraph out{p.props.style, std::nullopt, std::nullopt, {}, {}, p.props.page_break_before, false};
        const auto paragraph_chain = style_chain(p.props.style);
        for (const auto& r : p.runs) {
            out.page_break_after |= r.page_break;
            if (r.text.empty()) continue;
            // Each flag comes from the run, else its character style, else the paragraph style, through `basedOn`.
            auto inherited = style_chain(r.props.style);
            inherited.insert(inherited.end(), paragraph_chain.begin(), paragraph_chain.end());
            const auto flag = [&](std::optional<bool> RunProps::* field) {
                if (r.props.*field) return *(r.props.*field);
                for (const Style* s : inherited)
                    if (s->run.*field) return *(s->run.*field);
                return false;
            };
            out.runs.push_back(Run{r.text, flag(&RunProps::bold), flag(&RunProps::italic), flag(&RunProps::underline)});
            out.text += r.text;
        }
        const NumPr* numbering = p.props.numbering ? &*p.props.numbering : nullptr;
        for (const Style* s : paragraph_chain)
            if (numbering == nullptr && s->paragraph.numbering) numbering = &*s->paragraph.numbering;
        if (out.style) {
            if (const Style* style = find_style(*out.style)) out.heading_level = heading_level_of(style->name);
            if (!out.heading_level) out.heading_level = heading_level_of(*out.style);
        }
        // numId 0 removes numbering inherited from the style.
        if (numbering != nullptr && numbering->id.value_or(0) != 0) out.list = list_item(*numbering->id, numbering->level.value_or(0));
        return out;
    }

    // Counts the item in its numbering instance and renders its marker.
    ListItem list_item(std::size_t num_id, std::size_t level) {
        level = std::min(level, LIST_LEVELS - 1);
        const auto num = std::ranges::find(numberings.nums, num_id, &Num::id);
        const Num* numbering = num == numberings.nums.end() ? nullptr : &*num;
        const AbstractNum* abstract_num = nullptr;
        if (numbering != nullptr) {
            const auto it = std::ranges::find(numberings.abstract_nums, numbering->abstract_id, &AbstractNum::id);
            if (it != numberings.abstract_nums.end()) abstract_num = &*it;
        }
        const auto override_of = [&](std::size_t l) -> const LevelOverride* {
            if (numbering == nullptr) return nullptr;
            const auto it = std::ranges::find(numbering->overrides, l, &LevelOverride::level);
            return it == numbering->overrides.end() ? nullptr : &*it;
        };
        const auto definition = [&](std::size_t l) -> const Level* {
            if (const auto* o = override_of(l); o != nullptr && o->definition) return &*o->definition;
            if (abstract_num == nullptr) return nullptr;
            const auto it = std::ranges::find(abstract_num->levels, l, &Level::level);
            return it == abstract_num->levels.end() ? nullptr : &*it;
        };
        const auto start = [&](std::size_t l) -> std::uint32_t {
            std::optional<std::size_t> v;
            if (const auto* o = override_of(l)) v = o->start;
            if (const auto* d = definition(l); !v && d != nullptr) v = d->start;
            return static_cast<std::uint32_t>(std::min<std::size_t>(v.value_or(1), std::numeric_limits<std::uint32_t>::max()));
        };

        auto& counters = counters_[num_id];
        if (counters[level]) *counters[level] += *counters[level] == std::numeric_limits<std::uint32_t>::max() ? 0 : 1;
        else counters[level] = start(level);
        for (std::size_t l = level + 1; l < LIST_LEVELS; ++l) counters[l].reset();

        std::string marker;
        const Level* def = definition(level);
        if (def == nullptr) {
            marker = std::to_string(counters[level].value_or(1)) + ".";
        } else if (def->format == "bullet") {
            marker = "\xE2\x80\xA2";
        } else if (def->format != "none") {
            marker = def->text;
            for (std::size_t l = 0; l < LIST_LEVELS; ++l) {
                const std::string placeholder = "%" + std::to_string(l + 1);
                if (marker.find(placeholder) == std::string::npos) continue;
                const Level* lvl = definition(l);
                const std::string number = format_number(counters[l] ? *counters[l] : start(l), lvl ? lvl->format : "decimal");
                for (auto at = marker.find(placeholder); at != std::string::npos; at = marker.find(placeholder, at + number.size()))
                    marker.replace(at, placeholder.size(), number);
            }
        }
        return ListItem{num_id, static_cast<std::uint8_t>(level), std::move(marker)};
    }

    // Counter per level of each numbering instance; empty until used or after a shallower level reset it.
    std::unordered_map<std::size_t, std::array<std::optional<std::uint32_t>, LIST_LEVELS>> counters_;
};

// Page size and margins of the body's section properties. Section properties
// equal to docx-rs's defaults count as absent: Letter with 1 inch margins.
std::pair<PageSize, Margins> section_geometry(const Section& section) {
    const float m = DEFAULT_MARGIN;
    if (section == Section{} || section.w == 0 || section.h == 0) return {LETTER, Margins{m, m, m, m}};
    const PageSize page{static_cast<float>(section.w) / TWIPS_PER_POINT, static_cast<float>(section.h) / TWIPS_PER_POINT};
    // Negative margins let text overlap the header; clamp so the text area keeps at least a third of the page.
    const auto margin = [](std::int32_t twips, float extent) {
        return std::min(static_cast<float>(std::max(twips, 0)) / TWIPS_PER_POINT, extent / 3.0F);
    };
    return {page, Margins{margin(section.top, page.height), margin(section.right, page.width), margin(section.bottom, page.height),
                          margin(section.left, page.width)}};
}

struct Parsed {
    Outline outline;
    std::pair<PageSize, Margins> geometry;
};

Parsed read_docx(std::span<const std::uint8_t> bytes) {
    auto opened = ooxml::Package::open(bytes, Format::Docx);
    if (!opened) fail("Failed to read from zip.");
    ooxml::Package& pkg = *opened;

    (void)parse_xml(read_part(pkg, "[Content_Types].xml"));
    std::string document_path = "word/document.xml";
    const auto package_rels = parse_xml(read_part(pkg, "_rels/.rels"));
    for (const auto& rel : package_rels->document_element().children()) {
        if (rel.type() == pugi::node_element && ooxml::attr(rel, "Type") == std::string(REL_PREFIX) + "officeDocument") {
            document_path = std::string(ooxml::attr(rel, "Target").value_or(""));
            break;
        }
    }
    const DocRels rels = read_document_rels(pkg, document_path);
    const auto rel_part = [&](std::string_view type) { return first_target(rels, std::string(REL_PREFIX) + std::string(type)); };

    // Comments are only parsed; a part that exists must be XML.
    for (const auto& path : {first_target(rels, "http://schemas.microsoft.com/office/2011/relationships/commentsExtended"),
                             rel_part("comments")}) {
        if (!path) continue;
        if (auto data = pkg.read(zip_name(*path)); data && *data) (void)parse_xml(std::string((*data)->begin(), (*data)->end()));
    }
    const auto document = parse_xml(read_part(pkg, document_path));
    Reader reader;
    if (auto path = rel_part("styles")) reader.styles = read_styles(*parse_xml(read_part(pkg, *path)));
    if (auto path = rel_part("numbering")) reader.numberings = read_numberings(*parse_xml(read_part(pkg, *path)));
    for (const auto type : {"settings", "webSettings"})
        if (auto path = rel_part(type)) (void)parse_xml(read_part(pkg, *path));

    Parsed out;
    Section section;
    reader.body(*document, out.outline, section);
    out.geometry = section_geometry(section);
    return out;
}

// --- Layout --------------------------------------------------------------------

class Layout {
  public:
    Layout(const Fonts& fonts, float body_size, Margins margins, float width, float bottom)
        : fonts_(fonts), body_size_(body_size), pages_(1), margins_(margins), width_(width), bottom_(bottom), y_(margins.top) {}

    void paragraph(std::size_t block, const Paragraph& p) {
        if (p.page_break_before && !page_is_empty()) new_page();
        const auto level = p.heading_level;
        const float size = level ? (*level < HEADING_SIZES.size() ? HEADING_SIZES[*level] : 12.0F) : body_size_;
        if (level && y_ > margins_.top) y_ += size * 0.5F;
        const float indent = p.list ? LIST_INDENT * (static_cast<float>(p.list->level) + 1.0F) : 0.0F;
        const float x = margins_.left + indent;
        const auto lines = fonts_.wrap(p.text, size, level.has_value(), std::max(width_ - indent, size));
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const float y = advance(fonts_.line_height(size));
            if (i == 0 && p.list) push(op::Marker{x - LIST_INDENT, y, size, block});
            if (!lines[i].empty()) push(text_op(x, y, size, block, std::nullopt, p.text, lines[i]));
        }
        y_ += size * 0.5F;
        if (p.page_break_after) new_page();
    }

    void table(std::size_t block, const Table& t) {
        std::size_t cols = 0;
        for (const auto& row : t.rows) cols = std::max(cols, row.size());
        if (cols == 0) return;
        const float col_width = width_ / static_cast<float>(cols);
        const float text_width = std::max(col_width - 2.0F * CELL_PADDING, 1.0F);
        const float size = body_size_;
        const float line_height = fonts_.line_height(size);
        for (std::size_t r = 0; r < t.rows.size(); ++r) {
            const auto& row = t.rows[r];
            std::vector<std::vector<std::string_view>> lines;
            std::size_t most = 1;
            for (const auto& cell : row) most = std::max(most, lines.emplace_back(fonts_.wrap(cell, size, false, text_width)).size());
            const float row_height = static_cast<float>(most) * line_height + 2.0F * CELL_PADDING;
            const float y = advance(row_height);
            for (std::size_t c = 0; c < cols; ++c) {
                const float x = margins_.left + static_cast<float>(c) * col_width;
                push(op::Border{x, y, col_width, row_height});
                for (std::size_t i = 0; c < row.size() && i < lines[c].size(); ++i) {
                    if (lines[c][i].empty()) continue;
                    push(text_op(x + CELL_PADDING, y + CELL_PADDING + static_cast<float>(i) * line_height, size, block, std::pair{r, c},
                                 row[c], lines[c][i]));
                }
            }
        }
        y_ += size * 0.5F;
    }

    Pages finish() && {
        // A trailing page break leaves an empty last page Word would not show.
        if (pages_.size() > 1 && page_is_empty()) pages_.pop_back();
        return std::move(pages_);
    }

  private:
    // `line` is a view into `source`, as `Fonts::wrap` returns.
    static op::Text text_op(float x, float y, float size, std::size_t block, std::optional<std::pair<std::size_t, std::size_t>> cell,
                            std::string_view source, std::string_view line) {
        const auto start = static_cast<std::size_t>(std::max<std::ptrdiff_t>(line.data() - source.data(), 0));
        return op::Text{x, y, size, block, cell, start, start + line.size()};
    }

    void new_page() {
        pages_.emplace_back();
        y_ = margins_.top;
    }

    // Takes `height` below the cursor, on a new page when it doesn't fit unless the cursor is already at the
    // top (then it overflows). Returns the top of the taken space.
    float advance(float height) {
        if (y_ + height > bottom_ && y_ > margins_.top) new_page();
        y_ += height;
        return y_ - height;
    }

    void push(Op op) { pages_.back().push_back(op); }
    [[nodiscard]] bool page_is_empty() const { return pages_.back().empty(); }

    const Fonts& fonts_;
    float body_size_;
    Pages pages_;
    Margins margins_;
    // Width and bottom edge of the text area.
    float width_;
    float bottom_;
    float y_;
};

// Draws one line piece, advancing tabs by `TAB_EM`. Returns the advance.
float draw_segment(Canvas& canvas, const Fonts& fonts, TextStyle style, float x, float y, std::string_view text, bool underline) {
    float advance = 0.0F;
    for (std::size_t i = 0;; ++i) {
        const auto tab = text.find('\t');
        if (i > 0) advance += style.size * TAB_EM;
        if (tab != 0 && !text.empty()) advance += canvas.draw_text(fonts, style, x + advance, y, text.substr(0, tab));
        if (tab == std::string_view::npos) break;
        text.remove_prefix(tab + 1);
    }
    if (underline) canvas.fill_rect(x, y + style.size * 1.05F, advance, std::max(style.size / 14.0F, 1.0F), style.color);
    return advance;
}

// `str::get(a..b)`: the bytes when the range is in bounds on character boundaries.
std::optional<std::string_view> substr_get(std::string_view s, std::size_t a, std::size_t b) {
    const auto boundary = [&](std::size_t i) { return i == s.size() || (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0U) != 0x80U); };
    if (a > b || b > s.size() || !boundary(a) || !boundary(b)) return std::nullopt;
    return s.substr(a, b - a);
}

json::Value opt(const std::optional<std::string>& s) { return s ? json::Value(*s) : json::Value(nullptr); }

} // namespace

json::Value Outline::to_json() const {
    json::Array out;
    for (const auto& b : blocks) {
        if (const auto* p = b.paragraph()) {
            json::Array runs;
            for (const auto& r : p->runs)
                runs.emplace_back(json::Object{{"text", r.text}, {"bold", r.bold}, {"italic", r.italic}, {"underline", r.underline}});
            json::Value list = nullptr;
            if (p->list)
                list = json::Object{{"num_id", static_cast<std::uint64_t>(p->list->num_id)},
                                    {"level", static_cast<std::uint64_t>(p->list->level)},
                                    {"marker", p->list->marker}};
            out.emplace_back(json::Object{
                {"type", "paragraph"},
                {"style", opt(p->style)},
                {"heading_level", p->heading_level ? json::Value(static_cast<std::uint64_t>(*p->heading_level)) : json::Value(nullptr)},
                {"list", std::move(list)},
                {"runs", std::move(runs)},
                {"text", p->text},
                {"page_break_before", p->page_break_before},
                {"page_break_after", p->page_break_after},
            });
            continue;
        }
        json::Array rows;
        for (const auto& row : b.table()->rows) rows.emplace_back(json::Array(row.begin(), row.end()));
        out.emplace_back(json::Object{{"type", "table"}, {"rows", std::move(rows)}});
    }
    return json::Object{{"blocks", std::move(out)}};
}

Pages layout(const Outline& outline, PageSize page, Margins margins, const Fonts& fonts, float body_size) {
    Layout layout(fonts, body_size, margins, std::max(page.width - margins.left - margins.right, 1.0F), page.height - margins.bottom);
    for (std::size_t block = 0; block < outline.blocks.size(); ++block) {
        if (const auto* p = outline.blocks[block].paragraph()) layout.paragraph(block, *p);
        if (const auto* t = outline.blocks[block].table()) layout.table(block, *t);
    }
    return std::move(layout).finish();
}

} // namespace docx

using namespace docx;

Result<std::unique_ptr<DocxDoc>> DocxDoc::parse(std::span<const std::uint8_t> bytes) {
    try {
        auto parsed = read_docx(bytes);
        const auto [page, margins] = parsed.geometry;
        auto pages = layout(parsed.outline, page, margins, Fonts::none(), DocTypography{}.body);
        return std::unique_ptr<DocxDoc>(new DocxDoc(std::move(parsed.outline), page, margins, std::move(pages)));
    } catch (const Fatal& e) {
        return std::unexpected(DocsError::invalid(Format::Docx, e.message));
    } catch (...) {
        return std::unexpected(DocsError::invalid(Format::Docx, "malformed document part"));
    }
}

std::string DocxDoc::text() const {
    std::string out;
    for (std::size_t i = 0; i < outline_.blocks.size(); ++i) {
        if (i > 0) out.push_back('\n');
        if (const auto* p = outline_.blocks[i].paragraph()) out += p->text;
        if (const auto* t = outline_.blocks[i].table()) out += table_text(*t);
    }
    return out;
}

Result<PageSize> DocxDoc::page_size(std::size_t index) const { return page_size_with_opts(index, RenderOpts{}); }

Pages DocxDoc::layout_for(const RenderOpts& opts) const {
    return layout(outline_, page_, margins_, Fonts::none(), opts.typography.body);
}

std::size_t DocxDoc::page_count_with_opts(const RenderOpts& opts) const {
    return opts.typography.body == DocTypography{}.body ? pages_.size() : layout_for(opts).size();
}

Result<PageSize> DocxDoc::page_size_with_opts(std::size_t index, const RenderOpts& opts) const {
    const std::size_t count = page_count_with_opts(opts);
    if (index < count) return page_;
    return std::unexpected(DocsError::page_range(index, count));
}

std::optional<Result<json::Value>> DocxDoc::query(const DataQuery& query) const {
    if (const auto* t = std::get_if<query::Text>(&query.v); t != nullptr && !t->page) return Result<json::Value>(json::Value(text()));
    if (std::holds_alternative<query::Outline>(query.v)) return Result<json::Value>(outline_.to_json());
    return std::nullopt;
}

void DocxDoc::draw_op(Canvas& canvas, const Fonts& fonts, float scale, const RenderOpts& opts, const Op& op) const {
    if (const auto* b = std::get_if<op::Border>(&op)) {
        canvas.stroke_rect(b->x * scale, b->y * scale, b->w * scale, b->h * scale, scale, opts.palette.rule);
        return;
    }
    const auto* m = std::get_if<op::Marker>(&op);
    const auto* t = std::get_if<op::Text>(&op);
    const std::size_t block = m != nullptr ? m->block : t->block;
    if (block >= outline_.blocks.size()) return;
    const auto* p = outline_.blocks[block].paragraph();
    const TextStyle style = opts.text((m != nullptr ? m->size : t->size) * scale);
    if (m != nullptr) {
        if (p != nullptr && p->list) draw_segment(canvas, fonts, style, m->x * scale, m->y * scale, p->list->marker, false);
    } else if (p != nullptr && !t->cell) {
        // Run by run, so bold and underline follow the runs.
        float caret = t->x * scale;
        std::size_t run_start = 0;
        for (const auto& run : p->runs) {
            const std::size_t a = std::max(t->start, run_start);
            run_start += run.text.size();
            if (auto segment = substr_get(p->text, a, std::min(t->end, run_start)))
                caret += draw_segment(canvas, fonts, style.with_bold(p->heading_level.has_value() || run.bold), caret, t->y * scale,
                                      *segment, run.underline);
        }
    } else if (const auto* table = outline_.blocks[block].table(); table != nullptr && t->cell) {
        const auto [row, col] = *t->cell;
        if (row < table->rows.size() && col < table->rows[row].size())
            if (auto line = substr_get(table->rows[row][col], t->start, t->end))
                draw_segment(canvas, fonts, style, t->x * scale, t->y * scale, *line, false);
    }
}

Result<Rgba> DocxDoc::render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const {
    const bool custom = opts.typography.body != DocTypography{}.body;
    const Pages other = custom ? layout_for(opts) : Pages{};
    const Pages& pages = custom ? other : pages_;
    if (index >= pages.size()) return std::unexpected(DocsError::page_range(index, pages.size()));
    const auto [width, height] = page_.pixels(scale);
    Canvas canvas(width, height, opts.palette.page);
    for (const auto& op : pages[index]) draw_op(canvas, fonts, scale, opts, op);
    return std::move(canvas).into_rgba();
}

} // namespace loa::surfaces::docs
