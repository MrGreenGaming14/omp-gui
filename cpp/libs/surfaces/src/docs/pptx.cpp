#include "loa/surfaces/docs/pptx.hpp"

#include <algorithm>
#include <exception>
#include <format>
#include <iterator>
#include <map>
#include <utility>

#include "loa/surfaces/docs/images.hpp"
#include "loa/surfaces/docs/ooxml.hpp"

namespace loa::surfaces::docs {

namespace {

// English Metric Units per point.
constexpr double EMU_PER_POINT = 12700.0;
// Slide size when `p:sldSz` is missing (4:3).
constexpr PageSize DEFAULT_SLIDE_SIZE{720.0F, 540.0F};
// Default left/right and top text insets of a text body, in points.
constexpr float INSET_X = 7.2F;
constexpr float INSET_Y = 3.6F;

constexpr std::string_view PRESENTATION_PART = "ppt/presentation.xml";

using ooxml::Package;
using ooxml::Rel;
using ooxml::XmlResult;

float pt(double emu) { return static_cast<float>(emu / EMU_PER_POINT); }

bool blank(std::string_view s) { return s.find_first_not_of(" \t\r\n\f\v") == std::string_view::npos; }

bool is_title(const std::optional<std::string>& placeholder) {
    return placeholder && (*placeholder == "title" || *placeholder == "ctrTitle");
}

json::Value opt_json(const std::optional<std::string>& s) { return s ? json::Value(*s) : json::Value(nullptr); }

json::Value strings_json(const std::vector<std::string>& v) { return json::Array(v.begin(), v.end()); }

// A whole number attribute; a malformed one is thrown as its XML error text.
std::optional<double> num(const pugi::xml_node& e, std::string_view name) {
    auto v = ooxml::num_attr(e, name);
    if (!v) throw std::move(v.error());
    return *v;
}

// A rectangle in EMU.
struct Rect {
    double x = 0, y = 0, w = 0, h = 0;
};

// A group's transform from its child coordinate space to its parent's.
struct Frame {
    Rect off, child;

    [[nodiscard]] Rect apply(Rect r) const {
        const double sx = child.w > 0.0 ? off.w / child.w : 1.0;
        const double sy = child.h > 0.0 ? off.h / child.h : 1.0;
        return {off.x + (r.x - child.x) * sx, off.y + (r.y - child.y) * sy, r.w * sx, r.h * sy};
    }
};

// A shape as read from a slide, layout, master or notes part.
struct ParsedShape {
    std::string name;
    ShapeKind kind = ShapeKind::Other;
    std::optional<std::string> placeholder;
    std::optional<std::string> ph_idx;
    // Geometry on the slide, none when the shape has no `xfrm`.
    std::optional<Rect> rect;
    std::vector<std::string> paragraphs;
    std::vector<ParaStyle> styles;
    // Relationship id of the picture.
    std::optional<std::string> embed;
};

// What an element was opened as.
enum class Tag : std::uint8_t { Group, Shape, Xfrm, Paragraph, Text, TableRow, TableCell, Skip, Other };

struct Builder {
    ParsedShape shape;
    // The element the shape was opened from (`sp`, `pic`, `graphicFrame`, `cxnSp`).
    std::string_view element;
    bool is_table = false;
    bool in_paragraph = false;
    std::string paragraph;
    ParaStyle style;
    bool style_from_run = false;
    std::vector<std::string> cell;
    std::vector<std::string> row;
    std::optional<ParaStyle> row_style;
};

// Reads the shapes of a shape tree in document order, groups flattened.
class ShapeParser {
  public:
    std::vector<ParsedShape> shapes;

    // Visits `node`'s children; `parent` is what `node` was opened as, `cells` how many table cells are open.
    void walk(const pugi::xml_node& node, Tag parent, int cells) {
        for (auto child = node.first_child(); child; child = child.next_sibling()) {
            if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
                if (parent == Tag::Text && current_ && current_->in_paragraph) current_->paragraph += child.value();
            } else if (child.type() == pugi::node_element) {
                const Tag tag = open(child, parent);
                if (tag == Tag::Skip) continue;
                walk(child, tag, cells + (tag == Tag::TableCell ? 1 : 0));
                close(tag, cells > 0);
            }
        }
    }

