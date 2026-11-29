#pragma once

// Document surfaces: PDF (QtPdf), DOCX/XLSX/PPTX (one zip + XML walker) and still images, as
// paged documents that render to RGBA and answer data queries for the agent.

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"
#include "loa/surfaces/pixels.hpp"

namespace loa::surfaces::docs {

namespace cs = loa::contracts::surface;
namespace json = loa::runtime::json;
using contracts::Awaitable;
using Rgba = RgbaImage;

inline constexpr std::string_view SERVER_NAME = "docs";

enum class Format : std::uint8_t { Pdf, Xlsx, Docx, Pptx, Png, Jpeg, Gif, Webp, Bmp };

struct DocFormat {
    Format format;
    std::string_view name, mime;
    std::span<const std::string_view> exts;
};
[[nodiscard]] std::span<const DocFormat> formats();
[[nodiscard]] std::optional<Format> from_mime(std::string_view mime);
// By extension, then by content.
[[nodiscard]] std::optional<Format> detect(const std::filesystem::path& path, std::span<const std::uint8_t> bytes);
[[nodiscard]] std::optional<Format> sniff(std::span<const std::uint8_t> bytes);

struct PageSize {
    float width = 0, height = 0; // points (pixels for images)
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> pixels(float scale) const;
    friend bool operator==(const PageSize&, const PageSize&) = default;
};

struct Color {
    std::array<std::uint8_t, 4> rgba{};
    friend bool operator==(const Color&, const Color&) = default;
};
struct DocPalette {
    Color page{{255, 255, 255, 255}}, text{{0, 0, 0, 255}}, rule{{128, 128, 128, 255}}, grid{{217, 217, 217, 255}},
        header{{242, 242, 242, 255}}, header_text{{64, 64, 64, 255}};
    friend bool operator==(const DocPalette&, const DocPalette&) = default;
};
struct DocTypography {
    float body = 11.0F, cell = 11.0F, slide = 18.0F;
    friend bool operator==(const DocTypography&, const DocTypography&) = default;
};
struct RenderOpts {
    DocPalette palette;
    DocTypography typography;
    friend bool operator==(const RenderOpts&, const RenderOpts&) = default;
};

class Font;

// TrueType fonts for drawing text (stb_truetype); without one, glyphs are drawn as boxes.
class Fonts {
  public:
    [[nodiscard]] static Fonts none() { return {}; }
    // The first usual sans regular/bold under the system font directories.
    [[nodiscard]] static Fonts system();
    [[nodiscard]] bool has_regular() const noexcept { return regular_ != nullptr; }
    [[nodiscard]] float line_height(float size) const { return size * 1.25F; }
    [[nodiscard]] float text_width(std::string_view text, float size, bool bold) const;
    // Greedy word wrap; slices of `text`.
    [[nodiscard]] std::vector<std::string_view> wrap(std::string_view text, float size, bool bold, float max_width) const;
    [[nodiscard]] const Font* pick(bool bold) const noexcept { return bold && bold_ ? bold_.get() : regular_.get(); }

  private:
    std::shared_ptr<const Font> regular_, bold_;
};

// An agent's question about a document, as JSON `{"kind": info|text|sheets|cells|outline|slides,
// "page"?: n, "sheet"?: name, "range"?: "A1:C3"}`.
struct DataQuery {
    std::string kind;
    std::optional<std::size_t> page;
    std::optional<std::string> sheet;
    std::string range;
    [[nodiscard]] static Result<DataQuery> from_json(const json::Value& value);
    [[nodiscard]] json::Value to_json() const;
    friend bool operator==(const DataQuery&, const DataQuery&) = default;
};

class Paged {
  public:
    virtual ~Paged() = default;
    [[nodiscard]] virtual std::size_t page_count() const = 0;
    [[nodiscard]] virtual Result<PageSize> page_size(std::size_t index) const = 0;
    [[nodiscard]] virtual Result<Rgba> render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const = 0;
    // None when the format has no answer of that kind.
    [[nodiscard]] virtual std::optional<Result<json::Value>> query(const DataQuery&) const { return std::nullopt; }
};

[[nodiscard]] Result<std::unique_ptr<Paged>> open_pages(Format format, std::span<const std::uint8_t> bytes);

class DocSurface final : public cs::Surface, public std::enable_shared_from_this<DocSurface> {
  public:
    DocSurface(cs::SurfaceUri uri, std::string name, std::filesystem::path path, Format format, Fonts fonts, cs::Bytes bytes,
               std::unique_ptr<Paged> parsed);
    [[nodiscard]] const cs::SurfaceUri& uri() const noexcept { return uri_; }
    [[nodiscard]] Format format() const noexcept { return format_; }
    [[nodiscard]] const Paged& parsed() const noexcept { return *parsed_; }
    [[nodiscard]] Result<json::Value> answer(const DataQuery& query) const;
    [[nodiscard]] Awaitable<Result<json::Value>> data(DataQuery query);

