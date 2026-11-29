#pragma once

// BLAKE3 for single-chunk inputs (at most 1024 bytes): all the iroh relay
// handshake needs (`blake3::derive_key` over a 16-byte challenge).

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace loa::p2p::quic {

using Digest = std::array<std::uint8_t, 32>;

// `blake3::hash(input)`; `input` is at most 1024 bytes.
[[nodiscard]] Digest blake3_hash(std::span<const std::uint8_t> input);
// `blake3::derive_key(context, material)`; both at most 1024 bytes.
[[nodiscard]] Digest blake3_derive_key(std::string_view context, std::span<const std::uint8_t> material);

} // namespace loa::p2p::quic
