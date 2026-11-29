#include "loa/surfaces/pixels.hpp"

#include <QBuffer>
#include <QImage>

#include <algorithm>
#include <cstring>
#include <format>
#include <limits>

namespace loa::surfaces {

namespace {

std::uint32_t be32(std::span<const std::uint8_t> d, std::size_t at) {
    return std::uint32_t(d[at]) << 24 | std::uint32_t(d[at + 1]) << 16 | std::uint32_t(d[at + 2]) << 8 | d[at + 3];
}
std::uint32_t be16(std::span<const std::uint8_t> d, std::size_t at) { return std::uint32_t(d[at]) << 8 | d[at + 1]; }
std::uint32_t le16(std::span<const std::uint8_t> d, std::size_t at) { return std::uint32_t(d[at + 1]) << 8 | d[at]; }
std::uint32_t le24(std::span<const std::uint8_t> d, std::size_t at) { return le16(d, at) | std::uint32_t(d[at + 2]) << 16; }
std::uint32_t le32(std::span<const std::uint8_t> d, std::size_t at) { return le16(d, at) | le16(d, at + 2) << 16; }

} // namespace

std::optional<std::size_t> rgba_len(std::uint32_t width, std::uint32_t height) {
    std::size_t n = 0;
    if (__builtin_mul_overflow(std::size_t(width), std::size_t(height), &n)) return std::nullopt;
    if (__builtin_mul_overflow(n, std::size_t(4), &n)) return std::nullopt;
    return n;
}

bool region_fits(Rect region, std::uint32_t width, std::uint32_t height) {
    return std::uint64_t(region.x) + region.width <= width && std::uint64_t(region.y) + region.height <= height;
}

Result<void> blit(std::span<std::uint8_t> dst, std::uint32_t width, std::uint32_t height,
                       std::span<const std::uint8_t> src, Rect region) {
    const auto expected = rgba_len(width, height).value_or(std::numeric_limits<std::size_t>::max());
    if (dst.size() != expected) return fail(Errc::invalid_argument, std::format("a {}x{} picture needs {} bytes, it has {}", width, height, expected, dst.size()));
    if (!region_fits(region, width, height)) return fail(Errc::invalid_argument, std::format("region {},{} {}x{} is outside the {}x{} picture", region.x, region.y, region.width, region.height, width, height));
    const std::size_t row = std::size_t(region.width) * 4;
    if (src.size() != row * region.height) return fail(Errc::invalid_argument, std::format("region needs {} bytes of RGBA, got {}", row * region.height, src.size()));
    if (row == 0) return {};
    const std::size_t stride = std::size_t(width) * 4;
    for (std::size_t i = 0; i < region.height; ++i) {
        const std::size_t start = (region.y + i) * stride + std::size_t(region.x) * 4;
        std::memcpy(dst.data() + start, src.data() + i * row, row);
    }
    return {};
}

std::optional<std::pair<std::uint32_t, std::uint32_t>>
changed_rows(std::span<const std::uint8_t> previous, std::span<const std::uint8_t> current, std::uint32_t width) {
    const std::size_t row = std::max<std::size_t>(std::size_t(width) * 4, 1);
    const std::size_t rows = current.size() / row;
    const auto changed = [&](std::size_t r) {
        const auto cur = current.subspan(r * row, row);
        if ((r + 1) * row > previous.size()) return true; // Rust: `None != Some(..)`
        return !std::ranges::equal(cur, previous.subspan(r * row, row));
    };
    std::size_t first = 0;
    while (first < rows && !changed(first)) ++first;
    if (first == rows) return std::nullopt;
    std::size_t last = rows - 1;
    while (last > first && !changed(last)) --last;
    return std::pair{std::uint32_t(first), std::uint32_t(last)};
}

RgbaImage RgbaImage::filled(std::uint32_t width, std::uint32_t height, Pixel pixel) {
    RgbaImage image{width, height, {}};
    const std::size_t n = std::size_t(width) * height;
    image.data.resize(n * 4);
    for (std::size_t i = 0; i < n; ++i) std::memcpy(image.data.data() + i * 4, pixel.data(), 4);
    return image;
}

RgbaImage RgbaImage::make(std::uint32_t width, std::uint32_t height) { return filled(width, height, {0, 0, 0, 0}); }

std::optional<Pixel> RgbaImage::pixel(std::uint32_t x, std::uint32_t y) const {
    if (x >= width || y >= height) return std::nullopt;
    const std::size_t i = (std::size_t(y) * width + x) * 4;
    return Pixel{data[i], data[i + 1], data[i + 2], data[i + 3]};
}

Result<void> RgbaImage::blit(Rect region, std::span<const std::uint8_t> src) {
    return surfaces::blit(data, width, height, src, region);
}

Bytes RgbaImage::crop(Rect region) const {
    if (region == full()) return data;
    const std::size_t row = std::size_t(region.width) * 4, stride = std::size_t(width) * 4;
    Bytes out;
    out.reserve(row * region.height);
    for (std::size_t y = region.y; y < std::size_t(region.y) + region.height; ++y) {
        const auto* start = data.data() + y * stride + std::size_t(region.x) * 4;
        out.insert(out.end(), start, start + row);
    }
    return out;
}

void RgbaImage::fill(Rect region, Pixel pixel) {
    const auto sat = [](std::uint32_t a, std::uint32_t b) {
        return std::uint64_t(a) + b > std::numeric_limits<std::uint32_t>::max() ? std::numeric_limits<std::uint32_t>::max() : a + b;
    };
    const std::size_t x1 = std::min(sat(region.x, region.width), width);
    const std::size_t y1 = std::min(sat(region.y, region.height), height);
    for (std::size_t y = region.y; y < y1; ++y) {
        const std::size_t row = y * width;
        for (std::size_t x = region.x; x < x1; ++x) std::memcpy(data.data() + (row + x) * 4, pixel.data(), 4);
    }
}

void RgbaImage::copy_rect(std::uint32_t src_x, std::uint32_t src_y, Rect region) {
    const std::size_t row = std::size_t(region.width) * 4, stride = std::size_t(width) * 4;
    const auto copy = [&](std::size_t i) {
        const std::size_t from = (src_y + i) * stride + std::size_t(src_x) * 4;
        const std::size_t to = (region.y + i) * stride + std::size_t(region.x) * 4;
        std::memmove(data.data() + to, data.data() + from, row);
    };
    if (region.y > src_y) {
        for (std::size_t i = region.height; i-- > 0;) copy(i);
    } else {
        for (std::size_t i = 0; i < region.height; ++i) copy(i);
    }
}

Result<std::vector<std::uint8_t>> RgbaImage::to_png() const { return encode_png(width, height, data); }

Result<std::vector<std::uint8_t>> encode_png(std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba) {
    const auto expected = rgba_len(width, height);
    if (!expected || *expected != rgba.size())
        return fail(Errc::invalid_argument, std::format("PNG: buffer length {} does not match the {}x{} RGBA picture", rgba.size(), width, height));
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    if (!QImage(rgba.data(), int(width), int(height), int(width) * 4, QImage::Format_RGBA8888).save(&buffer, "PNG"))
        return fail(Errc::invalid_argument, std::format("PNG: cannot encode a {}x{} picture", width, height));
    return std::vector<std::uint8_t>(out.begin(), out.end());
}

namespace {
Result<RgbaImage> from_qimage(QImage image, std::string_view format) {
    if (image.isNull()) return fail(Errc::parse, std::string(format) + ": not a decodable picture");
    image.convertTo(QImage::Format_RGBA8888);
    RgbaImage out = RgbaImage::make(std::uint32_t(image.width()), std::uint32_t(image.height()));
    for (std::uint32_t y = 0; y < out.height; ++y) std::memcpy(out.data.data() + std::size_t(y) * out.width * 4, image.constScanLine(int(y)), std::size_t(out.width) * 4);
    return out;
}
} // namespace

// Any format Qt reads (`format` null: by content); also used by src/docs.cpp.
Result<RgbaImage> decode_image(std::span<const std::uint8_t> data, const char* format) {
    if (data.size() > std::size_t(INT32_MAX)) return fail(Errc::invalid_argument, "picture too large");
    return from_qimage(QImage::fromData(data.data(), int(data.size()), format), format ? format : "image");
}

Result<RgbaImage> decode_png(std::span<const std::uint8_t> data) { return decode_image(data, "PNG"); }
Result<RgbaImage> decode_jpeg(std::span<const std::uint8_t> data) { return decode_image(data, "JPEG"); }

Result<void> apply_still(std::span<std::uint8_t> dst, std::uint32_t width, std::uint32_t height, const Frame& frame) {
    const Rect region = frame.region;
    Result<RgbaImage> picture;
    switch (frame.encoding) {
    case Encoding::Rgba: return blit(dst, width, height, frame.data, region);
    case Encoding::Png: picture = decode_png(frame.data); break;
    case Encoding::Jpeg: picture = decode_jpeg(frame.data); break;
    default: return fail(Errc::unsupported, "not a still encoding");
    }
    if (!picture) return std::unexpected(std::move(picture.error()));
    if (picture->width != region.width || picture->height != region.height)
        return fail(Errc::invalid_argument, std::format("decoded picture is {}x{}, its region is {}x{}", picture->width, picture->height, region.width, region.height));
    return blit(dst, width, height, picture->data, region);
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> png_size(std::span<const std::uint8_t> png) {
    static constexpr std::uint8_t magic[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (png.size() < 24 || std::memcmp(png.data(), magic, 8) != 0 || std::memcmp(png.data() + 12, "IHDR", 4) != 0)
        return std::nullopt;
    return std::pair{be32(png, 16), be32(png, 20)};
}

Result<std::pair<std::uint32_t, std::uint32_t>> image_size(std::span<const std::uint8_t> d) {
    const auto error = [](std::string message) { return fail(Errc::parse, "image: " + std::move(message)); };
    const auto starts = [&](std::string_view s, std::size_t at = 0) {
        return d.size() >= at + s.size() && std::memcmp(d.data() + at, s.data(), s.size()) == 0;
    };
    const auto truncated = [&] { return error("Format error decoding image: unexpected end of header"); };
    if (starts("\x89PNG\r\n\x1a\n")) {
        if (auto size = png_size(d)) return *size;
        return truncated();
    }
    if (starts("\xff\xd8\xff")) {
        std::size_t at = 2;
        while (at + 4 <= d.size()) {
            if (d[at] != 0xff) return error("Format error decoding Jpeg: invalid marker");
            const std::uint8_t marker = d[at + 1];
            if (marker == 0xff) { ++at; continue; }
            if (marker == 0xd8 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) { at += 2; continue; }
            const std::uint32_t len = be16(d, at + 2);
            const bool sof = marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc;
            if (sof) {
                if (at + 9 > d.size()) break;
                return std::pair{be16(d, at + 7), be16(d, at + 5)};
            }
            at += 2 + len;
        }
        return truncated();
    }
    if (starts("GIF87a") || starts("GIF89a")) {
        if (d.size() < 10) return truncated();
        return std::pair{le16(d, 6), le16(d, 8)};
    }
    if (starts("RIFF") && starts("WEBP", 8)) {
        if (starts("VP8 ", 12) && d.size() >= 30) return std::pair{le16(d, 26) & 0x3fff, le16(d, 28) & 0x3fff};
        if (starts("VP8L", 12) && d.size() >= 25) {
            const std::uint32_t bits = le32(d, 21);
            return std::pair{(bits & 0x3fff) + 1, ((bits >> 14) & 0x3fff) + 1};
        }
        if (starts("VP8X", 12) && d.size() >= 30) return std::pair{le24(d, 24) + 1, le24(d, 27) + 1};
        return truncated();
    }
    if (starts("BM")) {
        if (d.size() < 26) return truncated();
        if (le32(d, 14) == 12) return std::pair{le16(d, 18), le16(d, 20)};
        const auto h = static_cast<std::int32_t>(le32(d, 22));
        return std::pair{le32(d, 18), static_cast<std::uint32_t>(h < 0 ? -std::int64_t(h) : h)};
    }
    return error("The image format could not be determined");
}


FrameFeed::FrameFeed(std::size_t backlog) : tx_(std::make_unique<loa::contracts::surface::FrameSender>(backlog)) {}

FrameFeed::~FrameFeed() = default;

std::shared_ptr<FrameReceiver> FrameFeed::subscribe() { return tx_->subscribe(); }

std::size_t FrameFeed::viewers() { return tx_->receiver_count(); }

void FrameFeed::publish(Frame frame) {
    frame.seq = seq_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto shared = std::make_shared<const Frame>(std::move(frame));
    if (shared->keyframe) {
        std::lock_guard lock(mutex_);
        last_key_ = shared;
    }
    // No receivers is fine: nobody is watching right now.
    tx_->send(std::move(shared));
}

bool FrameFeed::republish_keyframe() {
    std::shared_ptr<const Frame> last;
    {
        std::lock_guard lock(mutex_);
        last = last_key_;
    }
    if (!last) return false;
    publish(*last);
    return true;
}

void InputLog::record(std::uint64_t seq, std::uint64_t sent_us) {
    highest_ = std::max(highest_, seq);
    if (entries_.size() == INPUT_HISTORY) entries_.pop_front();
    if (!entries_.empty()) sent_us = std::max(sent_us, entries_.back().first);
    entries_.emplace_back(sent_us, highest_);
}

std::uint64_t InputLog::seq_before(std::uint64_t captured_us) const {
    const auto it = std::ranges::partition_point(entries_, [&](const auto& e) { return e.first <= captured_us; });
    return it == entries_.begin() ? 0 : std::prev(it)->second;
}

} // namespace loa::surfaces
