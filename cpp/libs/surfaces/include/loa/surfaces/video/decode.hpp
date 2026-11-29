#pragma once

#include <cstdint>
#include <memory>
#include <span>

#include "loa/surfaces/pixels.hpp"
#include "loa/surfaces/video/encode.hpp"

namespace loa::surfaces::video {

class VideoDecoder {
  public:
    VideoDecoder();
    ~VideoDecoder();
    VideoDecoder(VideoDecoder&&) noexcept;
    VideoDecoder& operator=(VideoDecoder&&) noexcept;

    [[nodiscard]] bool supports(Encoding encoding) const noexcept { return encoding == Encoding::H264; }
    [[nodiscard]] Result<bool> decode(const Frame& frame, std::span<std::uint8_t> out);
    void reset();

    struct Impl;

  private:
    std::unique_ptr<Impl> impl_;
};

class FrameDecoder {
  public:
    [[nodiscard]] Result<void> apply(const Frame& frame, RgbaImage& canvas);

  private:
    VideoDecoder video_;
};

} // namespace loa::surfaces::video
