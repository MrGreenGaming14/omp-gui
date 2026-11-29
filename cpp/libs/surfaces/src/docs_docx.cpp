// DOCX: paragraphs (styles, headings, numbered lists), tables, sections and a flowing page layout.

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <ranges>
#include <variant>

#include "loa/surfaces/docs.hpp"
#include "ooxml.hpp"

namespace loa::surfaces::docs::detail {

namespace {

constexpr std::array<float, 4> HEADING_SIZES{26.0F, 20.0F, 16.0F, 14.0F};

struct Run {
    std::string text;
    bool bold = false, italic = false, underline = false;
};
struct ListItem {
    std::size_t num_id = 0;
    std::uint8_t level = 0;
    std::string marker;
};
struct Paragraph {
    std::optional<std::string> style;
    std::optional<std::uint8_t> heading_level;
    std::optional<ListItem> list;
    std::vector<Run> runs;
    std::string text;
    bool page_break_before = false, page_break_after = false;
};
struct Table {
    std::vector<std::vector<std::string>> rows;
};
using Blocks = std::vector<std::variant<Paragraph, Table>>;
struct Margins {
    float top = 0, right = 0, bottom = 0, left = 0;
};

constexpr PageSize LETTER{612.0F, 792.0F};
constexpr float DEFAULT_MARGIN = 72.0F, TWIPS_PER_POINT = 20.0F, LIST_INDENT = 18.0F, CELL_PADDING = 4.0F, TAB_EM = 0.6F;
constexpr std::size_t LIST_LEVELS = 9, MAX_STYLE_DEPTH = 16;

struct Fatal {
    std::string message;
};
[[noreturn]] void fail(std::string message) { throw Fatal{std::move(message)}; }

std::string_view lname(const pugi::xml_node& n) { return ooxml::local_name(n); }
std::string_view trim_ws(std::string_view s) {
    s.remove_prefix(std::min(s.find_first_not_of(" \t\n\r\f\v"), s.size()));
    return s.substr(0, s.find_last_not_of(" \t\n\r\f\v") + 1);
}

std::optional<std::size_t> parse_usize(std::string_view s) {
    std::size_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return s.empty() || ec != std::errc{} || end != s.data() + s.size() ? std::nullopt : std::optional(v);
}
std::size_t usize_attr(const pugi::xml_node& n, std::string_view key, std::size_t fallback = 0) {
    return ooxml::attr(n, key).and_then(parse_usize).value_or(fallback);
}
// `<w:b/>`, `<w:b w:val="0"/>`: on unless the value says off.
bool on(const pugi::xml_node& n) {
    const auto v = ooxml::attr(n, "val");
    return !v || (*v != "0" && *v != "false" && *v != "off");
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

struct Props { // paragraph or run properties
    std::optional<std::string> style;
    std::optional<bool> bold, italic, underline;
    std::optional<std::pair<std::size_t, std::size_t>> numbering; // numId, ilvl
    bool page_break_before = false;
};

Props read_props(const pugi::xml_node& node) {
    Props p;
    for (const auto& e : node.children()) {
        const auto n = lname(e);
        if (n == "pStyle" || n == "rStyle") p.style = ooxml::attr(e, "val").transform([](auto v) { return std::string(v); });
        else if (n == "b") p.bold = on(e);
        else if (n == "i") p.italic = on(e);
        else if (n == "u") p.underline = ooxml::attr(e, "val").value_or("single") != "none";
        else if (n == "pageBreakBefore") p.page_break_before = on(e);
        else if (n == "numPr") p.numbering = std::pair{usize_attr(e.find_child([](auto c) { return lname(c) == "numId"; }), "val"),
                                                       usize_attr(e.find_child([](auto c) { return lname(c) == "ilvl"; }), "val")};
    }
    return p;
}

struct Style {
    std::string name;
    std::optional<std::string> based_on;
    Props para, run;
};
struct Level {
    std::uint32_t start = 1;
    std::string format = "decimal", text;
};
struct Num {
    std::size_t abstract_id = 0;
    std::map<std::size_t, std::pair<std::optional<std::uint32_t>, std::optional<Level>>> overrides; // start, definition
};

Level read_level(const pugi::xml_node& node) {
    Level l;
    for (const auto& e : node.children()) {
        const auto v = ooxml::attr(e, "val");
        if (lname(e) == "start" && v) l.start = std::uint32_t(parse_usize(*v).value_or(1));
        if (lname(e) == "numFmt" && v) l.format = *v;
        if (lname(e) == "lvlText" && v) l.text = *v;
    }
    return l;
}

std::string format_number(std::uint32_t n, std::string_view format) {
    static constexpr std::pair<std::uint32_t, std::string_view> NUMERALS[] = {{1000, "M"}, {900, "CM"}, {500, "D"}, {400, "CD"}, {100, "C"}, {90, "XC"},
                                                                              {50, "L"}, {40, "XL"}, {10, "X"}, {9, "IX"}, {5, "V"}, {4, "IV"}, {1, "I"}};
    if ((format == "lowerLetter" || format == "upperLetter") && n > 0)
        return std::string((n - 1) / 26 + 1, char((format == "upperLetter" ? 'A' : 'a') + (n - 1) % 26));
    if ((format == "lowerRoman" || format == "upperRoman") && n > 0) {
        std::string roman;
        for (const auto& [value, numeral] : NUMERALS)
            for (; n >= value; n -= value) roman += numeral;
        return format == "lowerRoman" ? ascii_lower(roman) : roman;
    }
    return (format == "decimalZero" && n < 10 ? "0" : "") + std::to_string(n);
}

std::optional<std::uint8_t> heading_level_of(std::string_view label) {
    const std::string lower = ascii_lower(label);
    if (lower == "title") return 0;
    if (!lower.starts_with("heading")) return std::nullopt;
    const auto level = parse_usize(std::string(trim_ws(std::string_view(lower).substr(7))));
    return level && *level >= 1 && *level <= 9 ? std::optional(std::uint8_t(*level)) : std::nullopt;
}

// Paragraphs and table rows on lines, table cells separated by tabs.
std::string blocks_text(const Blocks& blocks) {
    std::string out;
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        if (i > 0) out.push_back('\n');
        if (const auto* p = std::get_if<Paragraph>(&blocks[i])) out += p->text;
        else
            for (const auto& [r, row] : std::get<Table>(blocks[i]).rows | std::views::enumerate)
                for (std::size_t c = 0; c < row.size(); ++c) out += (c > 0 ? "\t" : r > 0 ? "\n" : "") + row[c];
    }
    return out;
}

// Reads `word/document.xml` with its styles and numbering into blocks.
class Reader {
  public:
    std::map<std::string, Style, std::less<>> styles;
    std::map<std::size_t, std::vector<Level>> abstracts; // by abstractNumId, indexed by ilvl
    std::map<std::size_t, Num> nums;
    PageSize page = LETTER;
    Margins margins{DEFAULT_MARGIN, DEFAULT_MARGIN, DEFAULT_MARGIN, DEFAULT_MARGIN};

