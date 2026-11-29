#include "loa/surfaces/docs.hpp"

#include <QBuffer>
#include <QByteArray>
#include <QImage>
#include <QPdfDocument>
#include <QPdfSelection>

#include <gif_lib.h>
#include <webp/decode.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <thread>

#include "loa/runtime/asio/offload.hpp"
#include "ooxml.hpp"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb/stb_truetype.h>
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#include <stb/stb_image.h>

namespace loa::surfaces::docs {

using detail::Canvas;
using detail::page_range;

namespace {

bool ieq(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char x, char y) { return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y)); });
}

constexpr std::string_view PDF_EXTS[] = {"pdf"}, XLSX_EXTS[] = {"xlsx", "xlsm"}, DOCX_EXTS[] = {"docx"}, PPTX_EXTS[] = {"pptx"},
                           PNG_EXTS[] = {"png"}, JPEG_EXTS[] = {"jpg", "jpeg"}, GIF_EXTS[] = {"gif"}, WEBP_EXTS[] = {"webp"}, BMP_EXTS[] = {"bmp"};
constexpr DocFormat FORMATS[] = {
    {Format::Pdf, "PDF", "application/pdf", PDF_EXTS},
    {Format::Xlsx, "XLSX", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet", XLSX_EXTS},
    {Format::Docx, "DOCX", "application/vnd.openxmlformats-officedocument.wordprocessingml.document", DOCX_EXTS},
    {Format::Pptx, "PPTX", "application/vnd.openxmlformats-officedocument.presentationml.presentation", PPTX_EXTS},
    {Format::Png, "PNG", "image/png", PNG_EXTS},
    {Format::Jpeg, "JPEG", "image/jpeg", JPEG_EXTS},
    {Format::Gif, "GIF", "image/gif", GIF_EXTS},
    {Format::Webp, "WebP", "image/webp", WEBP_EXTS},
    {Format::Bmp, "BMP", "image/bmp", BMP_EXTS},
};
const DocFormat& spec(Format f) { return FORMATS[std::size_t(f)]; }

// ---- fonts --------------------------------------------------------------------------------

constexpr std::string_view REGULAR_NAMES[] = {"DejaVuSans.ttf", "LiberationSans-Regular.ttf", "NotoSans-Regular.ttf", "FreeSans.ttf",
                                              "Ubuntu-R.ttf", "Arial.ttf", "arial.ttf", "SFNS.ttf", "segoeui.ttf"};
constexpr std::string_view BOLD_NAMES[] = {"DejaVuSans-Bold.ttf", "LiberationSans-Bold.ttf", "NotoSans-Bold.ttf", "FreeSansBold.ttf",
                                           "Ubuntu-B.ttf", "Arial Bold.ttf", "arialbd.ttf", "segoeuib.ttf"};
constexpr std::string_view FONT_DIRS[] = {"/usr/share/fonts", "/usr/local/share/fonts", "/System/Library/Fonts", "/Library/Fonts", "C:\\Windows\\Fonts"};
constexpr float BOX_ADVANCE = 0.6F; // em width of a glyph box without fonts

char32_t next_char(std::string_view s, std::size_t& i) {
    const auto b = static_cast<unsigned char>(s[i]);
    const std::size_t len = b >= 0xf0 ? 4 : b >= 0xe0 ? 3 : b >= 0xc0 ? 2 : 1;
    if ((b >= 0x80 && b < 0xc0) || i + len > s.size()) {
        i = b >= 0x80 && b < 0xc0 ? i + 1 : s.size();
        return 0xfffd;
    }
    char32_t c = len == 4 ? b & 0x07 : len == 3 ? b & 0x0f : len == 2 ? b & 0x1f : b;
    for (std::size_t k = 1; k < len; ++k) c = (c << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3f);
    i += len;
    return c;
}

bool is_space(char32_t c) { return c == ' ' || (c >= 0x09 && c <= 0x0d) || c == 0xa0 || (c >= 0x2000 && c <= 0x200a) || c == 0x3000; }

std::string_view trim_end(std::string_view s) { return s.substr(0, s.find_last_not_of(" \t\r\n\v\f") + 1); }

} // namespace

class Font {
  public:
    static std::shared_ptr<const Font> load(const std::filesystem::path& path) {
        std::ifstream in(path, std::ios::binary);
        std::vector<unsigned char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (data.empty()) return nullptr;
        auto font = std::shared_ptr<Font>(new Font(std::move(data)));
        const int offset = stbtt_GetFontOffsetForIndex(font->data_.data(), 0);
        if (offset < 0 || !stbtt_InitFont(&font->info, font->data_.data(), offset)) return nullptr;
        return font;
    }
    // Calls `f(char, glyph, caret, advance)` per character; returns the width.
    template <typename F>
    float glyphs(float size, std::string_view text, F&& f) const {
        const float scale = stbtt_ScaleForPixelHeight(&info, size);
        float caret = 0;
        int last = -1;
        for (std::size_t i = 0; i < text.size();) {
            const char32_t c = next_char(text, i);
            const int id = stbtt_FindGlyphIndex(&info, int(c));
            if (last >= 0) caret += float(stbtt_GetGlyphKernAdvance(&info, last, id)) * scale;
            int advance = 0, bearing = 0;
            stbtt_GetGlyphHMetrics(&info, id, &advance, &bearing);
            f(c, id, caret, float(advance) * scale);
            caret += float(advance) * scale;
            last = id;
        }
        return caret;
    }
    stbtt_fontinfo info{};

