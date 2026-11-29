#pragma once

// The `browser` surface server: each tab is a pixel surface `surface://browser/tab<n>` driven over
// the Chrome DevTools Protocol. Frames come from headless Chrome's JPEG screencast, or (Linux) from
// a headed Chrome on its own Xvfb display captured as raw RGBA.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"

namespace loa::surfaces::browser {

namespace cs = loa::contracts::surface;
namespace json = loa::runtime::json;
using contracts::Awaitable;
using Path = std::filesystem::path;

inline constexpr std::string_view SERVER_NAME = "browser";
inline constexpr std::size_t FRAME_BACKLOG = 8;
inline constexpr std::uint32_t MAX_EDGE = 8192;
inline constexpr std::string_view VIRTUAL_DISPLAY_UNAVAILABLE = "needs Linux (Xvfb)";

struct VirtualDisplayConfig {
    Path xvfb;
    Path socket_dir = "/tmp/.X11-unix"; // where Xvfb puts `X<n>`
    std::uint32_t fps = 60;
    friend bool operator==(const VirtualDisplayConfig&, const VirtualDisplayConfig&) = default;
};
struct Screencast {
    friend bool operator==(const Screencast&, const Screencast&) = default;
};
using CaptureConfig = std::variant<Screencast, VirtualDisplayConfig>;

struct BrowserConfig {
    Path executable; // Chrome, Chromium or chrome-headless-shell
    std::optional<Path> profile_root; // parent of throwaway profiles; none: the temp directory
    bool sandbox = true;
    std::uint32_t width = 1280, height = 720;
    std::uint8_t jpeg_quality = 80;
    CaptureConfig capture = Screencast{};
    std::vector<std::string> extra_args;
    // `$PATH`, the usual install locations and the Playwright cache; `not_found` without one.
    [[nodiscard]] static Result<BrowserConfig> discover();
    friend bool operator==(const BrowserConfig&, const BrowserConfig&) = default;
};

// Every Chrome-like executable that exists, best first: `path_var` entries, fixed install
// locations, then Playwright's cache under `home`, newest first. `headed` skips the headless shell.
[[nodiscard]] std::vector<Path> chrome_candidates(std::optional<std::string_view> path_var, const std::optional<Path>& home, bool headed);
[[nodiscard]] std::optional<Path> find_chrome(std::optional<std::string_view> path_var, const std::optional<Path>& home, bool headed);
// Xvfb on `path_var`; always none off Linux.
[[nodiscard]] std::optional<Path> find_xvfb(std::optional<std::string_view> path_var);

struct PageInfo {
    std::string url, title;
    [[nodiscard]] json::Value to_json() const;
    friend bool operator==(const PageInfo&, const PageInfo&) = default;
};
// A box in surface pixels; parts outside the surface are scrolled out of view.
struct Bounds {
    float x = 0, y = 0, width = 0, height = 0;
    [[nodiscard]] json::Value to_json() const;
    friend bool operator==(const Bounds&, const Bounds&) = default;
};
// One interactive element by accessibility role and name.
struct OutlineNode {
    std::string role, name;
    Bounds bounds;
    bool visible = false;
    [[nodiscard]] json::Value to_json() const;
    friend bool operator==(const OutlineNode&, const OutlineNode&) = default;
};
// Interactive elements of `Accessibility.getFullAXTree` nodes placed with a
// `DOMSnapshot.captureSnapshot` result, in document order.
[[nodiscard]] std::vector<OutlineNode> outline_from(const json::Value& ax_nodes, const json::Value& snapshot, std::uint32_t width,
                                                    std::uint32_t height);

// One CDP call for one surface input; `resize` set instead for a viewport change.
struct Command {
    std::string method;
    json::Value params;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> resize;
};

// Pointer state CDP needs on every mouse event (held buttons, click counts).
class InputMapper {
  public:
    using Clock = std::chrono::steady_clock;
    // None when the input has no effect.
    [[nodiscard]] std::optional<Command> map(const cs::Input& input, Clock::time_point now);

  private:
    std::int64_t held_ = 0;
    std::optional<std::tuple<cs::MouseButton, Clock::time_point, float, float>> last_press_;
    std::int64_t click_count_ = 0;
};

// `Input.dispatchKeyEvent` params for a DOM key on the US layout.
[[nodiscard]] json::Value key_event(std::string_view key, std::string_view code, bool pressed, cs::Modifiers modifiers);

class Instance;

class Tab final : public cs::Surface {
  public:
    struct Impl;
    explicit Tab(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
    ~Tab() override;
    [[nodiscard]] const cs::SurfaceUri& uri() const;
    // Loads `url` and waits for the load event.
    [[nodiscard]] Awaitable<Result<PageInfo>> navigate(std::string url);
    [[nodiscard]] Awaitable<Result<PageInfo>> page_info();
    [[nodiscard]] Awaitable<Result<std::string>> page_text();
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

class BrowserServer final : public cs::SurfaceServer {
  public:
    // Screencast mode launches the shared headless Chrome now; display mode one per tab.
    [[nodiscard]] static Awaitable<Result<std::shared_ptr<BrowserServer>>> launch(BrowserConfig config);
    ~BrowserServer() override;
    [[nodiscard]] const BrowserConfig& config() const { return config_; }
    [[nodiscard]] Awaitable<Result<std::shared_ptr<Tab>>> open_tab(std::string url);
    [[nodiscard]] Result<std::shared_ptr<Tab>> tab(const cs::SurfaceUri& uri) const;
    [[nodiscard]] std::vector<std::shared_ptr<Tab>> tabs() const;
    [[nodiscard]] Awaitable<Result<void>> close_tab(cs::SurfaceUri uri);
    // Closes every tab and browser; later `open_tab` calls fail with `closed`.
    [[nodiscard]] Awaitable<Result<void>> shutdown();
    [[nodiscard]] std::string_view name() const override { return SERVER_NAME; }
    [[nodiscard]] Awaitable<cs::Result<std::vector<cs::SurfaceInfo>>> list() override;
    [[nodiscard]] Awaitable<cs::Result<std::shared_ptr<cs::Surface>>> open(const cs::SurfaceUri& uri) override;

  private:
    BrowserServer(BrowserConfig config, std::shared_ptr<Instance> shared);
    [[nodiscard]] Awaitable<Result<std::shared_ptr<Tab>>> open_page(cs::SurfaceUri uri);
    [[nodiscard]] Awaitable<Result<void>> close(std::shared_ptr<Tab> tab);

    BrowserConfig config_;
    std::shared_ptr<Instance> shared_; // the headless browser all tabs share, in screencast mode
    mutable std::mutex mutex_;
    std::map<std::uint64_t, std::shared_ptr<Tab>> tabs_;
    std::atomic<std::uint64_t> next_{0};
    std::atomic<bool> closed_{false};
};

} // namespace loa::surfaces::browser