  private:
    // Transforms of the open groups, the shape tree first.
    std::vector<Frame> frames_;
    std::optional<Builder> current_;

    Tag open(const pugi::xml_node& e, Tag parent) {
        const std::string_view name = ooxml::local_name(e);
        if ((name == "spTree" || name == "grpSp") && !current_) {
            frames_.emplace_back();
            return Tag::Group;
        }
        if ((name == "sp" || name == "pic" || name == "graphicFrame" || name == "cxnSp") && !current_) {
            current_.emplace().element = name == "sp" ? "sp" : name == "pic" ? "pic" : name == "cxnSp" ? "cxnSp" : "graphicFrame";
            return Tag::Shape;
        }
        if (name == "Fallback") return Tag::Skip;
        if (name == "xfrm") return Tag::Xfrm;
        if (name == "tr") return Tag::TableRow;
        if (name == "t") return Tag::Text;
        if ((name == "off" || name == "ext" || name == "chOff" || name == "chExt") && parent == Tag::Xfrm) geometry(e, name);
        if (name == "rPr" || name == "endParaRPr") run_props(e, name == "rPr");
        if (name == "tc") {
            if (current_) current_->cell.clear();
            return Tag::TableCell;
        }
        if (!current_) return Tag::Other;
        ParsedShape& shape = current_->shape;
        if (name == "cNvPr" && shape.name.empty()) {
            shape.name = std::string(ooxml::attr(e, "name").value_or(""));
        } else if (name == "ph") {
            shape.placeholder = std::string(ooxml::attr(e, "type").value_or("obj"));
            shape.ph_idx = ooxml::attr(e, "idx").transform([](std::string_view v) { return std::string(v); });
        } else if (name == "blip" && !shape.embed) {
            shape.embed = ooxml::attr(e, "embed").transform([](std::string_view v) { return std::string(v); });
        } else if (name == "tbl") {
            current_->is_table = true;
        } else if (name == "br" && current_->in_paragraph) {
            current_->paragraph.push_back('\n');
        } else if (name == "p") {
            current_->in_paragraph = true;
            current_->paragraph.clear();
            current_->style = ParaStyle{};
            current_->style_from_run = false;
            return Tag::Paragraph;
        }
        return Tag::Other;
    }

    void geometry(const pugi::xml_node& e, std::string_view name) {
        const bool offset = name.ends_with("ff");
        const auto a = num(e, offset ? "x" : "cx");
        const auto b = num(e, offset ? "y" : "cy");
        const bool own = name == "off" || name == "ext";
        Rect* target = nullptr;
        if (current_ && own) target = &current_->shape.rect.emplace(current_->shape.rect.value_or(Rect{}));
        else if (!current_ && !frames_.empty()) target = own ? &frames_.back().off : &frames_.back().child;
        if (target == nullptr) return;
        (offset ? target->x : target->w) = a.value_or(0.0);
        (offset ? target->y : target->h) = b.value_or(0.0);
    }

    // The paragraph's style comes from its first run, else its end properties.
    void run_props(const pugi::xml_node& e, bool run) {
        if (!current_ || !current_->in_paragraph || current_->style_from_run) return;
        const auto sz = num(e, "sz");
        ParaStyle style;
        if (sz && *sz / 100.0 > 0.0) style.size = static_cast<float>(*sz / 100.0);
        const auto b = ooxml::attr(e, "b");
        style.bold = b == "1" || b == "true";
        current_->style = style;
        current_->style_from_run = run;
    }