  private:
    explicit Font(std::vector<unsigned char> data) : data_(std::move(data)) {}
    std::vector<unsigned char> data_;
};

Fonts Fonts::system() {
    std::vector<std::filesystem::path> files;
    for (auto dir : FONT_DIRS) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (it.depth() > 4) it.disable_recursion_pending();
            const auto ext = it->path().extension().string();
            if (ieq(ext, ".ttf") || ieq(ext, ".otf")) files.push_back(it->path());
        }
    }
    std::ranges::sort(files);
    const auto find = [&](std::span<const std::string_view> names) -> std::shared_ptr<const Font> {
        for (auto name : names)
            for (const auto& f : files)
                if (f.filename() == name)
                    if (auto font = Font::load(f)) return font;
        return nullptr;
    };
    Fonts fonts;
    fonts.regular_ = find(REGULAR_NAMES);
    for (const auto& f : files)
        if (!fonts.regular_) fonts.regular_ = Font::load(f);
    fonts.bold_ = find(BOLD_NAMES);
    return fonts;
}

float Fonts::text_width(std::string_view text, float size, bool bold) const {
    if (const Font* font = pick(bold)) return font->glyphs(size, text, [](auto...) {});
    std::size_t n = 0;
    for (std::size_t i = 0; i < text.size(); ++n) next_char(text, i);
    return float(n) * size * BOX_ADVANCE;
}

std::vector<std::string_view> Fonts::wrap(std::string_view text, float size, bool bold, float max_width) const {
    std::vector<std::string_view> lines;
    for (std::size_t from = 0;;) {
        const std::size_t nl = text.find('\n', from);
        const std::string_view para = text.substr(from, nl == std::string_view::npos ? nl : nl - from);
        std::size_t start = 0, end = 0;
        for (std::size_t offset = 0; offset < para.size();) {
            const std::size_t index = offset;
            const std::string_view rest = para.substr(offset);
            const std::size_t lead = std::min(rest.find_first_not_of(' '), rest.size());
            offset += std::min(rest.find(' ', lead), rest.size());
            if (end > start && text_width(trim_end(para.substr(start, offset - start)), size, bold) > max_width) {
                lines.push_back(trim_end(para.substr(start, end - start)));
                start = index + lead;
            }
            end = offset;
        }
        lines.push_back(trim_end(para.substr(start)));
        if (nl == std::string_view::npos) return lines;
        from = nl + 1;
    }
}

// ---- canvas -------------------------------------------------------------------------------