    void read_styles(const pugi::xml_node& root) {
        ooxml::each(root, [&](const pugi::xml_node& e) {
            if (lname(e) != "style") return lname(e) != "docDefaults";
            Style& s = styles[std::string(ooxml::attr(e, "styleId").value_or(""))];
            for (const auto& c : e.children()) {
                const auto n = lname(c);
                if (n == "name") s.name = ooxml::attr(c, "val").value_or("");
                else if (n == "basedOn") s.based_on = ooxml::attr(c, "val").transform([](auto v) { return std::string(v); });
                else if (n == "pPr") s.para = read_props(c);
                else if (n == "rPr") s.run = read_props(c);
            }
            return false;
        });
    }

    void read_numbering(const pugi::xml_node& root) {
        ooxml::each(root, [&](const pugi::xml_node& e) {
            if (lname(e) == "abstractNum") {
                auto& levels = abstracts[usize_attr(e, "abstractNumId")];
                for (const auto& l : e.children())
                    if (lname(l) == "lvl") {
                        const auto i = std::min(usize_attr(l, "ilvl"), LIST_LEVELS - 1);
                        levels.resize(std::max(levels.size(), i + 1));
                        levels[i] = read_level(l);
                    }
            } else if (lname(e) == "num") {
                Num& num = nums[usize_attr(e, "numId")];
                for (const auto& c : e.children()) {
                    if (lname(c) == "abstractNumId") num.abstract_id = usize_attr(c, "val");
                    if (lname(c) != "lvlOverride") continue;
                    auto& o = num.overrides[usize_attr(c, "ilvl")];
                    for (const auto& x : c.children()) {
                        if (lname(x) == "startOverride") o.first = std::uint32_t(usize_attr(x, "val", 1));
                        if (lname(x) == "lvl") o.second = read_level(x);
                    }
                }
            }
            return lname(e) != "abstractNum" && lname(e) != "num";
        });
    }

