#pragma once

// `omp/surface/1` basics shared by the public headers; the messages are the
// protobuf-lite classes generated from proto/surface.proto (private to the lib).

#include <cstdint>
#include <string_view>
#include <vector>

#include "loa/contracts/surface.hpp"

namespace loa::surfaces::pb {
class StreamMessage;
} // namespace loa::surfaces::pb

namespace loa::surfaces::proto {

using Bytes = std::vector<std::uint8_t>;

// Minor revision within the ALPN's major version.
inline constexpr std::uint32_t VERSION = 1;

// The enumerator's name, as Rust's `Debug` prints it.
[[nodiscard]] inline std::string_view encoding_name(contracts::surface::Encoding e) noexcept {
    static constexpr std::string_view NAMES[]{"Rgba", "Jpeg", "Png", "H264", "Hevc"};
    return NAMES[static_cast<std::size_t>(e)];
}

} // namespace loa::surfaces::proto
