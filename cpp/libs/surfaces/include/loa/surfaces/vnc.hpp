#pragma once

// VM screens over RFB 3.3/3.7/3.8: None or VNC authentication, Raw/CopyRect/RRE/Hextile/ZRLE,
// the cursor and desktop-size pseudo encodings, pointer and keyboard input. A lost connection
// reconnects with backoff while the surface stays open.

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/runtime/error.hpp"

namespace loa::surfaces::vnc {

namespace cs = loa::contracts::surface;

inline constexpr std::string_view SERVER_NAME = "vm";

// The VNC password of an endpoint, asked for when the server wants VNC authentication.
using Passwords = std::function<std::optional<std::string>(std::string_view endpoint)>;

struct Endpoint {
    std::string name;
    std::string address; // host:port, IPv6 hosts in brackets
    friend bool operator==(const Endpoint&, const Endpoint&) = default;
};

struct Options {
    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds backoff_initial{250};
    std::chrono::milliseconds backoff_max{30'000};
    float scroll_step = 40.0F; // pixels of scroll per wheel click
    std::size_t frame_capacity = 16;
    bool shared = true;
};

struct Cursor {
    std::uint32_t hotspot_x = 0, hotspot_y = 0, width = 0, height = 0;
    std::vector<std::uint8_t> rgba;
    friend bool operator==(const Cursor&, const Cursor&) = default;
};

// The RFB version a server banner offers (3, 7 or 8).
[[nodiscard]] Result<std::uint32_t> parse_version(std::span<const std::uint8_t> banner);
// The DES answer to a VNC authentication challenge.
[[nodiscard]] std::array<std::uint8_t, 16> vnc_response(std::span<const std::uint8_t> password, const std::array<std::uint8_t, 16>& challenge);
// The X11 keysym of a DOM `key`/`code` pair.
[[nodiscard]] std::optional<std::uint32_t> keysym(std::string_view key, std::string_view code);

class RfbSurface final : public cs::Surface {
  public:
    [[nodiscard]] static contracts::Awaitable<Result<std::shared_ptr<RfbSurface>>> connect(cs::SurfaceUri uri, Endpoint endpoint,
                                                                                          Passwords passwords, Options options);
    ~RfbSurface() override;

    // The latest cursor shape the server sent.
    [[nodiscard]] std::shared_ptr<const Cursor> cursor() const;
    [[nodiscard]] cs::SurfaceInfo info() const override;
    [[nodiscard]] cs::Result<std::shared_ptr<cs::FrameReceiver>> frames() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<void>> request_keyframe() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<void>> input(cs::InputEvent event) override;
    [[nodiscard]] contracts::Awaitable<cs::Result<cs::Document>> document() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<cs::Bytes>> screenshot() override;
    struct Shared;

  private:
    explicit RfbSurface(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}
    std::shared_ptr<Shared> shared_;
};

// The `vm` surface server: one surface per endpoint, connected on first open.
class RfbServer final : public cs::SurfaceServer {
  public:
    RfbServer(std::vector<Endpoint> endpoints, Passwords passwords, Options options)
        : endpoints_(std::move(endpoints)), passwords_(std::move(passwords)), options_(options) {}

    [[nodiscard]] cs::Result<cs::SurfaceUri> add_endpoint(Endpoint endpoint);
    [[nodiscard]] contracts::Awaitable<cs::Result<std::shared_ptr<RfbSurface>>> open_rfb(cs::SurfaceUri uri);
    [[nodiscard]] std::string_view name() const override { return SERVER_NAME; }
    [[nodiscard]] contracts::Awaitable<cs::Result<std::vector<cs::SurfaceInfo>>> list() override;
    [[nodiscard]] contracts::Awaitable<cs::Result<std::shared_ptr<cs::Surface>>> open(const cs::SurfaceUri& uri) override;

  private:
    [[nodiscard]] std::shared_ptr<RfbSurface> live(const std::string& name);
    std::mutex mutex_;
    std::vector<Endpoint> endpoints_;
    Passwords passwords_;
    Options options_;
    std::map<std::string, std::weak_ptr<RfbSurface>> open_;
};

} // namespace loa::surfaces::vnc
