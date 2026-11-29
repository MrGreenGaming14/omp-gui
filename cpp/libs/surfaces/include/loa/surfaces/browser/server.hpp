#pragma once

// The `browser` surface server: each tab is a pixel surface
// `surface://browser/tab<n>` driven over CDP. Frames come from headless
// Chrome's screencast or a headed Chrome on an Xvfb display captured raw.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/surfaces/browser/chrome.hpp"
#include "loa/surfaces/browser/error.hpp"
#include "loa/surfaces/browser/structured.hpp"

namespace loa::surfaces::browser {

namespace cs = loa::contracts::surface;
using loa::contracts::Awaitable;

// Frames a slow viewer may fall behind before it loses the oldest.
inline constexpr std::size_t FRAME_BACKLOG = 8;
inline constexpr std::string_view SERVER_NAME = "browser";

class Instance;

class Tab : public cs::Surface {
  public:
    struct Impl;
    explicit Tab(std::shared_ptr<Impl> impl);
    ~Tab() override;

    [[nodiscard]] const cs::SurfaceUri& uri() const;
    // Loads `url` and waits for the load event.
    [[nodiscard]] Awaitable<Result<PageInfo>> navigate(std::string url);
    // Current URL and title; also updates the surface's name.
    [[nodiscard]] Awaitable<Result<PageInfo>> page_info();
    [[nodiscard]] Awaitable<Result<std::string>> page_text();
    // Interactive elements with role, name and box in surface coordinates.
    [[nodiscard]] Awaitable<Result<std::vector<OutlineNode>>> outline();

    [[nodiscard]] cs::SurfaceInfo info() const override;
    [[nodiscard]] cs::Result<std::shared_ptr<cs::FrameReceiver>> frames() override;
    [[nodiscard]] Awaitable<cs::Result<void>> request_keyframe() override;
    [[nodiscard]] Awaitable<cs::Result<void>> input(cs::InputEvent event) override;
    [[nodiscard]] Awaitable<cs::Result<cs::Document>> document() override;
    [[nodiscard]] Awaitable<cs::Result<cs::Bytes>> screenshot() override;

    [[nodiscard]] Impl& impl() const { return *impl_; }

  private:
    std::shared_ptr<Impl> impl_;
};

class BrowserServer : public cs::SurfaceServer {
  public:
    // In screencast mode this launches headless Chrome now; in display mode
    // each tab gets its own display and browser.
    [[nodiscard]] static Awaitable<Result<std::shared_ptr<BrowserServer>>> launch(BrowserConfig config);
    ~BrowserServer() override;

    [[nodiscard]] const BrowserConfig& config() const { return config_; }
    [[nodiscard]] Awaitable<Result<std::shared_ptr<Tab>>> open_tab(std::string url);
    [[nodiscard]] Result<std::shared_ptr<Tab>> tab(const cs::SurfaceUri& uri) const;
    // Open tabs in the order they were opened.
    [[nodiscard]] std::vector<std::shared_ptr<Tab>> tabs() const;
    [[nodiscard]] Awaitable<Result<void>> close_tab(cs::SurfaceUri uri);
    [[nodiscard]] Awaitable<std::vector<std::uint32_t>> process_ids() const;
    // Closes every tab and browser; later `open_tab` calls fail with `closed`.
    [[nodiscard]] Awaitable<Result<void>> shutdown();

    [[nodiscard]] std::string_view name() const override { return SERVER_NAME; }
    [[nodiscard]] Awaitable<cs::Result<std::vector<cs::SurfaceInfo>>> list() override;
    [[nodiscard]] Awaitable<cs::Result<std::shared_ptr<cs::Surface>>> open(const cs::SurfaceUri& uri) override;

  private:
    BrowserServer(BrowserConfig config, std::shared_ptr<Instance> shared);

    [[nodiscard]] Awaitable<Result<std::shared_ptr<Tab>>> open_page(cs::SurfaceUri uri);
    [[nodiscard]] bool shares(const Tab& tab) const;
    [[nodiscard]] Awaitable<void> close(std::shared_ptr<Tab> tab);

    BrowserConfig config_;
    // The headless browser all tabs share, in screencast mode.
    std::shared_ptr<Instance> shared_;
    mutable std::mutex mutex_;
    std::map<std::uint64_t, std::shared_ptr<Tab>> tabs_;
    std::atomic<std::uint64_t> next_{0};
    std::atomic<bool> closed_{false};
};

} // namespace loa::surfaces::browser
