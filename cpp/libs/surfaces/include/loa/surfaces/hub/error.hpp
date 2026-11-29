#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>

#include "loa/contracts/surface.hpp"

namespace loa::surfaces::hub {

namespace cs = loa::contracts::surface;

// What the surface hub reports.
class HubError {
  public:
    enum class Kind : std::uint8_t { NoBrowser, Address, NotFound, NoMcp, NoVirtualDisplay, Surface, Other };

    [[nodiscard]] static HubError no_browser() { return {Kind::NoBrowser, {}}; }
    [[nodiscard]] static HubError address(std::string address) { return {Kind::Address, std::move(address)}; }
    [[nodiscard]] static HubError not_found(const cs::SurfaceUri& uri) { return {Kind::NotFound, uri.as_str()}; }
    [[nodiscard]] static HubError no_mcp() { return {Kind::NoMcp, {}}; }
    [[nodiscard]] static HubError no_virtual_display(std::string why) { return {Kind::NoVirtualDisplay, std::move(why)}; }
    [[nodiscard]] static HubError surface(cs::SurfaceError error) {
        HubError out(Kind::Surface, error.message());
        out.surface_ = std::move(error);
        return out;
    }
    // A browser or docs error, by its message.
    [[nodiscard]] static HubError other(std::string message) { return {Kind::Other, std::move(message)}; }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] const std::string& detail() const noexcept { return detail_; }
    [[nodiscard]] std::string message() const;
    // The inner surface error, `NotFound`, else `Backend(message)`.
    [[nodiscard]] cs::SurfaceError to_surface() const;

  private:
    HubError(Kind kind, std::string detail) : kind_(kind), detail_(std::move(detail)) {}

    Kind kind_;
    std::string detail_;
    std::optional<cs::SurfaceError> surface_;
};

template <typename T>
using Result = std::expected<T, HubError>;

} // namespace loa::surfaces::hub