    void close(Tag tag, bool in_cell) {
        if (tag == Tag::Group) frames_.pop_back();
        if (tag == Tag::Shape) finish_shape();
        if (!current_) return;
        Builder& b = *current_;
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
            b.row.push_back(join(b.cell, " "));
            b.cell.clear();
        } else if (tag == Tag::TableRow) {
            b.shape.paragraphs.push_back(join(b.row, " | "));
            b.shape.styles.push_back(b.row_style.value_or(ParaStyle{}));
            b.row_style.reset();
            b.row.clear();
        }
    }

    static std::string join(const std::vector<std::string>& parts, std::string_view sep) {
        std::string out;
        for (std::size_t i = 0; i < parts.size(); ++i) out += (i ? std::string(sep) : "") + parts[i];
        return out;
    }

    void finish_shape() {
        Builder b = std::move(*current_);
        current_.reset();
        ParsedShape shape = std::move(b.shape);
        if (shape.rect)
            for (auto f = frames_.rbegin(); f != frames_.rend(); ++f) shape.rect = f->apply(*shape.rect);
        const bool text = shape.placeholder || !std::ranges::all_of(shape.paragraphs, blank);
        if (b.element == "sp" && text) shape.kind = ShapeKind::Text;
        else if (b.element == "pic") shape.kind = ShapeKind::Picture;
        else if (b.element == "graphicFrame" && b.is_table) shape.kind = ShapeKind::Table;
        shapes.push_back(std::move(shape));
    }
};

XmlResult<std::vector<ParsedShape>> parse_shapes(std::string_view xml) {
    auto doc = ooxml::xml_reader(xml);
    if (!doc) return std::unexpected(std::move(doc.error()));
    ShapeParser parser;
    try {
        parser.walk(**doc, Tag::Other, 0);
    } catch (std::string& error) {
        return std::unexpected(std::move(error));
    }
    return std::move(parser.shapes);
}

using Presentation = std::pair<std::optional<PageSize>, std::vector<std::string>>;

// Slide size and the slide relationship ids in presentation order.
XmlResult<Presentation> parse_presentation(std::string_view xml) {
    Presentation out;
    auto r = ooxml::each_element(xml, [&](const pugi::xml_node& e) -> XmlResult<void> {
        const auto name = ooxml::local_name(e);
        if (name == "sldSz") {
            auto cx = ooxml::num_attr(e, "cx");
            if (!cx) return std::unexpected(std::move(cx.error()));
            auto cy = ooxml::num_attr(e, "cy");
            if (!cy) return std::unexpected(std::move(cy.error()));
            if (!*cx || !*cy) return std::unexpected(std::string("p:sldSz lacks cx or cy"));
            if (**cx <= 0.0 || **cy <= 0.0) return std::unexpected(std::format("slide size {} x {} EMU is not positive", **cx, **cy));
            out.first = PageSize{pt(**cx), pt(**cy)};
        } else if (name == "sldId") {
            // The relationship id is the prefixed `r:id`; the bare `id` is a number.
            auto rid = ooxml::find_attr(e, [](const pugi::xml_attribute& a) { return !ooxml::prefix(a).empty() && ooxml::local_name(a) == "id"; });
            if (!rid) return std::unexpected(std::string("p:sldId lacks r:id"));
            out.second.emplace_back(*rid);
        }
        return {};
    });
    if (!r) return std::unexpected(std::move(r.error()));
    return out;
}

// Placeholder geometry of a slide layout or master.
struct Placeholder {
    std::string kind;
    std::optional<std::string> idx;
    std::optional<Rect> rect;
};
struct Template {
    std::vector<Placeholder> placeholders;
    std::optional<std::string> parent;
};
using Templates = std::map<std::string, Template, std::less<>>;

const Rel* find_rel(const std::vector<Rel>& rels, std::string_view kind_suffix) {
    auto it = std::ranges::find_if(rels, [&](const Rel& r) { return r.kind.ends_with(kind_suffix); });
    return it == rels.end() ? nullptr : &*it;
}

