// PPTX: slides with their shapes (placeholders inherit geometry from layouts and masters), text,
// tables, pictures and notes.

#include <algorithm>
#include <charconv>
#include <format>
#include <iterator>
#include <map>

#include "loa/surfaces/docs.hpp"
#include "ooxml.hpp"

namespace loa::surfaces::docs::detail {

namespace {

constexpr double EMU_PER_POINT = 12700.0;
constexpr PageSize DEFAULT_SLIDE_SIZE{720.0F, 540.0F};
constexpr float INSET_X = 7.2F, INSET_Y = 3.6F;
constexpr std::string_view PRESENTATION_PART = "ppt/presentation.xml";

using ooxml::Rel;
using Media = std::map<std::string, std::string, std::less<>>;

struct Failure { // thrown inside the reader, caught in `open_pptx`
    Error error;
};
template <typename T>
T take(Result<T> r) {
    if (!r) throw Failure{std::move(r.error())};
    return std::move(*r);
}
[[noreturn]] void invalid(std::string msg) { throw Failure{Error(Errc::parse, std::move(msg))}; }

float pt(double emu) { return float(emu / EMU_PER_POINT); }
bool blank(std::string_view s) { return s.find_first_not_of(" \t\r\n\f\v") == std::string_view::npos; }
bool is_title(const std::optional<std::string>& ph) { return ph && (*ph == "title" || *ph == "ctrTitle"); }
json::Value opt_json(const std::optional<std::string>& s) { return s ? json::Value(*s) : json::Value(nullptr); }

std::optional<double> num(const pugi::xml_node& e, std::string_view name) {
    const auto v = ooxml::attr(e, name);
    if (!v) return std::nullopt;
    std::string_view s = *v;
    s.remove_prefix(std::min(s.find_first_not_of(" \t\n\r"), s.size()));
    s = s.substr(0, s.find_last_not_of(" \t\n\r") + 1);
    if (s.starts_with('+') && !s.starts_with("+-")) s.remove_prefix(1);
    std::int64_t n = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) invalid(std::format("attribute {}=\"{}\" is not a number", name, *v));
    return double(n);
}

enum class ShapeKind : std::uint8_t { Text, Picture, Table, Other };
struct ParaStyle {
    std::optional<float> size;
    bool bold = false;
};
struct Rect {
    double x = 0, y = 0, w = 0, h = 0;
};
struct Frame { // a group's offset and child space
    Rect off, child;
    Rect apply(Rect r) const {
        const double sx = child.w > 0.0 ? off.w / child.w : 1.0, sy = child.h > 0.0 ? off.h / child.h : 1.0;
        return {off.x + (r.x - child.x) * sx, off.y + (r.y - child.y) * sy, r.w * sx, r.h * sy};
    }
};

struct Shape {
    std::string name;
    ShapeKind kind = ShapeKind::Other;
    std::optional<std::string> placeholder, ph_idx, embed, image;
    std::optional<Rect> rect;
    std::vector<std::string> paragraphs;
    std::vector<ParaStyle> styles;
    json::Value to_json() const {
        static constexpr std::string_view KINDS[] = {"text", "picture", "table", "other"};
        const Rect r = rect.value_or(Rect{});
        return json::Object{{"name", name}, {"kind", KINDS[std::size_t(kind)]}, {"placeholder", opt_json(placeholder)},
                            {"x", double(pt(r.x))}, {"y", double(pt(r.y))}, {"width", double(pt(r.w))}, {"height", double(pt(r.h))},
                            {"paragraphs", json::Array(paragraphs.begin(), paragraphs.end())}, {"image", opt_json(image)}};
    }
};

struct Slide {
    std::size_t index = 0;
    std::optional<std::string> title, notes;
    std::vector<std::string> body;
    std::vector<Shape> shapes;
    json::Value to_json() const {
        json::Array out;
        for (const auto& s : shapes) out.push_back(s.to_json());
        return json::Object{{"index", std::uint64_t(index)}, {"title", opt_json(title)}, {"body", json::Array(body.begin(), body.end())},
                            {"notes", opt_json(notes)}, {"shapes", std::move(out)}};
    }
};

enum class Tag : std::uint8_t { Group, Shape, Xfrm, Paragraph, Text, TableRow, TableCell, Skip, Other };

// Walks a slide, layout or master tree into shapes with absolute geometry.
class ShapeParser {
  public:
    std::vector<Shape> shapes;

