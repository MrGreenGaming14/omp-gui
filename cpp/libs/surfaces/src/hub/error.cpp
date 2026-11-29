#include "loa/surfaces/hub/error.hpp"

namespace loa::surfaces::hub {

std::string HubError::message() const {
    switch (kind_) {
        case Kind::NoBrowser:
            return "no Chrome or Chromium is installed (looked on PATH, in the usual install locations and in "
                   "~/.cache/ms-playwright)";
        case Kind::Address: return "`" + detail_ + "` isn't a host:port address";
        case Kind::NotFound: return "no surface " + detail_;
        case Kind::NoMcp: return "the MCP servers aren't connected";
        case Kind::NoVirtualDisplay: return "the virtual display can't run here: " + detail_;
        default: return detail_;
    }
}

cs::SurfaceError HubError::to_surface() const {
    if (surface_) return *surface_;
    if (kind_ == Kind::NotFound) {
        if (auto uri = cs::SurfaceUri::parse(detail_)) return cs::SurfaceError::not_found(*uri);
    }
    return cs::SurfaceError::backend(message());
}

} // namespace loa::surfaces::hub