// Throws the error of a failed package read.
template <typename T>
T take(Result<T> r) {
    if (!r) throw std::move(r.error());
    return std::move(*r);
}

// Parses a layout or master part (and a layout's master) into `templates`.
void load_template(Package& pkg, Templates& templates, const std::string& part) {
    if (templates.contains(part)) return;
    Template t;
    if (auto parsed = take(pkg.parsed<std::vector<ParsedShape>>(part, parse_shapes)))
        for (auto& s : *parsed)
            if (s.placeholder) t.placeholders.push_back({std::move(*s.placeholder), std::move(s.ph_idx), s.rect});
    const auto rels = take(pkg.rels(part));
    if (const Rel* r = find_rel(rels, "/slideMaster")) t.parent = r->target;
    const auto parent = t.parent;
    // Inserted before the parent is loaded so a cycle of relationships ends.
    templates.emplace(part, std::move(t));
    if (parent) load_template(pkg, templates, *parent);
}

// Placeholder types that inherit from the same master placeholder.
std::string_view placeholder_family(std::string_view kind) {
    if (kind == "ctrTitle") return "title";
    if (kind == "subTitle" || kind == "obj") return "body";
    return kind;
}

// Geometry of a placeholder from the layout (matched by index, then type) or
// its master (matched by type).
std::optional<Rect> inherited_rect(const Templates& templates, const std::string* part, std::string_view kind,
                                   std::optional<std::string> idx) {
    const auto family = placeholder_family(kind);
    for (; part != nullptr; idx.reset()) {
        const auto t = templates.find(*part);
        if (t == templates.end()) return std::nullopt;
        const auto& ps = t->second.placeholders;
        auto it = idx ? std::ranges::find(ps, idx, &Placeholder::idx) : ps.end();
        if (it == ps.end()) it = std::ranges::find_if(ps, [&](const Placeholder& p) { return placeholder_family(p.kind) == family; });
        if (it != ps.end() && it->rect) return it->rect;
        part = t->second.parent ? &*t->second.parent : nullptr;
    }
    return std::nullopt;
}

// Non empty paragraphs joined with newlines, none when there are none.
std::optional<std::string> joined_text(const std::vector<std::string>& paragraphs) {
    std::optional<std::string> out;
    for (const std::string& p : paragraphs)
        if (!blank(p)) out = out ? *out + "\n" + p : p;
    return out;
}

// Reads one slide part with its pictures and notes.
Slide read_slide(Package& pkg, Templates& templates, std::map<std::string, std::vector<std::uint8_t>, std::less<>>& media,
                 std::size_t index, const std::string& part) {
    auto parsed = take(pkg.parsed<std::vector<ParsedShape>>(part, parse_shapes));
    if (!parsed) throw pkg.invalid(std::format("slide part {} is missing", part));
    const auto rels = take(pkg.rels(part));
    const Rel* layout_rel = find_rel(rels, "/slideLayout");
    const std::string* layout = layout_rel ? &layout_rel->target : nullptr;
    if (layout) load_template(pkg, templates, *layout);

    Slide slide;
    slide.index = index;
    for (auto& p : *parsed) {
        std::optional<Rect> rect = p.rect;
        if (!rect && p.placeholder) rect = inherited_rect(templates, layout, *p.placeholder, p.ph_idx);
        std::optional<std::string> image;
        if (const auto it = p.embed ? std::ranges::find(rels, *p.embed, &Rel::id) : rels.end(); it != rels.end()) image = it->target;
        if (image && !media.contains(*image))
            if (auto bytes = take(pkg.read(*image))) media.emplace(*image, std::move(*bytes));
        const Rect r = rect.value_or(Rect{});
        slide.shapes.push_back(Shape{std::move(p.name), p.kind, std::move(p.placeholder), pt(r.x), pt(r.y), pt(r.w), pt(r.h),
                                     std::move(p.paragraphs), std::move(image), std::move(p.styles)});
    }

    const auto& shapes = slide.shapes;
    const auto title = std::ranges::find_if(shapes, [](const Shape& s) { return is_title(s.placeholder); });
    if (title != shapes.end()) slide.title = joined_text(title->paragraphs);
    for (auto s = shapes.begin(); s != shapes.end(); ++s) {
        if (s == title || (s->kind != ShapeKind::Text && s->kind != ShapeKind::Table) || s->placeholder == "sldNum") continue;
        std::ranges::copy_if(s->paragraphs, std::back_inserter(slide.body), [](const std::string& p) { return !blank(p); });
    }

    if (const Rel* notes = find_rel(rels, "/notesSlide")) {
        if (auto np = take(pkg.parsed<std::vector<ParsedShape>>(notes->target, parse_shapes))) {
            std::vector<std::string> paragraphs;
            for (const auto& s : *np)
                if (s.placeholder == "body") paragraphs.insert(paragraphs.end(), s.paragraphs.begin(), s.paragraphs.end());
            slide.notes = joined_text(paragraphs);
        }
    }
    return slide;
}