    void body(const pugi::xml_node& node, Blocks& out) {
        for (const auto& e : node.children()) {
            const auto n = lname(e);
            if (n == "p") out.emplace_back(paragraph(e));
            else if (n == "tbl") out.emplace_back(table(e));
            else if (n == "sectPr") section(e);
            else if (n == "body" || n == "sdt" || n == "sdtContent") body(e, out);
        }
    }

  private:
    // Run text: `t`, tabs and breaks; deleted and field-code text and drawings are skipped.
    static void run_text(const pugi::xml_node& node, std::string& text, bool& page_break) {
        for (const auto& c : node.children()) {
            if (c.type() == pugi::node_pcdata || c.type() == pugi::node_cdata) continue;
            const auto n = lname(c);
            if (n == "t") text += c.text().get();
            else if (n == "tab" || n == "ptab") text += '\t';
            else if (n == "br" || n == "cr") {
                text += '\n';
                page_break |= n == "br" && ooxml::attr(c, "type") == "page";
            } else if (n != "rPr" && n != "delText" && n != "instrText" && n != "drawing" && n != "Fallback") run_text(c, text, page_break);
        }
    }

    std::vector<const Style*> chain(const std::optional<std::string>& id) const {
        std::vector<const Style*> out;
        for (auto it = id ? styles.find(*id) : styles.end(); it != styles.end() && out.size() < MAX_STYLE_DEPTH;
             it = it->second.based_on ? styles.find(*it->second.based_on) : styles.end())
            out.push_back(&it->second);
        return out;
    }

    // Runs anywhere below the paragraph (hyperlinks, insertions, smart tags) except deletions.
    void runs(const pugi::xml_node& node, const std::vector<const Style*>& para_chain, Paragraph& out) const {
        for (const auto& r : node.children()) {
            const auto n = lname(r);
            if (n == "del" || n == "moveFrom" || n == "pPr") continue;
            if (n != "r") {
                runs(r, para_chain, out);
                continue;
            }
            const auto props = read_props(r.child("w:rPr"));
            std::string text;
            run_text(r, text, out.page_break_after);
            if (text.empty()) continue;
            auto inherited = chain(props.style);
            inherited.insert(inherited.end(), para_chain.begin(), para_chain.end());
            const auto flag = [&](std::optional<bool> Props::* f) {
                if (props.*f) return *(props.*f);
                for (const Style* s : inherited)
                    if (s->run.*f) return *(s->run.*f);
                return false;
            };
            out.runs.push_back(Run{text, flag(&Props::bold), flag(&Props::italic), flag(&Props::underline)});
            out.text += text;
        }
    }

    Paragraph paragraph(const pugi::xml_node& node) {
        const auto props = read_props(node.child("w:pPr"));
        Paragraph out{props.style, std::nullopt, std::nullopt, {}, {}, props.page_break_before, false};
        const auto para_chain = chain(props.style);
        runs(node, para_chain, out);
        auto numbering = props.numbering;
        for (const Style* s : para_chain)
            if (!numbering) numbering = s->para.numbering;
        if (out.style) {
            if (const auto it = styles.find(*out.style); it != styles.end()) out.heading_level = heading_level_of(it->second.name);
            if (!out.heading_level) out.heading_level = heading_level_of(*out.style);
        }
        if (numbering && numbering->first != 0) out.list = list_item(numbering->first, numbering->second);
        return out;
    }

