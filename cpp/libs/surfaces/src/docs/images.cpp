#include "loa/surfaces/docs/images.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>

#include <gif_lib.h>
#include <webp/decode.h>

// The one TU with the stb_image implementation, BMP only and private to this file.
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#include <stb/stb_image.h>

namespace loa::surfaces::docs::images {

namespace {

using Decoded = std::expected<Rgba, std::string>;

class ImageDoc final : public Paged {
  public:
    explicit ImageDoc(Rgba pixels) : pixels_(std::move(pixels)) {}

    [[nodiscard]] std::size_t page_count() const override { return 1; }

    [[nodiscard]] Result<PageSize> page_size(std::size_t index) const override {
        if (index != 0) return std::unexpected(DocsError::page_range(index, 1));
        return PageSize{static_cast<float>(pixels_.width), static_cast<float>(pixels_.height)};
    }

    [[nodiscard]] Result<Rgba> render(std::size_t index, float scale, const Fonts&, const RenderOpts&) const override {
        return page_size(index).transform([&](PageSize size) {
            const auto [width, height] = size.pixels(scale);
            return width == pixels_.width && height == pixels_.height ? pixels_ : resize_triangle(pixels_, width, height);
        });
    }

  private:
    Rgba pixels_;
};

// Takes a `w` x `h` RGBA buffer allocated by a decoder, releasing it with `release`.
template <typename Release>
Rgba adopt(std::uint8_t* data, int w, int h, Release release) {
    Rgba out;
    out.width = static_cast<std::uint32_t>(w);
    out.height = static_cast<std::uint32_t>(h);
    out.data.assign(data, data + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
    release(data);
    return out;
}

// The first frame on a transparent canvas of the logical screen size.
Decoded decode_gif(std::span<const std::uint8_t> bytes) {
    const auto read = [](GifFileType* gif, GifByteType* out, int len) {
        auto* rest = static_cast<std::span<const std::uint8_t>*>(gif->UserData);
        const std::size_t n = std::min(static_cast<std::size_t>(len), rest->size());
        std::memcpy(out, rest->data(), n);
        *rest = rest->subspan(n);
        return static_cast<int>(n);
    };
    int error = 0;
    GifFileType* gif = DGifOpen(&bytes, read, &error);
    if (gif == nullptr) return std::unexpected(std::string(GifErrorString(error)));
    const std::unique_ptr<GifFileType, void (*)(GifFileType*)> close(gif, [](GifFileType* g) { DGifCloseFile(g, nullptr); });
    if (DGifSlurp(gif) != GIF_OK) return std::unexpected(std::string(GifErrorString(gif->Error)));
    if (gif->ImageCount < 1) return std::unexpected(std::string("no image"));
    const SavedImage& frame = gif->SavedImages[0];
    const ColorMapObject* map = frame.ImageDesc.ColorMap != nullptr ? frame.ImageDesc.ColorMap : gif->SColorMap;
    if (map == nullptr) return std::unexpected(std::string("no color map"));
    GraphicsControlBlock gcb{};
    gcb.TransparentColor = NO_TRANSPARENT_COLOR;
    DGifSavedExtensionToGCB(gif, 0, &gcb);
    const auto width = static_cast<std::uint32_t>(std::max(gif->SWidth, 0));
    Rgba out = Rgba::make(width, static_cast<std::uint32_t>(std::max(gif->SHeight, 0)));
    const GifImageDesc& d = frame.ImageDesc;
    for (int y = 0; y < d.Height; ++y) {
        for (int x = 0; x < d.Width; ++x) {
            const int index = frame.RasterBits[static_cast<std::size_t>(y) * static_cast<std::size_t>(d.Width) + static_cast<std::size_t>(x)];
            const int px = d.Left + x, py = d.Top + y;
            if (px < 0 || py < 0 || px >= gif->SWidth || py >= gif->SHeight || index == gcb.TransparentColor || index >= map->ColorCount)
                continue;
            const GifColorType c = map->Colors[index];
            std::uint8_t* p = out.data.data() + (static_cast<std::size_t>(py) * width + static_cast<std::size_t>(px)) * 4;
            p[0] = c.Red, p[1] = c.Green, p[2] = c.Blue, p[3] = 255;
        }
    }
    return out;
}

Decoded decode_webp(std::span<const std::uint8_t> bytes) {
    int w = 0, h = 0;
    std::uint8_t* data = WebPDecodeRGBA(bytes.data(), bytes.size(), &w, &h);
    if (data == nullptr) return std::unexpected(std::string("invalid WebP data"));
    return adopt(data, w, h, WebPFree);
}

Decoded decode_bmp(std::span<const std::uint8_t> bytes) {
    int w = 0, h = 0, channels = 0;
    if (bytes.size() > static_cast<std::size_t>(INT32_MAX)) return std::unexpected(std::string("file too large"));
    stbi_uc* data = stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &channels, 4);
    if (data == nullptr) return std::unexpected(std::string(stbi_failure_reason()));
    return adopt(data, w, h, stbi_image_free);
}

// One pass of the `image` crate's separable resampling along an axis, on float RGBA.
std::vector<float> sample(const std::vector<float>& src, std::uint32_t width, std::uint32_t height, std::uint32_t new_len,
                          bool horizontal) {
    const std::uint32_t len = horizontal ? width : height;
    const std::uint32_t other = horizontal ? height : width;
    const float ratio = static_cast<float>(len) / static_cast<float>(new_len);
    // Triangle support, widened when downscaling.
    const float sratio = std::max(ratio, 1.0F);
    const std::uint32_t out_w = horizontal ? new_len : width;
    std::vector<float> out(static_cast<std::size_t>(out_w) * (horizontal ? height : new_len) * 4);
    std::vector<float> ws;
    // Index of channel 0 of sample `s` on line `k` in an image `w` wide.
    const auto at = [horizontal](std::size_t k, std::size_t s, std::size_t w) { return (horizontal ? k * w + s : s * w + k) * 4; };
    for (std::uint32_t o = 0; o < new_len; ++o) {
        const float center = (static_cast<float>(o) + 0.5F) * ratio;
        const auto left = std::clamp<std::int64_t>(static_cast<std::int64_t>(std::floor(center - sratio)), 0, std::int64_t{len} - 1);
        const auto right = std::clamp<std::int64_t>(static_cast<std::int64_t>(std::ceil(center + sratio)), left + 1, len);
        ws.clear();
        float sum = 0;
        for (auto i = left; i < right; ++i) sum += ws.emplace_back(std::max(0.0F, 1.0F - std::abs((static_cast<float>(i) - (center - 0.5F)) / sratio)));
        for (auto& w : ws) w /= sum;
        for (std::uint32_t k = 0; k < other; ++k) {
            float acc[4] = {0, 0, 0, 0};
            for (std::size_t i = 0; i < ws.size(); ++i)
                for (int ch = 0; ch < 4; ++ch) acc[ch] += src[at(k, static_cast<std::size_t>(left) + i, width) + ch] * ws[i];
            for (int ch = 0; ch < 4; ++ch) out[at(k, o, out_w) + ch] = acc[ch];
        }
    }
    return out;
}

} // namespace

Rgba resize_triangle(const Rgba& image, std::uint32_t width, std::uint32_t height) {
    Rgba out = Rgba::make(width, height);
    if (image.width == 0 || image.height == 0 || width == 0 || height == 0) return out;
    // The `image` crate samples vertically, then horizontally.
    const auto tall = sample(std::vector<float>(image.data.begin(), image.data.end()), image.width, image.height, height, false);
    const auto wide = sample(tall, image.width, height, width, true);
    std::ranges::transform(wide, out.data.begin(), [](float v) { return static_cast<std::uint8_t>(std::round(std::clamp(v, 0.0F, 255.0F))); });
    return out;
}

Result<std::unique_ptr<Paged>> open(Format format, std::span<const std::uint8_t> bytes) {
    const auto message = [](const PixelError& e) { return e.message(); };
    Decoded image;
    switch (format) {
    case Format::Png: image = decode_png(bytes).transform_error(message); break;
    case Format::Jpeg: image = decode_jpeg(bytes).transform_error(message); break;
    case Format::Gif: image = decode_gif(bytes); break;
    case Format::Webp: image = decode_webp(bytes); break;
    case Format::Bmp: image = decode_bmp(bytes); break;
    default: return std::unexpected(DocsError::unsupported(std::format("{} is not an image format", to_string(format))));
    }
    if (!image) return std::unexpected(DocsError::invalid(format, std::move(image.error())));
    return std::make_unique<ImageDoc>(std::move(*image));
}

} // namespace loa::surfaces::docs::images
