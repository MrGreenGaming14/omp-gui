#pragma once

#include <memory>
#include <string>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"
#include "loa/mcp/manager.hpp"

namespace loa::surfaces::hub {

namespace cs = loa::contracts::surface;

class McpSurface final : public cs::Surface {
  public:
    McpSurface(mcp::Manager manager, std::string server, cs::SurfaceInfo info, const asio::any_io_executor& executor);
    ~McpSurface() override;
    McpSurface(const McpSurface&) = delete;
    McpSurface& operator=(const McpSurface&) = delete;

    [[nodiscard]] cs::SurfaceInfo info() const override;
    [[nodiscard]] cs::Result<std::shared_ptr<cs::FrameReceiver>> frames() override;
    [[nodiscard]] loa::contracts::Awaitable<cs::Result<void>> request_keyframe() override;
    [[nodiscard]] loa::contracts::Awaitable<cs::Result<void>> input(cs::InputEvent event) override;
    [[nodiscard]] loa::contracts::Awaitable<cs::Result<cs::Document>> document() override;
    [[nodiscard]] loa::contracts::Awaitable<cs::Result<cs::Bytes>> screenshot() override;

    struct Shared;

  private:
    [[nodiscard]] cs::Result<cs::SurfaceInfo> in_mode(cs::SurfaceMode mode) const;

    std::shared_ptr<Shared> shared_;
};

} // namespace loa::surfaces::hub