    Table table(const pugi::xml_node& node) {
        Table t;
        for (const auto& tr : node.children())
            if (lname(tr) == "tr") {
                auto& row = t.rows.emplace_back();
                for (const auto& tc : tr.children())
                    if (lname(tc) == "tc") {
                        Blocks cell;
                        body(tc, cell);
                        row.push_back(blocks_text(cell));
                    }
            }
        return t;
    }

    void section(const pugi::xml_node& node) {
        const auto twips = [](const pugi::xml_node& e, std::string_view key) -> std::optional<float> {
            const auto v = ooxml::attr(e, key);
            double d = 0;
            if (!v || std::from_chars(v->data(), v->data() + v->size(), d).ec != std::errc{}) return std::nullopt;
            return float(std::max(d, 0.0)) / TWIPS_PER_POINT;
        };
        if (const auto sz = node.child("w:pgSz"); sz && twips(sz, "w").value_or(0) > 0 && twips(sz, "h").value_or(0) > 0)
            page = PageSize{*twips(sz, "w"), *twips(sz, "h")};
        if (const auto m = node.child("w:pgMar")) {
            const auto get = [&](std::string_view k, float extent) { return std::min(twips(m, k).value_or(DEFAULT_MARGIN), extent / 3.0F); };
            margins = Margins{get("top", page.height), get("right", page.width), get("bottom", page.height), get("left", page.width)};
        }
    }

    // The marker of the next item of list `num_id` at `level`, counting like Word.
    ListItem list_item(std::size_t num_id, std::size_t level) {
        level = std::min(level, LIST_LEVELS - 1);
        const auto num = nums.find(num_id);
        const auto definition = [&](std::size_t l) -> const Level* {
            if (num == nums.end()) return nullptr;
            if (const auto o = num->second.overrides.find(l); o != num->second.overrides.end() && o->second.second) return &*o->second.second;
            const auto a = abstracts.find(num->second.abstract_id);
            return a != abstracts.end() && l < a->second.size() ? &a->second[l] : nullptr;
        };
        const auto start = [&](std::size_t l) {
            if (num != nums.end())
                if (const auto o = num->second.overrides.find(l); o != num->second.overrides.end() && o->second.first) return *o->second.first;
            const Level* d = definition(l);
            return d ? d->start : 1U;
        };
        auto& counters = counters_[num_id];
        counters[level] = counters[level] ? *counters[level] + (*counters[level] < UINT32_MAX) : start(level);
        for (std::size_t l = level + 1; l < LIST_LEVELS; ++l) counters[l].reset();
        const Level* def = definition(level);
        std::string marker = !def ? std::to_string(*counters[level]) + "." : def->format == "bullet" ? "\xE2\x80\xA2" : def->format == "none" ? "" : def->text;
        for (std::size_t l = 0; def && def->format != "bullet" && l < LIST_LEVELS; ++l) {
            const std::string placeholder = "%" + std::to_string(l + 1);
            const Level* lvl = definition(l);
            const std::string number = format_number(counters[l].value_or(start(l)), lvl ? lvl->format : "decimal");
            for (auto at = marker.find(placeholder); at != std::string::npos; at = marker.find(placeholder, at + number.size()))
                marker.replace(at, placeholder.size(), number);
        }
        return ListItem{num_id, std::uint8_t(level), std::move(marker)};
    }

    std::map<std::size_t, std::array<std::optional<std::uint32_t>, LIST_LEVELS>> counters_;
};

class DocxDoc final : public Paged {
  public:
    DocxDoc(Blocks blocks, PageSize page, Margins margins) : blocks_(std::move(blocks)), page_(page), margins_(margins) {
        pages_ = Layout(*this, DocTypography{}.body).run();
    }
    std::size_t page_count() const override { return pages_; }
    Result<PageSize> page_size(std::size_t index) const override {
        if (index >= pages_) return page_range(index, pages_);
        return page_;
    }
    std::optional<Result<json::Value>> query(const DataQuery& q) const override {
        if (q.kind == "text" && !q.page) return json::Value(blocks_text(blocks_));
        if (q.kind == "outline") return outline();
        return std::nullopt;
    }
    // Lays the pages out again (another body size moves the breaks), drawing page `index`.
    Result<Rgba> render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const override {
        const auto [width, height] = page_.pixels(scale);
        Canvas canvas(width, height, opts.palette.page);
        Layout layout(*this, opts.typography.body);
        layout.draw = Layout::Draw{&canvas, &fonts, scale, opts.palette, index};
        if (const auto pages = layout.run(); index >= pages) return page_range(index, pages);
        return std::move(canvas).into_rgba();
    }