    void walk(const pugi::xml_node& node, Tag parent, int cells) {
        for (auto child = node.first_child(); child; child = child.next_sibling()) {
            if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
                if (parent == Tag::Text && cur_ && cur_->in_paragraph) cur_->paragraph += child.value();
            } else if (child.type() == pugi::node_element) {
                const Tag tag = open(child, parent);
                if (tag == Tag::Skip) continue;
                walk(child, tag, cells + (tag == Tag::TableCell));
                close(tag, cells > 0);
            }
        }
    }

  private:
    struct Builder {
        Shape shape;
        std::string_view element;
        bool is_table = false, in_paragraph = false, style_from_run = false;
        std::string paragraph;
        ParaStyle style;
        std::vector<std::string> cell, row;
        std::optional<ParaStyle> row_style;
    };

    Tag open(const pugi::xml_node& e, Tag parent) {
        const std::string_view name = ooxml::local_name(e);
        if ((name == "spTree" || name == "grpSp") && !cur_) {
            frames_.emplace_back();
            return Tag::Group;
        }
        if ((name == "sp" || name == "pic" || name == "graphicFrame" || name == "cxnSp") && !cur_) {
            cur_.emplace().element = name == "sp" ? "sp" : name == "pic" ? "pic" : name == "cxnSp" ? "cxnSp" : "graphicFrame";
            return Tag::Shape;
        }
        if (name == "Fallback") return Tag::Skip;
        if (name == "xfrm") return Tag::Xfrm;
        if (name == "tr") return Tag::TableRow;
        if (name == "t") return Tag::Text;
        if ((name == "off" || name == "ext" || name == "chOff" || name == "chExt") && parent == Tag::Xfrm) geometry(e, name);
        if (name == "rPr" || name == "endParaRPr") run_props(e, name == "rPr");
        if (name == "tc") {
            if (cur_) cur_->cell.clear();
            return Tag::TableCell;
        }
        if (!cur_) return Tag::Other;
        Shape& shape = cur_->shape;
        const auto str = [](std::string_view v) { return std::string(v); };
        if (name == "cNvPr" && shape.name.empty()) {
            shape.name = ooxml::attr(e, "name").value_or("");
        } else if (name == "ph") {
            shape.placeholder = ooxml::attr(e, "type").value_or("obj");
            shape.ph_idx = ooxml::attr(e, "idx").transform(str);
        } else if (name == "blip" && !shape.embed) {
            shape.embed = ooxml::attr(e, "embed").transform(str);
        } else if (name == "tbl") {
            cur_->is_table = true;
        } else if (name == "br" && cur_->in_paragraph) {
            cur_->paragraph.push_back('\n');
        } else if (name == "p") {
            cur_->in_paragraph = true;
            cur_->paragraph.clear();
            cur_->style = ParaStyle{};
            cur_->style_from_run = false;
            return Tag::Paragraph;
        }
        return Tag::Other;
    }

    void geometry(const pugi::xml_node& e, std::string_view name) {
        const bool offset = name.ends_with("ff"), own = name == "off" || name == "ext";
        const auto a = num(e, offset ? "x" : "cx"), b = num(e, offset ? "y" : "cy");
        Rect* target = nullptr;
        if (cur_ && own) target = &cur_->shape.rect.emplace(cur_->shape.rect.value_or(Rect{}));
        else if (!cur_ && !frames_.empty()) target = own ? &frames_.back().off : &frames_.back().child;
        if (!target) return;
        (offset ? target->x : target->w) = a.value_or(0.0);
        (offset ? target->y : target->h) = b.value_or(0.0);
    }

    void run_props(const pugi::xml_node& e, bool run) { // the first run's size and weight style the paragraph
        if (!cur_ || !cur_->in_paragraph || cur_->style_from_run) return;
        ParaStyle style;
        if (const auto sz = num(e, "sz"); sz && *sz / 100.0 > 0.0) style.size = float(*sz / 100.0);
        style.bold = ooxml::attr(e, "b") == "1" || ooxml::attr(e, "b") == "true";
        cur_->style = style;
        cur_->style_from_run = run;
    }