// A box in pixels: x, y, width, height.
struct Box {
    float x, y, w, h;
};

// The box a shape is drawn in, in points. Placeholders whose geometry couldn't
// be resolved get the usual title or body area.
std::optional<Box> shape_box(const Shape& shape, bool title, PageSize slide) {
    if (shape.width > 0.0F && shape.height > 0.0F) return Box{shape.x, shape.y, shape.width, shape.height};
    if (!shape.placeholder || shape.paragraphs.empty()) return std::nullopt;
    const float w = slide.width, h = slide.height;
    return title ? Box{w * 0.05F, h * 0.04F, w * 0.9F, h * 0.16F} : Box{w * 0.05F, h * 0.24F, w * 0.9F, h * 0.7F};
}

// Draws a shape's paragraphs wrapped to its box, top aligned.
void draw_paragraphs(Canvas& canvas, const Fonts& fonts, const RenderOpts& opts, const Shape& shape, bool title, Box box, float scale) {
    const float left = box.x + INSET_X * scale;
    const float max_width = std::max(box.w - 2.0F * INSET_X * scale, 1.0F);
    const auto bottom = static_cast<float>(canvas.height());
    float top = box.y + INSET_Y * scale;
    for (std::size_t i = 0; i < shape.paragraphs.size(); ++i) {
        const ParaStyle style = i < shape.styles.size() ? shape.styles[i] : ParaStyle{};
        const float size = style.size.value_or(opts.typography.slide) * scale;
        const bool bold = style.bold || title;
        for (std::string_view line : fonts.wrap(shape.paragraphs[i], size, bold, max_width)) {
            if (top >= bottom) return;
            canvas.draw_text(fonts, opts.text(size).with_bold(bold), left, top, line);
            top += fonts.line_height(size);
        }
    }
}

} // namespace

json::Value Shape::to_json() const {
    static constexpr std::string_view KINDS[] = {"text", "picture", "table", "other"};
    return json::Object{
        {"name", name},
        {"kind", KINDS[static_cast<std::size_t>(kind)]},
        {"placeholder", opt_json(placeholder)},
        {"x", static_cast<double>(x)},
        {"y", static_cast<double>(y)},
        {"width", static_cast<double>(width)},
        {"height", static_cast<double>(height)},
        {"paragraphs", strings_json(paragraphs)},
        {"image", opt_json(image)},
    };
}

json::Value Slide::to_json() const {
    json::Array out;
    for (const auto& s : shapes) out.push_back(s.to_json());
    return json::Object{
        {"index", static_cast<std::uint64_t>(index)},
        {"title", opt_json(title)},
        {"body", strings_json(body)},
        {"notes", opt_json(notes)},
        {"shapes", std::move(out)},
    };
}