    [[nodiscard]] cs::SurfaceInfo info() const override;
    [[nodiscard]] cs::Result<std::shared_ptr<cs::FrameReceiver>> frames() override;
    [[nodiscard]] Awaitable<cs::Result<void>> request_keyframe() override;
    [[nodiscard]] Awaitable<cs::Result<void>> input(cs::InputEvent event) override;
    [[nodiscard]] Awaitable<cs::Result<cs::Document>> document() override;
    [[nodiscard]] Awaitable<cs::Result<cs::Bytes>> screenshot() override;

  private:
    cs::SurfaceUri uri_;
    std::string name_;
    std::filesystem::path path_;
    Format format_;
    Fonts fonts_;
    cs::Bytes bytes_;
    std::unique_ptr<Paged> parsed_;
};

class DocsServer {
  public:
    explicit DocsServer(Fonts fonts) : fonts_(std::move(fonts)) {}
    [[nodiscard]] Awaitable<Result<std::shared_ptr<DocSurface>>> open_file(std::filesystem::path path);
    [[nodiscard]] Result<std::shared_ptr<DocSurface>> open_file_blocking(const std::filesystem::path& path);
    void close(const cs::SurfaceUri& uri);
    [[nodiscard]] Result<std::shared_ptr<DocSurface>> surface(const cs::SurfaceUri& uri) const;

  private:
    Fonts fonts_;
    std::atomic<std::uint64_t> next_id_{1};
    mutable std::mutex mutex_;
    std::map<cs::SurfaceUri, std::shared_ptr<DocSurface>> surfaces_;
};

namespace detail { // shared by the format readers in src/docs*.cpp
class Canvas {
  public:
    Canvas(std::uint32_t width, std::uint32_t height, Color background) : image_(Rgba::filled(width, height, background.rgba)) {}
    [[nodiscard]] std::uint32_t height() const noexcept { return image_.height; }
    void fill_rect(float x, float y, float w, float h, Color color);
    void stroke_rect(float x, float y, float w, float h, float thickness, Color color);
    void blit(const Rgba& image, float x, float y, float w, float h);
    // Returns the advance.
    float draw_text(const Fonts& fonts, float size, bool bold, Color color, float x, float y, std::string_view text);
    [[nodiscard]] Rgba into_rgba() && { return std::move(image_); }

  private:
    void blend(std::int64_t x, std::int64_t y, Color color, float coverage);
    Rgba image_;
};
[[nodiscard]] std::unexpected<Error> page_range(std::size_t index, std::size_t count);
[[nodiscard]] Result<std::unique_ptr<Paged>> open_docx(std::span<const std::uint8_t> bytes);
[[nodiscard]] Result<std::unique_ptr<Paged>> open_xlsx(std::span<const std::uint8_t> bytes);
[[nodiscard]] Result<std::unique_ptr<Paged>> open_pptx(std::span<const std::uint8_t> bytes);
[[nodiscard]] Result<Rgba> decode_image(std::span<const std::uint8_t> bytes);
} // namespace detail

} // namespace loa::surfaces::docs