  private:
    // Flows the blocks over pages, breaking lines with box glyphs so the breaks don't depend on fonts.
    struct Layout {
        struct Draw {
            Canvas* canvas;
            const Fonts* fonts;
            float scale;
            DocPalette palette;
            std::size_t page;
        };
        Layout(const DocxDoc& d, float body) : doc(d), body_size(body), width(std::max(d.page_.width - d.margins_.left - d.margins_.right, 1.0F)),
                                               bottom(d.page_.height - d.margins_.bottom), y(d.margins_.top) {}
        const DocxDoc& doc;
        float body_size, width, bottom, y;
        std::size_t page = 0;
        bool empty = true; // nothing placed on `page` yet
        std::optional<Draw> draw;

        std::size_t run() {
            for (const auto& block : doc.blocks_) std::visit([&](const auto& b) { place(b); }, block);
            return page + (page == 0 || !empty);
        }
        void new_page() {
            ++page;
            empty = true;
            y = doc.margins_.top;
        }
        float advance(float height) {
            if (y + height > bottom && y > doc.margins_.top) new_page();
            y += height;
            return y - height;
        }
        // Marks the page used; whether to draw there.
        bool put() {
            empty = false;
            return draw && draw->page == page;
        }
        // Text with tabs, optionally underlined; returns the advance.
        float text(float x, float y, float size, bool bold, std::string_view s, bool underline = false) const {
            const float px = size * draw->scale, left = x * draw->scale, top = y * draw->scale;
            float advance = 0.0F;
            for (std::size_t i = 0;; ++i) {
                const auto tab = s.find('\t');
                if (i > 0) advance += px * TAB_EM;
                if (tab != 0 && !s.empty()) advance += draw->canvas->draw_text(*draw->fonts, px, bold, draw->palette.text, left + advance, top, s.substr(0, tab));
                if (tab == std::string_view::npos) break;
                s.remove_prefix(tab + 1);
            }
            if (underline) draw->canvas->fill_rect(left, top + px * 1.05F, advance, std::max(px / 14.0F, 1.0F), draw->palette.text);
            return advance / draw->scale;
        }

        void place(const Paragraph& p) {
            const Fonts none = Fonts::none();
            if (p.page_break_before && !empty) new_page();
            const auto level = p.heading_level;
            const float size = level ? (*level < HEADING_SIZES.size() ? HEADING_SIZES[*level] : 12.0F) : body_size;
            if (level && y > doc.margins_.top) y += size * 0.5F;
            const float indent = p.list ? LIST_INDENT * (float(p.list->level) + 1.0F) : 0.0F, x = doc.margins_.left + indent;
            const auto lines = none.wrap(p.text, size, level.has_value(), std::max(width - indent, size));
            for (std::size_t i = 0; i < lines.size(); ++i) {
                const float top = advance(none.line_height(size));
                if (i == 0 && p.list && put()) text(x - LIST_INDENT, top, size, false, p.list->marker);
                if (lines[i].empty() || !put()) continue;
                const std::size_t start = std::size_t(lines[i].data() - p.text.data()), end = start + lines[i].size();
                float caret = x;
                for (std::size_t run_start = 0; const auto& run : p.runs) { // the line's part of each run
                    const std::size_t a = std::max(start, run_start), b = std::min(end, run_start += run.text.size());
                    if (a < b) caret += text(caret, top, size, level.has_value() || run.bold, std::string_view(p.text).substr(a, b - a), run.underline);
                }
            }
            y += size * 0.5F;
            if (p.page_break_after) new_page();
        }

