#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/surfaces/hub/error.hpp"
#include "loa/surfaces/video/live.hpp"

namespace loa::surfaces::hub {

struct Opened;

struct VideoConfig {
    bool enabled = true;
    std::optional<video::FfmpegConfig> ffmpeg;
    std::shared_ptr<const video::LiveVideo> encoders;

    [[nodiscard]] static VideoConfig discover();
};

class RemoteVideo {
  public:
    explicit RemoteVideo(const VideoConfig& config);

    [[nodiscard]] loa::contracts::Awaitable<std::shared_ptr<const video::LiveVideo>> encoders();

    [[nodiscard]] bool enabled() const noexcept { return enabled_.load(std::memory_order_acquire); }
    [[nodiscard]] loa::contracts::Awaitable<void> set_enabled(bool enabled);

    [[nodiscard]] loa::contracts::Awaitable<Result<std::shared_ptr<cs::Surface>>> surface(Opened opened);
    void forget(const cs::SurfaceUri* uri);

  private:
    [[nodiscard]] std::shared_ptr<video::VideoSurface> coded(const cs::SurfaceUri& uri) const;

    std::optional<video::FfmpegConfig> ffmpeg_;
    mutable std::mutex mutex_;
    std::shared_ptr<const video::LiveVideo> encoders_;
    std::atomic<bool> enabled_;
    std::vector<std::pair<cs::SurfaceUri, std::shared_ptr<video::VideoSurface>>> videos_;
};

} // namespace loa::surfaces::hub
