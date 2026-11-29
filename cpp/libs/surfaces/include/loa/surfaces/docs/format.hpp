#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "loa/contracts/surface.hpp"
#include "loa/runtime/json.hpp"
#include "loa/surfaces/docs/raster.hpp"
#include "loa/surfaces/pixels.hpp"

namespace loa::surfaces::docs {

namespace json = loa::runtime::json;

enum class Format : std::uint8_t { Pdf, Xlsx, Docx, Pptx, Png, Jpeg, Gif, Webp, Bmp };

class DocsError {
  public:
    enum class Kind : std::uint8_t { Io, Invalid, PageRange, Unsupported, Request, Pixels, Surface };

    [[nodiscard]] static DocsError io(const std::filesystem::path& path, std::string source) {
        return {Kind::Io, path.string(), std::move(source)};
    }
    [[nodiscard]] static DocsError invalid(Format format, std::string message) { return {Kind::Invalid, std::move(message), {}, format}; }
    [[nodiscard]] static DocsError page_range(std::size_t index, std::size_t count) {
        return {Kind::PageRange, {}, {}, std::nullopt, index, count};
    }
    [[nodiscard]] static DocsError unsupported(std::string what) { return {Kind::Unsupported, std::move(what)}; }
    [[nodiscard]] static DocsError request(std::string message) { return {Kind::Request, std::move(message)}; }
    [[nodiscard]] static DocsError pixels(const PixelError& error) { return {Kind::Pixels, error.message()}; }
    [[nodiscard]] static DocsError surface(loa::contracts::surface::SurfaceError error);

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::optional<Format> format() const noexcept { return format_; }
    [[nodiscard]] std::size_t index() const noexcept { return index_; }
    [[nodiscard]] std::size_t count() const noexcept { return count_; }
    [[nodiscard]] std::string message() const;
    [[nodiscard]] loa::contracts::surface::SurfaceError to_surface_error() const;

  private:
    DocsError(Kind kind, std::string text, std::string source = {}, std::optional<Format> format = std::nullopt,
              std::size_t index = 0, std::size_t count = 0)
        : kind_(kind), format_(format), index_(index), count_(count), text_(std::move(text)), source_(std::move(source)) {}

    Kind kind_;
    std::optional<Format> format_;
    std::size_t index_, count_;
    std::string text_;
    std::string source_;
    std::optional<loa::contracts::surface::SurfaceError> surface_;
};

template <typename T>
using Result = std::expected<T, DocsError>;

class Paged;
using Opener = Result<std::unique_ptr<Paged>> (*)(Format, std::span<const std::uint8_t>);

struct DocFormat {
    Format format;
    std::string_view name;
    std::string_view mime;
    std::span<const std::string_view> exts;
    std::string_view magic;
    std::string_view zip_part;
    Opener open;
};

[[nodiscard]] std::span<const DocFormat> formats();

[[nodiscard]] inline const DocFormat& spec(Format format) { return formats()[static_cast<std::size_t>(format)]; }
[[nodiscard]] inline std::string_view mime(Format format) { return spec(format).mime; }
[[nodiscard]] inline std::string_view to_string(Format format) { return spec(format).name; }
[[nodiscard]] inline bool is_image(Format format) { return format >= Format::Png; }
[[nodiscard]] std::optional<Format> from_mime(std::string_view mime);
[[nodiscard]] std::optional<Format> from_extension(std::string_view ext);
[[nodiscard]] std::optional<Format> detect(const std::filesystem::path& path, std::span<const std::uint8_t> bytes);
[[nodiscard]] std::optional<Format> sniff(std::span<const std::uint8_t> bytes);

struct PageSize {
    float width = 0;
    float height = 0;

    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> pixels(float scale) const;
    [[nodiscard]] json::Value to_json() const;
    friend bool operator==(const PageSize&, const PageSize&) = default;
};

namespace query {
struct Info {
    friend bool operator==(const Info&, const Info&) = default;
};
struct Text {
    std::optional<std::size_t> page;
    friend bool operator==(const Text&, const Text&) = default;
};
struct Sheets {
    friend bool operator==(const Sheets&, const Sheets&) = default;
};
struct Cells {
    std::optional<std::string> sheet;
    std::string range;
    friend bool operator==(const Cells&, const Cells&) = default;
};
struct Outline {
    friend bool operator==(const Outline&, const Outline&) = default;
};
struct Slides {
    friend bool operator==(const Slides&, const Slides&) = default;
};
} // namespace query

struct DataQuery {
    std::variant<query::Info, query::Text, query::Sheets, query::Cells, query::Outline, query::Slides> v;

    [[nodiscard]] std::string_view what() const;
    [[nodiscard]] json::Value to_json() const;
    [[nodiscard]] static std::expected<DataQuery, loa::Error> from_json(const json::Value& value);

    friend bool operator==(const DataQuery&, const DataQuery&) = default;
};

class Paged {
  public:
    virtual ~Paged() = default;

    [[nodiscard]] virtual std::size_t page_count() const = 0;
    [[nodiscard]] virtual Result<PageSize> page_size(std::size_t index) const = 0;
    [[nodiscard]] virtual std::size_t page_count_with_opts(const RenderOpts&) const { return page_count(); }
    [[nodiscard]] virtual Result<PageSize> page_size_with_opts(std::size_t index, const RenderOpts&) const {
        return page_size(index);
    }
    [[nodiscard]] virtual Result<Rgba> render(std::size_t index, float scale, const Fonts& fonts, const RenderOpts& opts) const = 0;
    [[nodiscard]] Result<Rgba> render_page(std::size_t index, float scale, const Fonts& fonts) const {
        return render(index, scale, fonts, RenderOpts{});
    }
    [[nodiscard]] virtual std::optional<Result<json::Value>> query(const DataQuery&) const { return std::nullopt; }
};

[[nodiscard]] inline Result<std::unique_ptr<Paged>> open_pages(Format format, std::span<const std::uint8_t> bytes) {
    return spec(format).open(format, bytes);
}

} // namespace loa::surfaces::docs
