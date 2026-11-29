#pragma once

// Pixel buffers, still codecs, frame fan-out (`FrameFeed`) and the input clock (`InputLog`)
// shared by every pixel surface.

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/runtime/error.hpp"

namespace loa::contracts::surface {
class FrameSender;
class FrameReceiver;
}

namespace loa::surfaces {

using loa::contracts::surface::Bytes;
using loa::contracts::surface::Encoding;
using loa::contracts::surface::Frame;
using loa::contracts::surface::Rect;

using Pixel = std::array<std::uint8_t, 4>;
using loa::contracts::surface::FrameReceiver;


[[nodiscard]] std::optional<std::size_t> rgba_len(std::uint32_t width, std::uint32_t height);
[[nodiscard]] bool region_fits(Rect region, std::uint32_t width, std::uint32_t height);
loa::Result<void> blit(std::span<std::uint8_t> dst, std::uint32_t width, std::uint32_t height,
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
    loa::Result<void> blit(Rect region, std::span<const std::uint8_t> src);
    [[nodiscard]] Bytes crop(Rect region) const;
    void fill(Rect region, Pixel pixel);
    void copy_rect(std::uint32_t src_x, std::uint32_t src_y, Rect region);
    [[nodiscard]] loa::Result<std::vector<std::uint8_t>> to_png() const;

    friend bool operator==(const RgbaImage&, const RgbaImage&) = default;
};

[[nodiscard]] loa::Result<std::vector<std::uint8_t>> encode_png(std::uint32_t width, std::uint32_t height,
                                                                 std::span<const std::uint8_t> rgba);
[[nodiscard]] loa::Result<RgbaImage> decode_png(std::span<const std::uint8_t> data);
[[nodiscard]] loa::Result<RgbaImage> decode_jpeg(std::span<const std::uint8_t> data);

inline constexpr std::array<Encoding, 3> STILL_ENCODINGS = {Encoding::Rgba, Encoding::Png, Encoding::Jpeg};

loa::Result<void> apply_still(std::span<std::uint8_t> dst, std::uint32_t width, std::uint32_t height, const Frame& frame);

[[nodiscard]] std::optional<std::pair<std::uint32_t, std::uint32_t>> png_size(std::span<const std::uint8_t> png);
[[nodiscard]] loa::Result<std::pair<std::uint32_t, std::uint32_t>> image_size(std::span<const std::uint8_t> data);



// How browser tabs are captured; the surface launcher shows the same choice.
enum class CaptureMode : std::uint8_t {
    // Headless Chrome's JPEG screencast.
    Screencast,
    // Headed Chrome on an Xvfb virtual display per tab, captured raw.
    VirtualDisplay,
};

// Inputs remembered for stamping frames captured a little after them.
inline constexpr std::size_t INPUT_HISTORY = 256;

// Numbers frames, keeps the last keyframe for late viewers and fans frames out
// to every viewer of one surface. A viewer more than `backlog` frames behind
// loses the oldest ones (tokio broadcast's `Lagged`).
class FrameFeed {
  public:
    FrameFeed(const asio::any_io_executor& executor, std::size_t backlog);
    ~FrameFeed();
    FrameFeed(const FrameFeed&) = delete;
    FrameFeed& operator=(const FrameFeed&) = delete;

    [[nodiscard]] std::shared_ptr<FrameReceiver> subscribe();
    // Viewers subscribed right now.
    [[nodiscard]] std::size_t viewers();
    // Numbers `frame` (its `seq` is replaced) and sends it to every viewer.
    void publish(Frame frame);
    // Sends the last keyframe again under a new sequence number. Returns false
    // when no keyframe was captured yet.
    bool republish_keyframe();

  private:
    std::unique_ptr<loa::contracts::surface::FrameSender> tx_;
    std::atomic<std::uint64_t> seq_{0};
    std::mutex mutex_;
    std::shared_ptr<const Frame> last_key_;
};

// Remembers when inputs were dispatched, to find the newest input sent before
// a frame was captured.
class InputLog {
  public:
    void record(std::uint64_t seq, std::uint64_t sent_us);
    // Highest seq dispatched at or before `captured_us`, 0 when none is known.
    [[nodiscard]] std::uint64_t seq_before(std::uint64_t captured_us) const;

  private:
    // `(sent_us, highest seq dispatched so far)`, in dispatch order.
    std::deque<std::pair<std::uint64_t, std::uint64_t>> entries_;
    std::uint64_t highest_ = 0;
};

} // namespace loa::surfaces