Result<std::unique_ptr<PptxDoc>> PptxDoc::parse(std::span<const std::uint8_t> bytes) {
    try {
        auto pkg = take(Package::open(bytes, Format::Pptx));
        auto presentation = take(pkg.parsed<Presentation>(PRESENTATION_PART, parse_presentation));
        if (!presentation) throw pkg.invalid(std::format("{} is missing", PRESENTATION_PART));
        const auto& [size, order] = *presentation;
        const auto rels = take(pkg.rels(PRESENTATION_PART));
        Templates templates;
        std::unique_ptr<PptxDoc> doc(new PptxDoc());
        for (std::size_t index = 0; index < order.size(); ++index) {
            const auto rel = std::ranges::find_if(rels, [&](const Rel& r) { return r.id == order[index] && r.kind.ends_with("/slide"); });
            if (rel == rels.end()) throw pkg.invalid(std::format("slide relationship {} is missing", order[index]));
            doc->slides_.push_back(read_slide(pkg, templates, doc->media_, index, rel->target));
        }
        doc->size_ = size.value_or(DEFAULT_SLIDE_SIZE);
        return doc;
    } catch (const DocsError& e) {
        return std::unexpected(e);
    } catch (const std::exception&) {
        return std::unexpected(DocsError::invalid(Format::Pptx, "malformed document part"));
    }
}

std::string PptxDoc::text() const {
    std::string out;
    for (const auto& slide : slides_) {
        if (!out.empty()) out.push_back('\n');
        out += std::format("Slide {}\n", slide.index + 1);
        if (slide.title) out += *slide.title + "\n";
        for (const auto& line : slide.body) out += line + "\n";
        if (slide.notes) out += std::format("Notes: {}\n", *slide.notes);
    }
    return out;
}

Result<PageSize> PptxDoc::page_size(std::size_t index) const {
    if (index >= slides_.size()) return std::unexpected(DocsError::page_range(index, slides_.size()));
    return size_;
}

std::optional<Result<json::Value>> PptxDoc::query(const DataQuery& query) const {
    if (const auto* text = std::get_if<query::Text>(&query.v)) {
        if (!text->page) return Result<json::Value>(json::Value(this->text()));
        if (*text->page >= slides_.size()) return Result<json::Value>(std::unexpected(DocsError::page_range(*text->page, slides_.size())));
        return Result<json::Value>(slides_[*text->page].to_json());
    }
    if (!std::holds_alternative<query::Slides>(query.v)) return std::nullopt;
    json::Array out;
    for (const auto& s : slides_) out.push_back(s.to_json());
    return Result<json::Value>(json::Value(std::move(out)));
}

Result<Rgba> PptxDoc::render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const {
    if (index >= slides_.size()) return std::unexpected(DocsError::page_range(index, slides_.size()));
    const auto [width, height] = size_.pixels(scale);
    Canvas canvas(width, height, opts.palette.page);
    for (const auto& shape : slides_[index].shapes) {
        const bool title = is_title(shape.placeholder);
        const auto box = shape_box(shape, title, size_);
        if (!box) continue;
        const Box px{box->x * scale, box->y * scale, box->w * scale, box->h * scale};
        if (shape.kind == ShapeKind::Picture) {
            // The picture, or a rule coloured box when it can't be decoded.
            std::optional<Rgba> decoded;
            if (const auto it = shape.image ? media_.find(*shape.image) : media_.end(); it != media_.end())
                if (auto format = sniff(it->second); format && is_image(*format))
                    if (auto img = images::open(*format, it->second))
                        if (auto page = (*img)->render_page(0, 1.0F, Fonts::none())) decoded = std::move(*page);
            if (decoded) canvas.blit(*decoded, px.x, px.y, px.w, px.h);
            else canvas.fill_rect(px.x, px.y, px.w, px.h, opts.palette.rule);
        } else if (shape.kind == ShapeKind::Table) {
            canvas.stroke_rect(px.x, px.y, px.w, px.h, scale, opts.palette.grid);
        }
        draw_paragraphs(canvas, fonts, opts, shape, title, px, scale);
    }
    return std::move(canvas).into_rgba();
}

} // namespace loa::surfaces::docs
