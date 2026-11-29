#pragma once

#include "loa/contracts/surface.hpp"
#include "loa/core/patch.hpp"

namespace loa::surfaces::hub {

class Origin;

namespace dom {

[[nodiscard]] core::Draft opened(core::NodeId parent, const loa::contracts::surface::SurfaceInfo& info, const Origin& origin);

[[nodiscard]] core::Draft closed(core::NodeId node);

} // namespace dom
} // namespace loa::surfaces::hub
