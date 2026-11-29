#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "loa/contracts/surface.hpp"
#include "loa/runtime/json.hpp"

namespace loa::surfaces::hub {

namespace cs = loa::contracts::surface;

inline constexpr std::string_view META_KEY = "omp/surface";

[[nodiscard]] loa::runtime::json::Value resource(const cs::SurfaceInfo& info);

[[nodiscard]] std::expected<std::optional<cs::SurfaceInfo>, std::string> parse_resource(const loa::runtime::json::Value& resource);

} // namespace loa::surfaces::hub
