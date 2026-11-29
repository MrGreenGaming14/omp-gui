#pragma once

// Live H.264/HEVC for network viewers: openh264 in software, ffmpeg hardware encoders when they
// probe working, and `VideoSurface`, which recodes a pixel surface's frames as video.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/runtime/error.hpp"
#include "loa/surfaces/pixels.hpp"

namespace loa::contracts::surface {
class FrameSender;
}

namespace loa::surfaces::video {

namespace cs = contracts::surface;

inline constexpr std::uint32_t FPS = 60;
inline constexpr std::uint32_t KEYFRAME_INTERVAL = 600;
inline constexpr std::uint8_t QP = 26;
inline constexpr std::string_view SOURCE = "source"; // `StreamInfo::encoder` when frames pass through uncoded

enum class Codec : std::uint8_t { H264, Hevc };
enum class Accel : std::uint8_t { Vaapi, Nvenc, Qsv, V4l2M2m, Software };
[[nodiscard]] constexpr bool is_hardware(Accel accel) noexcept { return accel != Accel::Software; }

struct EncoderInfo {
    std::string name; // "openh264" or "ffmpeg <encoder>"
    Codec codec = Codec::H264;
    Accel accel = Accel::Software;
    friend bool operator==(const EncoderInfo&, const EncoderInfo&) = default;
};

struct ProbeResult {
    EncoderInfo info;
    std::optional<std::string> error;
    [[nodiscard]] bool works() const noexcept { return !error; }
    friend bool operator==(const ProbeResult&, const ProbeResult&) = default;
};

struct FfmpegConfig {
    std::filesystem::path binary;
    [[nodiscard]] static std::optional<FfmpegConfig> discover();
};

[[nodiscard]] cs::StreamInfo stream_info(const EncoderInfo& info);
[[nodiscard]] bool is_keyframe(Codec codec, std::span<const std::uint8_t> access_unit);

struct AccessUnit {
    Bytes data;
    bool keyframe = false;
};

// One running encoder: RGBA pictures of a fixed size in, Annex B access units out.
class Encoder {
  public:
    virtual ~Encoder() = default;
    [[nodiscard]] virtual Result<AccessUnit> encode(std::span<const std::uint8_t> rgba, bool keyframe) = 0;
};

// The encoders found on this machine; software H.264 always works.
class LiveVideo {
  public:
    [[nodiscard]] static LiveVideo probe(std::optional<FfmpegConfig> ffmpeg);
    [[nodiscard]] static LiveVideo with_probed(std::optional<FfmpegConfig> ffmpeg, std::vector<ProbeResult> probed);
    [[nodiscard]] const std::vector<ProbeResult>& encoders() const noexcept { return probed_; }
    // A working hardware encoder for the first accepted codec, else software H.264.
    [[nodiscard]] std::optional<EncoderInfo> choose(std::span<const cs::Encoding> accepted) const;
    [[nodiscard]] Result<std::unique_ptr<Encoder>> open(const EncoderInfo& info, std::uint32_t width, std::uint32_t height) const;

  private:
    std::optional<FfmpegConfig> ffmpeg_;
    std::vector<ProbeResult> probed_;
};

// openh264 decoding to RGBA; whole-picture H.264 frames only.
class VideoDecoder {
  public:
    VideoDecoder();
    ~VideoDecoder();
    VideoDecoder(VideoDecoder&&) noexcept;
    VideoDecoder& operator=(VideoDecoder&&) noexcept;
    [[nodiscard]] bool supports(cs::Encoding encoding) const noexcept { return encoding == cs::Encoding::H264; }
    // False when the access unit held no picture yet.
    [[nodiscard]] Result<bool> decode(const cs::Frame& frame, std::span<std::uint8_t> out);
    void reset();
    struct Impl;

  private:
    std::unique_ptr<Impl> impl_;
};

// Re-codes `inner`'s frames as video while a viewer watches and video is enabled; otherwise
// frames pass through. Hardware encoders are opened off the frame thread, bridged by software.
class VideoSurface final : public cs::Surface {
  public:
    [[nodiscard]] static cs::Result<std::shared_ptr<VideoSurface>> make(std::shared_ptr<cs::Surface> inner,
                                                                        std::shared_ptr<const LiveVideo> live, bool enabled,
                                                                        const asio::any_io_executor& executor);
    ~VideoSurface() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<std::optional<cs::StreamInfo>>> set_video(bool enabled);

    [[nodiscard]] cs::SurfaceInfo info() const override { return inner_->info(); }
    [[nodiscard]] cs::Result<std::shared_ptr<cs::FrameReceiver>> frames() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<void>> request_keyframe() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<void>> input(cs::InputEvent event) override;
    [[nodiscard]] contracts::Awaitable<cs::Result<cs::Document>> document() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<cs::Bytes>> screenshot() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<std::optional<cs::StreamInfo>>> negotiate(std::vector<cs::Encoding> accepted) override;
    [[nodiscard]] std::optional<cs::StreamInfo> stream() const override;
    struct Shared;

  private:
    VideoSurface() = default;
    std::shared_ptr<cs::Surface> inner_;
    std::shared_ptr<Shared> shared_;
    std::shared_ptr<cs::FrameSender> frames_;
    std::thread worker_;
};

} // namespace loa::surfaces::video
