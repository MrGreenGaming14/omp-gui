#pragma once

#include <cstdint>
#include <memory>
#include <span>

#include "loa/surfaces/docs/format.hpp"

namespace loa::surfaces::docs::images {

[[nodiscard]] Result<std::unique_ptr<Paged>> open(Format format, std::span<const std::uint8_t> bytes);

[[nodiscard]] Rgba resize_triangle(const Rgba& image, std::uint32_t width, std::uint32_t height);

} // namespace loa::surfaces::docs::images