namespace detail {

std::unexpected<Error> page_range(std::size_t index, std::size_t count) {
    return fail(Errc::invalid_argument, std::format("page {} is out of range, the document has {}", index, count));
}

void Canvas::blend(std::int64_t x, std::int64_t y, Color color, float coverage) {
    if (x < 0 || y < 0 || x >= std::int64_t{image_.width} || y >= std::int64_t{image_.height}) return;
    const float alpha = std::clamp(coverage, 0.0F, 1.0F) * float(color.rgba[3]) / 255.0F;
    if (!(alpha > 0.0F)) return;
    std::uint8_t* px = image_.data.data() + (std::size_t(y) * image_.width + std::size_t(x)) * 4;
    for (int k = 0; k < 3; ++k) px[k] = std::uint8_t(std::round(float(px[k]) + (float(color.rgba[k]) - float(px[k])) * alpha));
    px[3] = std::uint8_t(std::round((alpha + float(px[3]) / 255.0F * (1.0F - alpha)) * 255.0F));
}

namespace {
std::pair<std::int64_t, std::int64_t> span(float start, float len, std::uint32_t limit) {
    return {std::int64_t(std::max(std::round(start), 0.0F)), std::min(std::int64_t(std::round(start + len)), std::int64_t{limit})};
}
} // namespace

void Canvas::fill_rect(float x, float y, float w, float h, Color color) {
    const auto [x0, x1] = span(x, w, image_.width);
    const auto [y0, y1] = span(y, h, image_.height);
    for (auto py = y0; py < y1; ++py)
        for (auto px = x0; px < x1; ++px) blend(px, py, color, 1.0F);
}

void Canvas::stroke_rect(float x, float y, float w, float h, float thickness, Color color) {
    const float t = std::max(thickness, 1.0F);
    fill_rect(x, y, w, t, color);
    fill_rect(x, y + h - t, w, t, color);
    fill_rect(x, y, t, h, color);
    fill_rect(x + w - t, y, t, h, color);
}

void Canvas::blit(const Rgba& image, float x, float y, float w, float h) { // nearest neighbour
    if (image.width == 0 || image.height == 0 || w <= 0.0F || h <= 0.0F) return;
    const auto [x0, x1] = span(x, w, image_.width);
    const auto [y0, y1] = span(y, h, image_.height);
    for (auto py = y0; py < y1; ++py) {
        const auto sy = std::min(std::uint32_t(std::max(0.0F, (float(py) + 0.5F - y) / h * float(image.height))), image.height - 1);
        for (auto px = x0; px < x1; ++px) {
            const auto sx = std::min(std::uint32_t(std::max(0.0F, (float(px) + 0.5F - x) / w * float(image.width))), image.width - 1);
            const std::uint8_t* s = image.data.data() + (std::size_t(sy) * image.width + sx) * 4;
            blend(px, py, Color{{s[0], s[1], s[2], 255}}, float(s[3]) / 255.0F);
        }
    }
}

float Canvas::draw_text(const Fonts& fonts, float size, bool bold, Color color, float x, float y, std::string_view text) {
    const auto box = [&](float left, float advance) {
        stroke_rect(left + 1.0F, y + size * 0.25F, std::max(advance - 2.0F, 1.0F), size * 0.7F, 1.0F, color);
    };
    const Font* font = fonts.pick(bold);
    if (!font) {
        std::size_t n = 0;
        for (std::size_t i = 0; i < text.size(); ++n)
            if (!is_space(next_char(text, i))) box(x + float(n) * size * BOX_ADVANCE, size * BOX_ADVANCE);
        return float(n) * size * BOX_ADVANCE;
    }
    const float scale = stbtt_ScaleForPixelHeight(&font->info, size);
    int ascent = 0, descent = 0, gap = 0;
    stbtt_GetFontVMetrics(&font->info, &ascent, &descent, &gap);
    const float baseline = y + float(ascent) * scale;
    return font->glyphs(size, text, [&](char32_t c, int id, float caret, float advance) {
        caret += x;
        if (id == 0 && !is_space(c)) return box(caret, advance);
        const float fx = std::floor(caret), fy = std::floor(baseline);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        stbtt_GetGlyphBitmapBoxSubpixel(&font->info, id, scale, scale, caret - fx, baseline - fy, &x0, &y0, &x1, &y1);
        const int w = x1 - x0, h = y1 - y0;
        if (w <= 0 || h <= 0) return;
        std::vector<unsigned char> bitmap(std::size_t(w) * std::size_t(h));
        stbtt_MakeGlyphBitmapSubpixel(&font->info, bitmap.data(), w, h, w, scale, scale, caret - fx, baseline - fy, id);
        for (int gy = 0; gy < h; ++gy)
            for (int gx = 0; gx < w; ++gx)
                if (const auto cov = bitmap[std::size_t(gy) * std::size_t(w) + std::size_t(gx)])
                    blend(std::int64_t(fx) + x0 + gx, std::int64_t(fy) + y0 + gy, color, float(cov) / 255.0F);
    });
}

// ---- images -------------------------------------------------------------------------------

namespace {

Result<Rgba> decode_gif(std::span<const std::uint8_t> bytes) {
    const auto read = [](GifFileType* gif, GifByteType* out, int len) {
        auto* rest = static_cast<std::span<const std::uint8_t>*>(gif->UserData);
        const std::size_t n = std::min(std::size_t(len), rest->size());
        std::memcpy(out, rest->data(), n);
        *rest = rest->subspan(n);
        return int(n);
    };
    int error = 0;
    GifFileType* gif = DGifOpen(&bytes, read, &error);
    if (!gif) return fail(Errc::parse, std::string("GIF: ") + GifErrorString(error));
    const std::unique_ptr<GifFileType, void (*)(GifFileType*)> close(gif, [](GifFileType* g) { DGifCloseFile(g, nullptr); });
    if (DGifSlurp(gif) != GIF_OK || gif->ImageCount < 1) return fail(Errc::parse, std::string("GIF: ") + GifErrorString(gif->Error));
    const SavedImage& frame = gif->SavedImages[0];
    const ColorMapObject* map = frame.ImageDesc.ColorMap ? frame.ImageDesc.ColorMap : gif->SColorMap;
    if (!map) return fail(Errc::parse, "GIF: no color map");
    GraphicsControlBlock gcb{};
    gcb.TransparentColor = NO_TRANSPARENT_COLOR;
    DGifSavedExtensionToGCB(gif, 0, &gcb);
    Rgba out = Rgba::make(std::uint32_t(std::max(gif->SWidth, 0)), std::uint32_t(std::max(gif->SHeight, 0)));
    const GifImageDesc& d = frame.ImageDesc;
    for (int y = 0; y < d.Height; ++y)
        for (int x = 0; x < d.Width; ++x) {
            const int index = frame.RasterBits[std::size_t(y) * std::size_t(d.Width) + std::size_t(x)];
            const int px = d.Left + x, py = d.Top + y;
            if (px < 0 || py < 0 || px >= gif->SWidth || py >= gif->SHeight || index == gcb.TransparentColor || index >= map->ColorCount) continue;
            const GifColorType c = map->Colors[index];
            std::uint8_t* p = out.data.data() + (std::size_t(py) * out.width + std::size_t(px)) * 4;
            p[0] = c.Red, p[1] = c.Green, p[2] = c.Blue, p[3] = 255;
        }
    return out;
}

template <typename Free>
Rgba adopt(std::uint8_t* data, int w, int h, Free free) {
    Rgba out{std::uint32_t(w), std::uint32_t(h), {data, data + std::size_t(w) * std::size_t(h) * 4}};
    free(data);
    return out;
}

// Separable triangle (bilinear) filter along one axis.
std::vector<float> sample(const std::vector<float>& src, std::uint32_t width, std::uint32_t height, std::uint32_t new_len, bool horizontal) {
    const std::uint32_t len = horizontal ? width : height, other = horizontal ? height : width, out_w = horizontal ? new_len : width;
    const float ratio = float(len) / float(new_len), support = std::max(ratio, 1.0F);
    std::vector<float> out(std::size_t(out_w) * (horizontal ? height : new_len) * 4), ws;
    const auto at = [horizontal](std::size_t k, std::size_t s, std::size_t w) { return (horizontal ? k * w + s : s * w + k) * 4; };
    for (std::uint32_t o = 0; o < new_len; ++o) {
        const float center = (float(o) + 0.5F) * ratio;
        const auto left = std::clamp<std::int64_t>(std::int64_t(std::floor(center - support)), 0, std::int64_t{len} - 1);
        const auto right = std::clamp<std::int64_t>(std::int64_t(std::ceil(center + support)), left + 1, len);
        ws.clear();
        float sum = 0;
        for (auto i = left; i < right; ++i) sum += ws.emplace_back(std::max(0.0F, 1.0F - std::abs((float(i) - (center - 0.5F)) / support)));
        for (std::uint32_t k = 0; k < other; ++k)
            for (int ch = 0; ch < 4; ++ch) {
                float acc = 0;
                for (std::size_t i = 0; i < ws.size(); ++i) acc += src[at(k, std::size_t(left) + i, width) + ch] * ws[i] / sum;
                out[at(k, o, out_w) + ch] = acc;
            }
    }
    return out;
}

Rgba resize(const Rgba& image, std::uint32_t width, std::uint32_t height) {
    Rgba out = Rgba::make(width, height);
    if (image.width == 0 || image.height == 0 || width == 0 || height == 0) return out;
    const auto tall = sample(std::vector<float>(image.data.begin(), image.data.end()), image.width, image.height, height, false);
    std::ranges::transform(sample(tall, image.width, height, width, true), out.data.begin(), [](float v) { return std::uint8_t(std::round(std::clamp(v, 0.0F, 255.0F))); });
    return out;
}

class ImageDoc final : public Paged {
  public:
    explicit ImageDoc(Rgba pixels) : pixels_(std::move(pixels)) {}
    std::size_t page_count() const override { return 1; }
    Result<PageSize> page_size(std::size_t index) const override {
        if (index != 0) return page_range(index, 1);
        return PageSize{float(pixels_.width), float(pixels_.height)};
    }
    Result<Rgba> render(std::size_t index, float scale, const Fonts&, const RenderOpts&) const override {
        return page_size(index).transform([&](PageSize size) {
            const auto [w, h] = size.pixels(scale);
            return w == pixels_.width && h == pixels_.height ? pixels_ : resize(pixels_, w, h);
        });
    }

