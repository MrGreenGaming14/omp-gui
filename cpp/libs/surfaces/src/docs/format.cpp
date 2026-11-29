#include "loa/surfaces/docs/format.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include "loa/surfaces/docs/docx.hpp"
#include "loa/surfaces/docs/images.hpp"
#include "loa/surfaces/docs/pdf.hpp"
#include "loa/surfaces/docs/pptx.hpp"
#include "loa/surfaces/docs/xlsx.hpp"

namespace loa::surfaces::docs {

namespace {

namespace cs = loa::contracts::surface;

bool ieq(std::string_view a, std::string_view b) {
    const auto lower = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
    return std::ranges::equal(a, b, [&](char x, char y) { return lower(x) == lower(y); });
}

std::string_view text(std::span<const std::uint8_t> bytes) { return {reinterpret_cast<const char*>(bytes.data()), bytes.size()}; }

// The opener of a document type with `parse(bytes)`.
template <typename Doc>
Result<std::unique_ptr<Paged>> parse(Format, std::span<const std::uint8_t> bytes) {
    return Doc::parse(bytes).transform([](auto doc) { return std::unique_ptr<Paged>(std::move(doc)); });
}

constexpr std::string_view PDF_EXTS[] = {"pdf"};
constexpr std::string_view XLSX_EXTS[] = {"xlsx", "xlsm"};
constexpr std::string_view DOCX_EXTS[] = {"docx"};
constexpr std::string_view PPTX_EXTS[] = {"pptx"};
constexpr std::string_view PNG_EXTS[] = {"png"};
constexpr std::string_view JPEG_EXTS[] = {"jpg", "jpeg"};
constexpr std::string_view GIF_EXTS[] = {"gif"};
constexpr std::string_view WEBP_EXTS[] = {"webp"};
constexpr std::string_view BMP_EXTS[] = {"bmp"};

const DocFormat FORMATS[] = {
    {Format::Pdf, "PDF", "application/pdf", PDF_EXTS, "%PDF-", {}, parse<PdfDoc>},
    {Format::Xlsx, "XLSX", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", XLSX_EXTS, {}, "xl/workbook.xml",
     parse<XlsxDoc>},
    {Format::Docx, "DOCX", "application/vnd.openxmlformats-officedocument.wordprocessingml.document", DOCX_EXTS, {},
     "word/document.xml", parse<DocxDoc>},
    {Format::Pptx, "PPTX", "application/vnd.openxmlformats-officedocument.presentationml.presentation", PPTX_EXTS, {},
     "ppt/presentation.xml", parse<PptxDoc>},
    {Format::Png, "PNG", "image/png", PNG_EXTS, {}, {}, images::open},
    {Format::Jpeg, "JPEG", "image/jpeg", JPEG_EXTS, {}, {}, images::open},
    {Format::Gif, "GIF", "image/gif", GIF_EXTS, {}, {}, images::open},
    {Format::Webp, "WebP", "image/webp", WEBP_EXTS, {}, {}, images::open},
    {Format::Bmp, "BMP", "image/bmp", BMP_EXTS, {}, {}, images::open},
};

// The `image` crate's `guess_format`, for the formats the docs server opens.
std::optional<Format> guess_image(std::string_view s) {
    if (s.starts_with("\x89PNG\r\n\x1a\n")) return Format::Png;
    if (s.starts_with("\xff\xd8\xff")) return Format::Jpeg;
    if (s.starts_with("GIF89a") || s.starts_with("GIF87a")) return Format::Gif;
    if (s.starts_with("RIFF") && s.size() >= 12 && s.substr(8).starts_with("WEBP")) return Format::Webp;
    if (s.starts_with("BM")) return Format::Bmp;
    return std::nullopt;
}

} // namespace

DocsError DocsError::surface(cs::SurfaceError error) {
    DocsError e{Kind::Surface, error.message()};
    e.surface_ = std::move(error);
    return e;
}

std::string DocsError::message() const {
    switch (kind_) {
    case Kind::Io: return std::format("reading {}: {}", text_, source_);
    case Kind::Invalid: return std::format("invalid {} file: {}", to_string(*format_), text_);
    case Kind::PageRange: return std::format("page {} is out of range, the document has {}", index_, count_);
    case Kind::Unsupported: return std::format("unsupported file type `{}`", text_);
    default: return text_;
    }
}

cs::SurfaceError DocsError::to_surface_error() const { return surface_ ? *surface_ : cs::SurfaceError::backend(message()); }

std::span<const DocFormat> formats() { return FORMATS; }

std::optional<Format> from_mime(std::string_view m) {
    for (const auto& f : FORMATS)
        if (ieq(f.mime, m)) return f.format;
    return std::nullopt;
}

std::optional<Format> from_extension(std::string_view ext) {
    for (const auto& f : FORMATS)
        if (std::ranges::any_of(f.exts, [&](std::string_view e) { return ieq(e, ext); })) return f.format;
    return std::nullopt;
}

std::optional<Format> detect(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
    // Rust `Path::extension`: none for dotfiles like `.pdf` and for names ending in a dot.
    const std::string ext = path.extension().string();
    if (ext.size() > 1)
        if (auto f = from_extension(std::string_view(ext).substr(1))) return f;
    return sniff(bytes);
}

std::optional<Format> sniff(std::span<const std::uint8_t> bytes) {
    const std::string_view s = text(bytes);
    for (const auto& f : FORMATS) {
        if (!f.magic.empty() && s.starts_with(f.magic)) return f.format;
        if (!f.zip_part.empty() && s.starts_with(std::string_view("PK\x03\x04", 4)) && s.find(f.zip_part) != std::string_view::npos)
            return f.format;
    }
    return guess_image(s);
}

std::pair<std::uint32_t, std::uint32_t> PageSize::pixels(float scale) const {
    // Rust `as u32` saturates and maps NaN to 0.
    const auto px = [scale](float v) {
        const float r = std::round(v * scale);
        const std::uint32_t n = r >= 4294967295.0F ? UINT32_MAX : r > 0 ? static_cast<std::uint32_t>(r) : 0;
        return std::max<std::uint32_t>(n, 1);
    };
    return {px(width), px(height)};
}

json::Value PageSize::to_json() const {
    return json::Object{{"width", static_cast<double>(width)}, {"height", static_cast<double>(height)}};
}

std::string_view DataQuery::what() const {
    constexpr std::string_view names[] = {"info", "page text", "sheets", "cells", "outline", "slides"};
    return names[v.index()];
}

json::Value DataQuery::to_json() const {
    static constexpr std::string_view KINDS[] = {"info", "text", "sheets", "cells", "outline", "slides"};
    json::Object out{{"kind", KINDS[v.index()]}};
    if (const auto* t = std::get_if<query::Text>(&v))
        out.emplace_back("page", t->page ? json::Value(static_cast<std::uint64_t>(*t->page)) : json::Value(nullptr));
    if (const auto* c = std::get_if<query::Cells>(&v)) {
        out.emplace_back("sheet", c->sheet ? json::Value(*c->sheet) : json::Value(nullptr));
        out.emplace_back("range", c->range);
    }
    return out;
}

std::expected<DataQuery, loa::Error> DataQuery::from_json(const json::Value& value) {
    const auto fail = [](std::string m) { return std::unexpected(loa::Error(loa::ErrorCode::parse, std::move(m))); };
    if (!value.is_object()) return fail("invalid type: expected internally tagged enum DataQuery");
    const auto* kind = value.find("kind");
    if (kind == nullptr) return fail("missing field `kind`");
    const auto* k = kind->as_string();
    if (k == nullptr) return fail("invalid type: expected variant identifier");
    if (*k == "info") return DataQuery{query::Info{}};
    if (*k == "sheets") return DataQuery{query::Sheets{}};
    if (*k == "outline") return DataQuery{query::Outline{}};
    if (*k == "slides") return DataQuery{query::Slides{}};
    if (*k == "text") {
        query::Text t;
        if (const auto* page = value.find("page"); page != nullptr && !page->is_null()) {
            auto n = page->as_u64();
            if (!n) return fail("invalid type: expected usize for `page`");
            t.page = static_cast<std::size_t>(*n);
        }
        return DataQuery{t};
    }
    if (*k != "cells")
        return fail(std::format("unknown variant `{}`, expected one of `info`, `text`, `sheets`, `cells`, `outline`, `slides`", *k));
    query::Cells c;
    if (const auto* sheet = value.find("sheet"); sheet != nullptr && !sheet->is_null()) {
        const auto* s = sheet->as_string();
        if (s == nullptr) return fail("invalid type: expected a string for `sheet`");
        c.sheet = *s;
    }
    const auto* range = value.find("range");
    if (range == nullptr) return fail("missing field `range`");
    const auto* r = range->as_string();
    if (r == nullptr) return fail("invalid type: expected a string for `range`");
    c.range = *r;
    return DataQuery{c};
}

} // namespace loa::surfaces::docs