    static std::string join(const std::vector<std::string>& parts, std::string_view sep) {
        std::string out;
        for (std::size_t i = 0; i < parts.size(); ++i) out += (i ? std::string(sep) : "") + parts[i];
        return out;
    }

    void close(Tag tag, bool in_cell) {
        if (tag == Tag::Group) frames_.pop_back();
        if (tag == Tag::Shape) finish_shape();
        if (!cur_) return;
        Builder& b = *cur_;
        if (tag == Tag::Paragraph) {
            b.in_paragraph = false;
            std::string text = std::exchange(b.paragraph, {});
            if (!in_cell) {
                b.shape.paragraphs.push_back(std::move(text));
                b.shape.styles.push_back(b.style);
                return;
            }
            if (!b.row_style) b.row_style = b.style;
            if (!blank(text)) b.cell.push_back(std::move(text));
        } else if (tag == Tag::TableCell) {
            b.row.push_back(join(std::exchange(b.cell, {}), " "));
        } else if (tag == Tag::TableRow) { // a table row reads as one paragraph `a | b | c`
            b.shape.paragraphs.push_back(join(std::exchange(b.row, {}), " | "));
            b.shape.styles.push_back(b.row_style.value_or(ParaStyle{}));
            b.row_style.reset();
        }
    }

    void finish_shape() {
        Builder b = std::move(*cur_);
        cur_.reset();
        Shape shape = std::move(b.shape);
        if (shape.rect)
            for (auto f = frames_.rbegin(); f != frames_.rend(); ++f) shape.rect = f->apply(*shape.rect);
        const bool text = shape.placeholder || !std::ranges::all_of(shape.paragraphs, blank);
        if (b.element == "sp" && text) shape.kind = ShapeKind::Text;
        else if (b.element == "pic") shape.kind = ShapeKind::Picture;
        else if (b.element == "graphicFrame" && b.is_table) shape.kind = ShapeKind::Table;
        shapes.push_back(std::move(shape));
    }

    std::vector<Frame> frames_;
    std::optional<Builder> cur_;
};

std::optional<std::vector<Shape>> read_shapes(ooxml::Package& pkg, std::string_view part) {
    auto doc = take(pkg.xml(part));
    if (!doc) return std::nullopt;
    ShapeParser parser;
    parser.walk(*doc, Tag::Other, 0);
    return std::move(parser.shapes);
}

struct Template { // a layout or master: its placeholders and the template it inherits from
    std::vector<Shape> placeholders;
    std::optional<std::string> parent;
};
using Templates = std::map<std::string, Template, std::less<>>;

const Rel* find_rel(const std::vector<Rel>& rels, std::string_view suffix) {
    const auto it = std::ranges::find_if(rels, [&](const Rel& r) { return r.kind.ends_with(suffix); });
    return it == rels.end() ? nullptr : &*it;
}

void load_template(ooxml::Package& pkg, Templates& templates, const std::string& part) {
    if (templates.contains(part)) return;
    Template t;
    for (auto& s : read_shapes(pkg, part).value_or(std::vector<Shape>{}))
        if (s.placeholder) t.placeholders.push_back(std::move(s));
    if (const Rel* r = find_rel(take(pkg.rels(part)), "/slideMaster")) t.parent = r->target;
    const auto parent = t.parent;
    templates.emplace(part, std::move(t));
    if (parent) load_template(pkg, templates, *parent);
}

std::string_view family(std::string_view kind) { return kind == "ctrTitle" ? "title" : kind == "subTitle" || kind == "obj" ? "body" : kind; }