  private:
    Rgba pixels_;
};

} // namespace

Result<Rgba> decode_image(std::span<const std::uint8_t> bytes) {
    switch (sniff(bytes).value_or(Format::Pdf)) {
    case Format::Png: return decode_png(bytes);
    case Format::Jpeg: return decode_jpeg(bytes);
    case Format::Gif: return decode_gif(bytes);
    case Format::Webp: {
        int w = 0, h = 0;
        if (std::uint8_t* data = WebPDecodeRGBA(bytes.data(), bytes.size(), &w, &h)) return adopt(data, w, h, WebPFree);
        return fail(Errc::parse, "invalid WebP data");
    }
    case Format::Bmp: {
        int w = 0, h = 0, channels = 0;
        if (bytes.size() > std::size_t(INT32_MAX)) return fail(Errc::invalid_argument, "BMP file too large");
        if (stbi_uc* data = stbi_load_from_memory(bytes.data(), int(bytes.size()), &w, &h, &channels, 4)) return adopt(data, w, h, stbi_image_free);
        return fail(Errc::parse, std::string("BMP: ") + stbi_failure_reason());
    }
    default: return fail(Errc::unsupported, "not an image");
    }
}

} // namespace detail

// ---- PDF ----------------------------------------------------------------------------------

namespace {

// Text of a page in reading order: QtPdf characters grouped into lines along the dominant writing
// direction, lines sorted top to bottom and left to right.
std::string pdf_text(QPdfDocument& doc, int page) {
    struct Segment {
        QString chars;
        std::string text;
        QRectF rect;
        double cx = 0, cy = 0, x0 = 0, size = 0;
    };
    const QString all = doc.getAllText(page).text();
    std::vector<Segment> segments(1);
    std::array<std::size_t, 4> votes{};
    std::optional<QPointF> last;
    for (int i = 0; i < all.size(); ++i) {
        const QChar c = all.at(i);
        if (c == QLatin1Char('\r') || c == QLatin1Char('\n')) {
            if (!segments.back().chars.isEmpty()) segments.emplace_back();
            continue;
        }
        segments.back().chars += c;
        const QRectF rect = c.isSpace() ? QRectF() : doc.getSelectionAtIndex(page, i, 1).boundingRectangle();
        if (rect.isEmpty()) continue;
        auto& seg = segments.back();
        seg.rect = seg.rect.isEmpty() ? rect : seg.rect.united(rect);
        if (last) {
            const QPointF d = rect.center() - *last;
            ++votes[std::abs(d.x()) >= std::abs(d.y()) ? (d.x() >= 0 ? 0 : 2) : (d.y() >= 0 ? 1 : 3)];
        }
        last = rect.center();
    }
    std::erase_if(segments, [](Segment& s) {
        s.text = s.chars.trimmed().toStdString();
        return s.text.empty();
    });
    constexpr std::array<std::pair<double, double>, 4> TURNS{{{0.0, 1.0}, {1.0, 0.0}, {0.0, -1.0}, {-1.0, 0.0}}};
    const auto [sin, cos] = TURNS[std::size_t(std::ranges::max_element(votes) - votes.begin())];
    for (auto& s : segments) {
        const auto rot = [&](QPointF p) { return std::pair{p.x() * cos + p.y() * sin, p.y() * cos - p.x() * sin}; };
        std::tie(s.cx, s.cy) = rot(s.rect.center());
        const auto a = rot(s.rect.topLeft()), b = rot(s.rect.bottomRight());
        s.x0 = std::min(a.first, b.first);
        s.size = std::abs(a.second - b.second);
    }
    std::ranges::stable_sort(segments, [](const Segment& a, const Segment& b) { return a.cy != b.cy ? a.cy < b.cy : a.x0 < b.x0; });
    std::string out;
    for (std::size_t start = 0, end = 0; start < segments.size(); start = end) {
        double line = segments[start].size;
        for (end = start + 1; end < segments.size() && segments[end].cy - segments[start].cy <= 0.4 * std::max(line, segments[end].size); ++end)
            line = std::max(line, segments[end].size);
        std::stable_sort(segments.begin() + std::ptrdiff_t(start), segments.begin() + std::ptrdiff_t(end), [](auto& a, auto& b) { return a.x0 < b.x0; });
        if (!out.empty()) out.push_back('\n');
        for (std::size_t i = start; i < end; ++i) out += (i > start ? " " : "") + segments[i].text;
    }
    return out;
}

class PdfDoc final : public Paged {
  public:
    static Result<std::unique_ptr<Paged>> parse(std::span<const std::uint8_t> bytes) {
        const std::string_view head(reinterpret_cast<const char*>(bytes.data()), std::min<std::size_t>(bytes.size(), 1024));
        if (head.find("%PDF-") == std::string_view::npos) return fail(Errc::parse, "not a readable PDF document");
        std::unique_ptr<PdfDoc> doc(new PdfDoc());
        doc->bytes_ = QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size()));
        doc->buffer_.setBuffer(&doc->bytes_);
        doc->buffer_.open(QIODevice::ReadOnly);
        doc->doc_.load(&doc->buffer_);
        const auto error = doc->doc_.error();
        if (error == QPdfDocument::Error::IncorrectPassword || error == QPdfDocument::Error::UnsupportedSecurityScheme)
            return fail(Errc::unsupported, "cannot decrypt the PDF (password required)");
        if (error != QPdfDocument::Error::None || doc->doc_.status() != QPdfDocument::Status::Ready) return fail(Errc::parse, "not a readable PDF document");
        doc->texts_.resize(std::size_t(std::max(doc->doc_.pageCount(), 0)));
        return std::unique_ptr<Paged>(std::move(doc));
    }
    std::size_t page_count() const override { return texts_.size(); }
    Result<PageSize> page_size(std::size_t index) const override {
        if (index >= texts_.size()) return page_range(index, texts_.size());
        std::lock_guard lock(mutex_);
        const QSizeF size = doc_.pagePointSize(int(index));
        return PageSize{float(size.width()), float(size.height())};
    }
    std::optional<Result<json::Value>> query(const DataQuery& q) const override {
        if (q.kind != "text") return std::nullopt;
        if (q.page && *q.page >= texts_.size()) return page_range(*q.page, texts_.size());
        std::lock_guard lock(mutex_);
        if (q.page) return json::Value(text(*q.page));
        json::Array pages;
        for (std::size_t i = 0; i < texts_.size(); ++i) pages.emplace_back(text(i));
        return json::Value(std::move(pages));
    }
    Result<Rgba> render(std::size_t index, float scale, const Fonts&, const RenderOpts&) const override {
        auto size = page_size(index);
        if (!size) return std::unexpected(size.error());
        if (!(std::isfinite(scale) && scale > 0.0F)) return fail(Errc::invalid_argument, std::format("invalid render scale {}", scale));
        const auto [w, h] = size->pixels(scale);
        if (w > 65535 || h > 65535) return fail(Errc::invalid_argument, std::format("page {} at scale {} is {}x{} pixels, over 65535", index, scale, w, h));
        QImage image;
        {
            std::lock_guard lock(mutex_);
            image = const_cast<QPdfDocument&>(doc_).render(int(index), QSize(int(w), int(h)));
        }
        if (image.isNull() || std::uint32_t(image.width()) != w || std::uint32_t(image.height()) != h) return fail(Errc::io, std::format("page {} could not be rendered", index));
        image = image.convertToFormat(QImage::Format_RGBA8888);
        Rgba out = Rgba::make(w, h);
        for (std::uint32_t y = 0; y < h; ++y) { // composite over white
            const uchar* row = image.constScanLine(int(y));
            std::uint8_t* dst = out.data.data() + std::size_t(y) * w * 4;
            for (std::uint32_t x = 0; x < w * 4; x += 4) {
                const unsigned a = row[x + 3];
                for (int c = 0; c < 3; ++c) dst[x + c] = std::uint8_t((row[x + c] * a + 255U * (255U - a) + 127U) / 255U);
                dst[x + 3] = 255;
            }
        }
        return out;
    }

  private:
    PdfDoc() = default;
    const std::string& text(std::size_t page) const { // under `mutex_`
        if (!texts_[page]) texts_[page] = pdf_text(const_cast<QPdfDocument&>(doc_), int(page));
        return *texts_[page];
    }
    QByteArray bytes_;
    QBuffer buffer_;
    QPdfDocument doc_;
    mutable std::vector<std::optional<std::string>> texts_;
    mutable std::mutex mutex_;
};

} // namespace

