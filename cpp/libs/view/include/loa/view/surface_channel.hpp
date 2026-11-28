#pragma once

// The frame broadcast of a pixel surface, for viewers that read frames. Includes Asio: only
// include it from `.cpp` files.

#include "loa/contracts/surface_channel.hpp"
#include "loa/view/surface.hpp"

namespace loa::view::surface {

using loa::contracts::surface::FrameSender;

} // namespace loa::view::surface