        void place(const Table& t) {
            const Fonts none = Fonts::none();
            std::size_t cols = 0;
            for (const auto& row : t.rows) cols = std::max(cols, row.size());
            if (cols == 0) return;
            const float col_width = width / float(cols), text_width = std::max(col_width - 2.0F * CELL_PADDING, 1.0F), line = none.line_height(body_size);
            for (const auto& row : t.rows) {
                std::vector<std::vector<std::string_view>> lines;
                std::size_t most = 1;
                for (const auto& cell : row) most = std::max(most, lines.emplace_back(none.wrap(cell, body_size, false, text_width)).size());
                const float row_height = float(most) * line + 2.0F * CELL_PADDING, top = advance(row_height);
                for (std::size_t c = 0; c < cols; ++c) {
                    const float x = doc.margins_.left + float(c) * col_width;
                    if (!put()) continue;
                    const float s = draw->scale;
                    draw->canvas->stroke_rect(x * s, top * s, col_width * s, row_height * s, s, draw->palette.rule);
                    for (std::size_t i = 0; c < row.size() && i < lines[c].size(); ++i)
                        if (!lines[c][i].empty()) text(x + CELL_PADDING, top + CELL_PADDING + float(i) * line, body_size, false, lines[c][i]);
                }
            }
            y += body_size * 0.5F;
        }
    };

    json::Value outline() const {
        const auto opt = [](const auto& v) { return v ? json::Value(*v) : json::Value(nullptr); };
        json::Array out;
        for (const auto& b : blocks_) {
            if (const auto* t = std::get_if<Table>(&b)) {
                json::Array rows;
                for (const auto& row : t->rows) rows.emplace_back(json::Array(row.begin(), row.end()));
                out.emplace_back(json::Object{{"type", "table"}, {"rows", std::move(rows)}});
                continue;
            }
            const auto& p = std::get<Paragraph>(b);
            json::Array runs;
            for (const auto& r : p.runs) runs.emplace_back(json::Object{{"text", r.text}, {"bold", r.bold}, {"italic", r.italic}, {"underline", r.underline}});
            json::Value list = nullptr;
            if (p.list) list = json::Object{{"num_id", std::uint64_t(p.list->num_id)}, {"level", std::uint64_t(p.list->level)}, {"marker", p.list->marker}};
            out.emplace_back(json::Object{{"type", "paragraph"}, {"style", opt(p.style)},
                                          {"heading_level", p.heading_level ? json::Value(std::uint64_t(*p.heading_level)) : json::Value(nullptr)},
                                          {"list", std::move(list)}, {"runs", std::move(runs)}, {"text", p.text},
                                          {"page_break_before", p.page_break_before}, {"page_break_after", p.page_break_after}});
        }
        return json::Object{{"blocks", std::move(out)}};
    }

    Blocks blocks_;
    PageSize page_;
    Margins margins_;
    std::size_t pages_ = 1;
};

} // namespace

Result<std::unique_ptr<Paged>> open_docx(std::span<const std::uint8_t> bytes) {
    try {
        const auto take = [](auto r) {
            if (!r) fail(r.error().msg);
            return std::move(*r);
        };
        auto pkg = take(ooxml::Package::open(bytes));
        std::string document_path = "word/document.xml";
        for (const auto& rel : take(pkg.rels("")))
            if (rel.kind.ends_with("/officeDocument")) document_path = rel.target;
        auto document = take(pkg.xml(document_path));
        if (!document) fail(document_path + " is missing");
        Reader reader;
        for (const auto& rel : take(pkg.rels(document_path))) {
            const bool styles = rel.kind.ends_with("/styles"), numbering = rel.kind.ends_with("/numbering");
            if (!styles && !numbering) continue;
            if (auto part = take(pkg.xml(rel.target))) styles ? reader.read_styles(*part) : reader.read_numbering(*part);
        }
        Blocks blocks;
        reader.body(document->document_element(), blocks);
        return std::unique_ptr<Paged>(std::make_unique<DocxDoc>(std::move(blocks), reader.page, reader.margins));
    } catch (const Fatal& e) {
        return loa::fail(Errc::parse, e.message);
    } catch (...) {
        return loa::fail(Errc::parse, "malformed document part");
    }
}

} // namespace loa::surfaces::docs::detail