// ---- formats ------------------------------------------------------------------------------

std::span<const DocFormat> formats() { return FORMATS; }

std::optional<Format> from_mime(std::string_view m) {
    for (const auto& f : FORMATS)
        if (ieq(f.mime, m)) return f.format;
    return std::nullopt;
}

std::optional<Format> detect(const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
    const std::string ext = path.extension().string();
    for (const auto& f : FORMATS)
        if (ext.size() > 1 && std::ranges::any_of(f.exts, [&](std::string_view e) { return ieq(e, std::string_view(ext).substr(1)); })) return f.format;
    return sniff(bytes);
}

std::optional<Format> sniff(std::span<const std::uint8_t> bytes) {
    const std::string_view s(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    static constexpr std::pair<std::string_view, Format> MAGIC[] = {
        {"%PDF-", Format::Pdf}, {"\x89PNG\r\n\x1a\n", Format::Png}, {"\xff\xd8\xff", Format::Jpeg}, {"GIF89a", Format::Gif},
        {"GIF87a", Format::Gif}, {"BM", Format::Bmp}};
    for (const auto& [magic, format] : MAGIC)
        if (s.starts_with(magic)) return format;
    if (s.starts_with("RIFF") && s.size() >= 12 && s.substr(8).starts_with("WEBP")) return Format::Webp;
    static constexpr std::pair<std::string_view, Format> PARTS[] = {
        {"xl/workbook.xml", Format::Xlsx}, {"word/document.xml", Format::Docx}, {"ppt/presentation.xml", Format::Pptx}};
    for (const auto& [part, format] : PARTS)
        if (s.starts_with(std::string_view("PK\x03\x04", 4)) && s.find(part) != std::string_view::npos) return format;
    return std::nullopt;
}

Result<std::unique_ptr<Paged>> open_pages(Format format, std::span<const std::uint8_t> bytes) {
    Result<std::unique_ptr<Paged>> out = fail(Errc::unsupported, "unsupported format");
    switch (format) {
    case Format::Pdf: out = PdfDoc::parse(bytes); break;
    case Format::Xlsx: out = detail::open_xlsx(bytes); break;
    case Format::Docx: out = detail::open_docx(bytes); break;
    case Format::Pptx: out = detail::open_pptx(bytes); break;
    default:
        out = detail::decode_image(bytes).transform([](Rgba r) { return std::unique_ptr<Paged>(std::make_unique<detail::ImageDoc>(std::move(r))); });
    }
    if (!out) return fail(out.error().code, std::format("invalid {} file: {}", spec(format).name, out.error().msg));
    return out;
}

std::pair<std::uint32_t, std::uint32_t> PageSize::pixels(float scale) const {
    const auto px = [scale](float v) {
        const float r = std::round(v * scale);
        return std::max<std::uint32_t>(r >= 4294967295.0F ? UINT32_MAX : r > 0 ? std::uint32_t(r) : 0, 1);
    };
    return {px(width), px(height)};
}

Result<DataQuery> DataQuery::from_json(const json::Value& v) {
    const auto* kind = v.find("kind");
    if (!kind || !kind->as_string()) return fail(Errc::parse, "missing field `kind`");
    static constexpr std::string_view KINDS[] = {"info", "text", "sheets", "cells", "outline", "slides"};
    if (!std::ranges::contains(KINDS, std::string_view(*kind->as_string())))
        return fail(Errc::parse, "unknown query kind `" + *kind->as_string() + "`, expected info, text, sheets, cells, outline or slides");
    DataQuery q{*kind->as_string(), {}, {}, {}};
    if (const auto* page = v.find("page"); page && !page->is_null()) {
        if (!page->as_u64()) return fail(Errc::parse, "`page` must be a page index");
        q.page = std::size_t(*page->as_u64());
    }
    if (const auto* sheet = v.find("sheet"); sheet && sheet->as_string()) q.sheet = *sheet->as_string();
    const auto* range = v.find("range");
    if (q.kind == "cells" && !(range && range->as_string())) return fail(Errc::parse, "missing field `range`");
    if (range && range->as_string()) q.range = *range->as_string();
    return q;
}

json::Value DataQuery::to_json() const {
    json::Value out = json::Object{{"kind", kind}};
    if (kind == "text") out.set("page", page ? json::Value(std::uint64_t(*page)) : json::Value(nullptr));
    if (kind == "cells") {
        out.set("sheet", sheet ? json::Value(*sheet) : json::Value(nullptr));
        out.set("range", range);
    }
    return out;
}

// ---- surfaces -----------------------------------------------------------------------------

DocSurface::DocSurface(cs::SurfaceUri uri, std::string name, std::filesystem::path path, Format format, Fonts fonts, cs::Bytes bytes,
                       std::unique_ptr<Paged> parsed)
    : uri_(std::move(uri)), name_(std::move(name)), path_(std::move(path)), format_(format), fonts_(std::move(fonts)), bytes_(std::move(bytes)),
      parsed_(std::move(parsed)) {}

Result<json::Value> DocSurface::answer(const DataQuery& q) const {
    if (q.kind == "info") {
        json::Array pages;
        for (std::size_t i = 0; i < parsed_->page_count(); ++i) {
            auto size = parsed_->page_size(i);
            if (!size) return std::unexpected(size.error());
            pages.emplace_back(json::Object{{"width", double(size->width)}, {"height", double(size->height)}});
        }
        std::string format(spec(format_).name);
        std::ranges::transform(format, format.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        return json::Value(json::Object{{"uri", uri_.as_str()}, {"name", name_}, {"path", path_.string()}, {"format", std::move(format)},
                                        {"mime", spec(format_).mime}, {"pages", std::move(pages)}});
    }
    if (auto answer = parsed_->query(q)) return std::move(*answer);
    return fail(Errc::unsupported, std::format("{} files have no {}", spec(format_).name, q.kind == "text" ? "page text" : q.kind));
}

Awaitable<Result<json::Value>> DocSurface::data(DataQuery q) {
    co_return co_await runtime::offload([self = shared_from_this(), q = std::move(q)] { return self->answer(q); });
}

cs::SurfaceInfo DocSurface::info() const {
    std::pair<std::uint32_t, std::uint32_t> px{1, 1};
    if (auto size = parsed_->page_size(0)) px = size->pixels(1.0F);
    return {uri_, name_, px.first, px.second, cs::SurfaceMode::Document, std::string(spec(format_).mime)};
}

cs::Result<std::shared_ptr<cs::FrameReceiver>> DocSurface::frames() { return std::unexpected(cs::SurfaceError::mode(uri_, cs::SurfaceMode::Document)); }
Awaitable<cs::Result<void>> DocSurface::request_keyframe() { co_return std::unexpected(cs::SurfaceError::mode(uri_, cs::SurfaceMode::Document)); }
Awaitable<cs::Result<void>> DocSurface::input(cs::InputEvent) { co_return std::unexpected(cs::SurfaceError::mode(uri_, cs::SurfaceMode::Document)); }
Awaitable<cs::Result<cs::Document>> DocSurface::document() { co_return cs::Document{name_, std::string(spec(format_).mime), bytes_}; }

Awaitable<cs::Result<cs::Bytes>> DocSurface::screenshot() {
    if (format_ == Format::Png) co_return bytes_;
    auto png = co_await runtime::offload([self = shared_from_this()]() -> Result<cs::Bytes> {
        auto page = self->parsed_->render(0, self->format_ >= Format::Png ? 1.0F : 1.5F, self->fonts_, RenderOpts{});
        if (!page) return std::unexpected(page.error());
        return page->to_png();
    });
    if (!png) co_return std::unexpected(cs::SurfaceError::backend(png.error().msg));
    co_return std::move(*png);
}

Result<std::shared_ptr<DocSurface>> DocsServer::open_file_blocking(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return fail(Errc::io, "reading " + path.string() + ": " + std::strerror(errno));
    cs::Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto format = detect(path, bytes);
    if (!format) return fail(Errc::unsupported, "unsupported file type `" + path.string() + "`");
    auto parsed = open_pages(*format, bytes);
    if (!parsed) return std::unexpected(parsed.error());
    auto uri = cs::SurfaceUri::make(SERVER_NAME, std::to_string(next_id_++));
    if (!uri) return std::unexpected(uri.error().to_error());
    const auto file = path.filename();
    auto surface = std::make_shared<DocSurface>(*uri, file.empty() || file == "." || file == ".." ? path.string() : file.string(), path, *format, fonts_,
                                                std::move(bytes), std::move(*parsed));
    std::lock_guard lock(mutex_);
    surfaces_.insert_or_assign(*uri, surface);
    return surface;
}

Awaitable<Result<std::shared_ptr<DocSurface>>> DocsServer::open_file(std::filesystem::path path) {
    co_return co_await runtime::offload([this, path = std::move(path)] { return open_file_blocking(path); });
}

void DocsServer::close(const cs::SurfaceUri& uri) {
    std::lock_guard lock(mutex_);
    surfaces_.erase(uri);
}

Result<std::shared_ptr<DocSurface>> DocsServer::surface(const cs::SurfaceUri& uri) const {
    std::lock_guard lock(mutex_);
    const auto it = surfaces_.find(uri);
    if (it == surfaces_.end()) return fail(Errc::not_found, "no surface " + uri.as_str());
    return it->second;
}

} // namespace loa::surfaces::docs

// ---- OOXML packages -----------------------------------------------------------------------

#include <minizip/unzip.h>

namespace loa::surfaces::docs::ooxml {

namespace {

struct MemStream {
    std::span<const std::uint8_t> bytes;
    std::uint64_t pos = 0;
};

zlib_filefunc64_def memory_io(MemStream* stream) {
    zlib_filefunc64_def f{};
    f.zopen64_file = [](voidpf opaque, const void*, int) -> voidpf { return opaque; };
    f.zread_file = [](voidpf, voidpf s, void* buf, uLong size) -> uLong {
        auto* m = static_cast<MemStream*>(s);
        const auto n = uLong(std::min<std::uint64_t>(size, m->bytes.size() - std::min<std::uint64_t>(m->pos, m->bytes.size())));
        if (n > 0) std::memcpy(buf, m->bytes.data() + m->pos, n);
        m->pos += n;
        return n;
    };
    f.zwrite_file = [](voidpf, voidpf, const void*, uLong) -> uLong { return 0; };
    f.ztell64_file = [](voidpf, voidpf s) -> ZPOS64_T { return static_cast<MemStream*>(s)->pos; };
    f.zseek64_file = [](voidpf, voidpf s, ZPOS64_T offset, int origin) -> long {
        auto* m = static_cast<MemStream*>(s);
        const std::uint64_t base = origin == ZLIB_FILEFUNC_SEEK_CUR ? m->pos : origin == ZLIB_FILEFUNC_SEEK_END ? m->bytes.size() : 0;
        if (base + offset > m->bytes.size()) return -1;
        m->pos = base + offset;
        return 0;
    };
    f.zclose_file = [](voidpf, voidpf) { return 0; };
    f.zerror_file = [](voidpf, voidpf) { return 0; };
    f.opaque = stream;
    return f;
}

std::string_view after_colon(std::string_view n) { return n.substr(n.find(':') == std::string_view::npos ? 0 : n.find(':') + 1); }

} // namespace

struct Package::Impl {
    MemStream stream;
    unzFile zip = nullptr;
    ~Impl() {
        if (zip) unzClose(zip);
    }
};

Package::Package(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Package::Package(Package&&) noexcept = default;
Package& Package::operator=(Package&&) noexcept = default;
Package::~Package() = default;

Result<Package> Package::open(std::span<const std::uint8_t> bytes) {
    auto impl = std::make_unique<Impl>();
    impl->stream.bytes = bytes;
    auto io = memory_io(&impl->stream);
    impl->zip = unzOpen2_64("", &io);
    if (!impl->zip) return fail(Errc::parse, "not a Zip archive");
    return Package(std::move(impl));
}

Result<std::optional<std::string>> Package::read(std::string_view name) {
    unzFile zip = impl_->zip;
    if (unzLocateFile(zip, std::string(name).c_str(), 1) != UNZ_OK) return std::nullopt;
    if (unzOpenCurrentFile(zip) != UNZ_OK) return fail(Errc::parse, std::string(name) + ": unsupported Zip entry");
    std::string out;
    char buf[64 * 1024];
    int n = 0;
    while ((n = unzReadCurrentFile(zip, buf, sizeof buf)) > 0 && out.size() <= MAX_PART_BYTES) out.append(buf, std::size_t(n));
    const int closed = unzCloseCurrentFile(zip);
    if (out.size() > MAX_PART_BYTES) return fail(Errc::parse, std::format("{} is larger than {} MiB", name, MAX_PART_BYTES >> 20));
    if (n < 0 || closed == UNZ_CRCERROR) return fail(Errc::parse, std::string(name) + ": corrupt Zip entry");
    return out;
}

Result<std::unique_ptr<pugi::xml_document>> Package::xml(std::string_view name) {
    auto text = read(name);
    if (!text) return std::unexpected(text.error());
    if (!*text) return std::unique_ptr<pugi::xml_document>();
    auto doc = parse_xml(**text);
    if (!doc) return fail(Errc::parse, std::string(name) + ": " + doc.error().msg);
    return doc;
}

Result<std::vector<Rel>> Package::rels(std::string_view part) {
    const auto slash = part.rfind('/');
    auto doc = xml(resolve_target(part, "_rels/" + std::string(part.substr(slash == std::string_view::npos ? 0 : slash + 1)) + ".rels"));
    if (!doc) return std::unexpected(doc.error());
    std::vector<Rel> out;
    if (*doc)
        each(**doc, [&](const pugi::xml_node& e) {
            const auto id = attr(e, "Id"), kind = attr(e, "Type"), target = attr(e, "Target");
            if (local_name(e) == "Relationship" && attr(e, "TargetMode") != "External" && id && kind && target)
                out.push_back(Rel{std::string(*id), std::string(*kind), resolve_target(part, *target)});
            return true;
        });
    return out;
}

Result<std::unique_ptr<pugi::xml_document>> parse_xml(std::string_view xml) {
    if (xml.starts_with("\xEF\xBB\xBF")) xml.remove_prefix(3);
    auto doc = std::make_unique<pugi::xml_document>();
    const auto r = doc->load_buffer(xml.data(), xml.size(), pugi::parse_default | pugi::parse_ws_pcdata, pugi::encoding_utf8);
    if (!r) return fail(Errc::parse, std::format("{} at position {}", r.description(), r.offset));
    return doc;
}

std::string resolve_target(std::string_view source, std::string_view target) {
    if (target.starts_with('/')) return std::string(target.substr(1));
    std::vector<std::string_view> segments;
    const auto add = [&](std::string_view path) {
        for (std::size_t start = 0;;) {
            const auto at = path.find('/', start);
            const auto s = path.substr(start, at == std::string_view::npos ? at : at - start);
            if (s == "..") {
                if (!segments.empty()) segments.pop_back();
            } else if (!s.empty() && s != ".") {
                segments.push_back(s);
            }
            if (at == std::string_view::npos) return;
            start = at + 1;
        }
    };
    if (const auto slash = source.rfind('/'); slash != std::string_view::npos) add(source.substr(0, slash));
    add(target);
    std::string out;
    for (const auto s : segments) out += (out.empty() ? "" : "/") + std::string(s);
    return out;
}

std::string_view local_name(const pugi::xml_node& node) { return after_colon(node.name()); }
std::string_view local_name(const pugi::xml_attribute& a) { return after_colon(a.name()); }

std::optional<std::string_view> attr(const pugi::xml_node& e, std::string_view local) {
    for (auto a = e.first_attribute(); a; a = a.next_attribute())
        if (local_name(a) == local) return std::string_view(a.value());
    return std::nullopt;
}

} // namespace loa::surfaces::docs::ooxml
