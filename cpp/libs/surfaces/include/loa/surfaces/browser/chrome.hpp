#pragma once

// Browser configuration and discovery of Chrome and Xvfb executables.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/surfaces/browser/error.hpp"

namespace loa::surfaces::browser {

using Path = std::filesystem::path;

// Headed Chrome on its own Xvfb display per tab, captured as raw RGBA.
struct VirtualDisplayConfig {
    Path xvfb;
    // Directory holding the X server sockets (`X<n>`).
    Path socket_dir = "/tmp/.X11-unix";
    // Upper bound on captures per second.
    std::uint32_t fps = 60;

    [[nodiscard]] static VirtualDisplayConfig make(Path xvfb) { return {std::move(xvfb)}; }
    friend bool operator==(const VirtualDisplayConfig&, const VirtualDisplayConfig&) = default;
};

// Headless Chrome, frames from `Page.startScreencast` as JPEG.
struct Screencast {
    friend bool operator==(const Screencast&, const Screencast&) = default;
};

using CaptureConfig = std::variant<Screencast, VirtualDisplayConfig>;

struct BrowserConfig {
    // Chrome, Chromium or chrome-headless-shell.
    Path executable;
    // Parent of the throwaway profile directories; empty uses the temp directory.
    std::optional<Path> profile_root;
    // Turn off only where it cannot run (tests, containers).
    bool sandbox = true;
    std::uint32_t width = 1280;
    std::uint32_t height = 720;
    std::uint8_t jpeg_quality = 80;
    CaptureConfig capture = Screencast{};
    // Passed to Chrome after the built in flags.
    std::vector<std::string> extra_args;

    [[nodiscard]] static BrowserConfig make(Path executable) {
        BrowserConfig config;
        config.executable = std::move(executable);
        return config;
    }
    // Looks on `$PATH`, the usual install locations and the Playwright cache.
    [[nodiscard]] static Result<BrowserConfig> discover();

    friend bool operator==(const BrowserConfig&, const BrowserConfig&) = default;
};

using Env = std::function<std::optional<std::string>(std::string_view)>;

// Every Chrome-like executable that exists, best first: `path_var` (a `$PATH`
// value), fixed install locations, then Playwright's cache under `home`, newest
// first. `headed` leaves out chrome-headless-shell.
[[nodiscard]] std::vector<Path> chrome_candidates(std::optional<std::string_view> path_var, const std::optional<Path>& home,
                                                  bool headed);
[[nodiscard]] std::vector<Path> chrome_candidates_with(std::optional<std::string_view> path_var,
                                                       const std::optional<Path>& home, bool headed, const Env& env);
[[nodiscard]] std::optional<Path> find_chrome(std::optional<std::string_view> path_var, const std::optional<Path>& home,
                                              bool headed);

inline constexpr std::string_view VIRTUAL_DISPLAY_UNAVAILABLE = "needs Linux (Xvfb)";

// Xvfb on the search path in `path_var`. Always empty off Linux.
[[nodiscard]] std::optional<Path> find_xvfb(std::optional<std::string_view> path_var);

} // namespace loa::surfaces::browser
