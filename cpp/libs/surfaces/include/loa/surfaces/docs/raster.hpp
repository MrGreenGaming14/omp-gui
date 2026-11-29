#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "loa/surfaces/pixels.hpp"

namespace loa::surfaces::docs {

using Rgba = loa::surfaces::RgbaImage;

struct Color {
    std::array<std::uint8_t, 4> rgba{};
    friend bool operator==(const Color&, const Color&) = default;
};

struct DocPalette {
    Color page{{255, 255, 255, 255}};
    Color text{{0, 0, 0, 255}};
    Color rule{{128, 128, 128, 255}};
    Color grid{{217, 217, 217, 255}};
    Color header{{242, 242, 242, 255}};
    Color header_text{{64, 64, 64, 255}};
    friend bool operator==(const DocPalette&, const DocPalette&) = default;
};

struct DocTypography {
    float body = 11.0F;
    float cell = 11.0F;
    float slide = 18.0F;
    friend bool operator==(const DocTypography&, const DocTypography&) = default;
};

struct TextStyle {
    float size = 0;
    bool bold = false;
    Color color;

    [[nodiscard]] constexpr TextStyle with_bold(bool b) const {
        TextStyle s = *this;
        s.bold = b;
        return s;
    }
    friend bool operator==(const TextStyle&, const TextStyle&) = default;
};

struct RenderOpts {
    DocPalette palette;
    DocTypography typography;

    [[nodiscard]] TextStyle text(float size) const { return TextStyle{size, false, palette.text}; }
    friend bool operator==(const RenderOpts&, const RenderOpts&) = default;
};

class Font;

class Fonts {
  public:
    [[nodiscard]] static Fonts none() { return {}; }
    [[nodiscard]] static Fonts system();

    [[nodiscard]] bool has_regular() const noexcept { return regular_ != nullptr; }
    [[nodiscard]] bool has_bold() const noexcept { return bold_ != nullptr; }

    [[nodiscard]] float line_height(float size) const { return size * 1.25F; }
    [[nodiscard]] float text_width(std::string_view text, float size, bool bold) const;
    [[nodiscard]] std::vector<std::string_view> wrap(std::string_view text, float size, bool bold, float max_width) const;

    [[nodiscard]] const Font* pick(bool bold) const noexcept;

  private:
    std::shared_ptr<const Font> regular_;
    std::shared_ptr<const Font> bold_;
};

class Canvas {
  public:
    Canvas(std::uint32_t width, std::uint32_t height, Color background);

    [[nodiscard]] std::uint32_t height() const noexcept { return image_.height; }

    void fill_rect(float x, float y, float w, float h, Color color);
    void stroke_rect(float x, float y, float w, float h, float thickness, Color color);
    void blit(const Rgba& image, float x, float y, float w, float h);
    float draw_text(const Fonts& fonts, TextStyle style, float x, float y, std::string_view text);

    [[nodiscard]] const Rgba& rgba() const noexcept { return image_; }
    [[nodiscard]] Rgba into_rgba() && { return std::move(image_); }

  private:
    void blend(std::int64_t x, std::int64_t y, Color color, float coverage);

    Rgba image_;
};

} // namespace loa::surfaces::docs
