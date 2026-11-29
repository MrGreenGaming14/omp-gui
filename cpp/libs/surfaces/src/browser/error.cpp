#include "loa/surfaces/browser/error.hpp"

#include <array>
#include <string_view>

namespace loa::surfaces::browser {

namespace cs = loa::contracts::surface;

std::string BrowserError::message() const {
    static constexpr std::array<std::string_view, 9> PREFIX = {
        "no Chrome or Chromium executable found", "browser configuration: ", "chrome devtools protocol: ", "io: ",
        "virtual display: ", "x11: ", "page script: ", "no tab ", "the browser is shut down"};
    return std::string(PREFIX[std::size_t(kind_)]) + detail_;
}

cs::SurfaceError BrowserError::to_surface() const {
    if (kind_ == Kind::Closed) return cs::SurfaceError::closed();
    if (kind_ == Kind::NotFound) {
        if (auto uri = cs::SurfaceUri::parse(detail_)) return cs::SurfaceError::not_found(*uri);
    }
    return cs::SurfaceError::backend(message());
}

} // namespace loa::surfaces::browser
