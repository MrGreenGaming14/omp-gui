#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "loa/contracts/surface.hpp"

namespace loa::surfaces {

using loa::contracts::surface::Bytes;
using loa::contracts::surface::Encoding;
using loa::contracts::surface::Frame;
using loa::contracts::surface::Rect;

using Pixel = std::array<std::uint8_t, 4>;

class PixelError {
  public:
    enum class Kind : std::uint8_t { OutOfBounds, Length, Target, Size, NotStill, Codec };

    [[nodiscard]] static PixelError out_of_bounds(Rect region, std::uint32_t width, std::uint32_t height);
    [[nodiscard]] static PixelError length(std::size_t expected, std::size_t actual);
    [[nodiscard]] static PixelError target(std::uint32_t width, std::uint32_t height, std::size_t expected, std::size_t actual);
    [[nodiscard]] static PixelError size(std::uint32_t got_width, std::uint32_t got_height, std::uint32_t width, std::uint32_t height);
    [[nodiscard]] static PixelError not_still(Encoding encoding);
    [[nodiscard]] static PixelError codec(std::string format, std::string message);

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] const std::string& message() const noexcept { return text_; }

    friend bool operator==(const PixelError&, const PixelError&) = default;

  private:
    PixelError(Kind kind, std::string text) : kind_(kind), text_(std::move(text)) {}
    Kind kind_;
    std::string text_;
};

template <typename T>
using PixelResult = std::expected<T, PixelError>;

[[nodiscard]] std::optional<std::size_t> rgba_len(std::uint32_t width, std::uint32_t height);
[[nodiscard]] bool region_fits(Rect region, std::uint32_t width, std::uint32_t height);
PixelResult<void> blit(std::span<std::uint8_t> dst, std::uint32_t width, std::uint32_t height,
                       std::span<const std::uint8_t> src, Rect region);
[[nodiscard]] std::optional<std::pair<std::uint32_t, std::uint32_t>>
changed_rows(std::span<const std::uint8_t> previous, std::span<const std::uint8_t> current, std::uint32_t width);

struct RgbaImage {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> data;

    [[nodiscard]] static RgbaImage filled(std::uint32_t width, std::uint32_t height, Pixel pixel);
    [[nodiscard]] static RgbaImage make(std::uint32_t width, std::uint32_t height);

    [[nodiscard]] Rect full() const { return {0, 0, width, height}; }
    [[nodiscard]] std::optional<Pixel> pixel(std::uint32_t x, std::uint32_t y) const;
    PixelResult<void> blit(Rect region, std::span<const std::uint8_t> src);
    [[nodiscard]] Bytes crop(Rect region) const;
    void fill(Rect region, Pixel pixel);
    void copy_rect(std::uint32_t src_x, std::uint32_t src_y, Rect region);
    [[nodiscard]] PixelResult<std::vector<std::uint8_t>> to_png() const;

    friend bool operator==(const RgbaImage&, const RgbaImage&) = default;
};

[[nodiscard]] PixelResult<std::vector<std::uint8_t>> encode_png(std::uint32_t width, std::uint32_t height,
                                                                 std::span<const std::uint8_t> rgba);
[[nodiscard]] PixelResult<RgbaImage> decode_png(std::span<const std::uint8_t> data);
[[nodiscard]] PixelResult<RgbaImage> decode_jpeg(std::span<const std::uint8_t> data);

inline constexpr std::array<Encoding, 3> STILL_ENCODINGS = {Encoding::Rgba, Encoding::Png, Encoding::Jpeg};

PixelResult<void> apply_still(std::span<std::uint8_t> dst, std::uint32_t width, std::uint32_t height, const Frame& frame);

[[nodiscard]] std::optional<std::pair<std::uint32_t, std::uint32_t>> png_size(std::span<const std::uint8_t> png);
[[nodiscard]] PixelResult<std::pair<std::uint32_t, std::uint32_t>> image_size(std::span<const std::uint8_t> data);

} // namespace loa::surfaces