std::optional<Rect> inherited_rect(const Templates& templates, const std::string* part, std::string_view kind, std::optional<std::string> idx) {
    for (; part; idx.reset()) { // match by index on the layout, by family above
        const auto t = templates.find(*part);
        if (t == templates.end()) return std::nullopt;
        const auto& ps = t->second.placeholders;
        auto it = idx ? std::ranges::find(ps, idx, &Shape::ph_idx) : ps.end();
        if (it == ps.end()) it = std::ranges::find_if(ps, [&](const Shape& p) { return family(*p.placeholder) == family(kind); });
        if (it != ps.end() && it->rect) return it->rect;
        part = t->second.parent ? &*t->second.parent : nullptr;
    }
    return std::nullopt;
}

std::optional<std::string> joined(const std::vector<std::string>& paragraphs) {
    std::optional<std::string> out;
    for (const auto& p : paragraphs)
        if (!blank(p)) out = out ? *out + "\n" + p : p;
    return out;
}

Slide read_slide(ooxml::Package& pkg, Templates& templates, Media& media, std::size_t index, const std::string& part) {
    auto shapes = read_shapes(pkg, part);
    if (!shapes) invalid(std::format("slide part {} is missing", part));
    const auto rels = take(pkg.rels(part));
    const Rel* layout_rel = find_rel(rels, "/slideLayout");
    const std::string* layout = layout_rel ? &layout_rel->target : nullptr;
    if (layout) load_template(pkg, templates, *layout);
    Slide slide{index, {}, {}, {}, std::move(*shapes)};
    for (auto& s : slide.shapes) {
        if (!s.rect && s.placeholder) s.rect = inherited_rect(templates, layout, *s.placeholder, s.ph_idx);
        if (const auto it = s.embed ? std::ranges::find(rels, *s.embed, &Rel::id) : rels.end(); it != rels.end()) s.image = it->target;
        if (s.image && !media.contains(*s.image))
            if (auto bytes = take(pkg.read(*s.image))) media.emplace(*s.image, std::move(*bytes));
    }
    const auto title = std::ranges::find_if(slide.shapes, [](const Shape& s) { return is_title(s.placeholder); });
    if (title != slide.shapes.end()) slide.title = joined(title->paragraphs);
    for (auto s = slide.shapes.begin(); s != slide.shapes.end(); ++s)
        if (s != title && (s->kind == ShapeKind::Text || s->kind == ShapeKind::Table) && s->placeholder != "sldNum")
            std::ranges::copy_if(s->paragraphs, std::back_inserter(slide.body), [](const std::string& p) { return !blank(p); });
    if (const Rel* notes = find_rel(rels, "/notesSlide")) {
        std::vector<std::string> paragraphs;
        for (const auto& s : read_shapes(pkg, notes->target).value_or(std::vector<Shape>{}))
            if (s.placeholder == "body") paragraphs.insert(paragraphs.end(), s.paragraphs.begin(), s.paragraphs.end());
        slide.notes = joined(paragraphs);
    }
    return slide;
}

class PptxDoc final : public Paged {
  public:
    PageSize size = DEFAULT_SLIDE_SIZE;
    std::vector<Slide> slides;
    Media media;

    std::size_t page_count() const override { return slides.size(); }
    Result<PageSize> page_size(std::size_t index) const override {
        if (index >= slides.size()) return page_range(index, slides.size());
        return size;
    }
    std::optional<Result<json::Value>> query(const DataQuery& q) const override {
        if (q.kind == "text" && q.page) {
            if (*q.page >= slides.size()) return page_range(*q.page, slides.size());
            return slides[*q.page].to_json();
        }
        if (q.kind == "text") return json::Value(text());
        if (q.kind != "slides") return std::nullopt;
        json::Array out;
        for (const auto& s : slides) out.push_back(s.to_json());
        return json::Value(std::move(out));
    }
    Result<Rgba> render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const override;

  private:
    std::string text() const {
        std::string out;
        for (const auto& s : slides) {
            out += std::format("{}Slide {}\n", out.empty() ? "" : "\n", s.index + 1);
            if (s.title) out += *s.title + "\n";
            for (const auto& line : s.body) out += line + "\n";
            if (s.notes) out += std::format("Notes: {}\n", *s.notes);
        }
        return out;
    }
};

