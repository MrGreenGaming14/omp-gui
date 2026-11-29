#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/surfaces/vnc/vnc.hpp"

namespace loa::surfaces::vnc {

class CursorWatch {
  public:
    CursorWatch();
    ~CursorWatch();
    CursorWatch(const CursorWatch&) = delete;
    CursorWatch& operator=(const CursorWatch&) = delete;

    [[nodiscard]] std::shared_ptr<const Cursor> current() const;
    [[nodiscard]] std::uint64_t version() const;
    [[nodiscard]] loa::contracts::Awaitable<void> changed(std::uint64_t seen);
    void replace(std::shared_ptr<const Cursor> cursor);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class RfbSurface : public loa::contracts::surface::Surface {
  public:
    [[nodiscard]] static loa::contracts::Awaitable<RfbResult<std::shared_ptr<RfbSurface>>>
    connect(loa::contracts::surface::SurfaceUri uri, RfbEndpoint endpoint, std::shared_ptr<PasswordSource> passwords,
            RfbOptions options);

    ~RfbSurface() override;
    RfbSurface(const RfbSurface&) = delete;
    RfbSurface& operator=(const RfbSurface&) = delete;

    [[nodiscard]] std::shared_ptr<CursorWatch> cursor() const;

    [[nodiscard]] loa::contracts::surface::SurfaceInfo info() const override;
    [[nodiscard]] loa::contracts::surface::Result<std::shared_ptr<loa::contracts::surface::FrameReceiver>>
    frames() override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::surface::Result<void>> request_keyframe() override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::surface::Result<void>>
    input(loa::contracts::surface::InputEvent event) override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::surface::Result<loa::contracts::surface::Document>>
    document() override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::surface::Result<loa::contracts::surface::Bytes>>
    screenshot() override;

    struct Shared;

  private:
    explicit RfbSurface(std::shared_ptr<Shared> shared);
    std::shared_ptr<Shared> shared_;
};

class RfbServer : public loa::contracts::surface::SurfaceServer {
  public:
    RfbServer(std::vector<RfbEndpoint> endpoints, std::shared_ptr<PasswordSource> passwords, RfbOptions options);

    [[nodiscard]] loa::contracts::surface::Result<loa::contracts::surface::SurfaceUri> add_endpoint(RfbEndpoint endpoint);

    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::surface::Result<std::shared_ptr<RfbSurface>>>
    open_rfb(loa::contracts::surface::SurfaceUri uri);

    [[nodiscard]] std::string_view name() const override { return SERVER_NAME; }
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::surface::Result<std::vector<loa::contracts::surface::SurfaceInfo>>>
    list() override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::surface::Result<std::shared_ptr<loa::contracts::surface::Surface>>>
    open(const loa::contracts::surface::SurfaceUri& uri) override;

  private:
    [[nodiscard]] std::shared_ptr<RfbSurface> live(const std::string& name);

    mutable std::mutex mutex_;
    std::vector<RfbEndpoint> endpoints_;
    std::shared_ptr<PasswordSource> passwords_;
    RfbOptions options_;
    std::map<std::string, std::weak_ptr<RfbSurface>> open_;
};

} // namespace loa::surfaces::vnc