Result<Rgba> PptxDoc::render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const {
    if (index >= slides.size()) return page_range(index, slides.size());
    const auto [width, height] = size.pixels(scale);
    Canvas canvas(width, height, opts.palette.page);
    for (const auto& shape : slides[index].shapes) {
        const bool title = is_title(shape.placeholder);
        const Rect r = shape.rect.value_or(Rect{});
        float x = pt(r.x), y = pt(r.y), w = pt(r.w), h = pt(r.h);
        if (!(w > 0 && h > 0)) { // placeholder without geometry: the usual title or body area
            if (!shape.placeholder || shape.paragraphs.empty()) continue;
            x = size.width * 0.05F, w = size.width * 0.9F;
            y = size.height * (title ? 0.04F : 0.24F), h = size.height * (title ? 0.16F : 0.7F);
        }
        x *= scale, y *= scale, w *= scale, h *= scale;
        if (shape.kind == ShapeKind::Picture) {
            const auto it = shape.image ? media.find(*shape.image) : media.end();
            auto image = it != media.end() ? decode_image(std::span(reinterpret_cast<const std::uint8_t*>(it->second.data()), it->second.size()))
                                           : fail(Errc::not_found, "no image");
            if (image) canvas.blit(*image, x, y, w, h);
            else canvas.fill_rect(x, y, w, h, opts.palette.rule);
        } else if (shape.kind == ShapeKind::Table) {
            canvas.stroke_rect(x, y, w, h, scale, opts.palette.grid);
        }
        const float max_width = std::max(w - 2.0F * INSET_X * scale, 1.0F);
        float top = y + INSET_Y * scale;
        for (std::size_t i = 0; i < shape.paragraphs.size(); ++i) {
            const ParaStyle style = i < shape.styles.size() ? shape.styles[i] : ParaStyle{};
            const float px = style.size.value_or(opts.typography.slide) * scale;
            for (std::string_view line : fonts.wrap(shape.paragraphs[i], px, style.bold || title, max_width)) {
                if (top >= float(canvas.height())) break;
                canvas.draw_text(fonts, px, style.bold || title, opts.palette.text, x + INSET_X * scale, top, line);
                top += fonts.line_height(px);
            }
        }
    }
    return std::move(canvas).into_rgba();
}

} // namespace

Result<std::unique_ptr<Paged>> open_pptx(std::span<const std::uint8_t> bytes) {
    try {
        auto pkg = take(ooxml::Package::open(bytes));
        auto presentation = take(pkg.xml(PRESENTATION_PART));
        if (!presentation) invalid(std::format("{} is missing", PRESENTATION_PART));
        auto doc = std::make_unique<PptxDoc>();
        std::vector<std::string> order;
        ooxml::each(*presentation, [&](const pugi::xml_node& e) {
            if (ooxml::local_name(e) == "sldSz") {
                const auto cx = num(e, "cx"), cy = num(e, "cy");
                if (!cx || !cy || *cx <= 0 || *cy <= 0) invalid("p:sldSz needs a positive cx and cy");
                doc->size = PageSize{pt(*cx), pt(*cy)};
            } else if (ooxml::local_name(e) == "sldId") {
                std::optional<std::string_view> rid; // `r:id`, not the plain `id`
                for (auto a = e.first_attribute(); a; a = a.next_attribute())
                    if (std::string_view(a.name()).find(':') != std::string_view::npos && ooxml::local_name(a) == "id") rid = a.value();
                if (!rid) invalid("p:sldId lacks r:id");
                order.emplace_back(*rid);
            }
            return true;
        });
        const auto rels = take(pkg.rels(PRESENTATION_PART));
        Templates templates;
        for (std::size_t i = 0; i < order.size(); ++i) {
            const auto rel = std::ranges::find_if(rels, [&](const Rel& r) { return r.id == order[i] && r.kind.ends_with("/slide"); });
            if (rel == rels.end()) invalid(std::format("slide relationship {} is missing", order[i]));
            doc->slides.push_back(read_slide(pkg, templates, doc->media, i, rel->target));
        }
        return std::unique_ptr<Paged>(std::move(doc));
    } catch (Failure& f) {
        return std::unexpected(std::move(f.error));
    } catch (const std::exception&) {
        return fail(Errc::parse, "malformed document part");
    }
}

} // namespace loa::surfaces::docs::detail
