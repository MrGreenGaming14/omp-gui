#include "quic/blake3.hpp"

#include <bit>
#include <cassert>
#include <cstring>

namespace loa::p2p::quic {
namespace {

using Words = std::array<std::uint32_t, 8>;

constexpr Words IV{0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A, 0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19};
constexpr std::uint32_t CHUNK_START = 1, CHUNK_END = 2, ROOT = 8, DERIVE_KEY_CONTEXT = 32, DERIVE_KEY_MATERIAL = 64;
constexpr std::array<std::uint8_t, 16> PERMUTATION{2, 6, 3, 10, 7, 0, 4, 13, 1, 11, 12, 5, 9, 14, 15, 8};

void g(std::array<std::uint32_t, 16>& s, int a, int b, int c, int d, std::uint32_t x, std::uint32_t y) {
    s[a] = s[a] + s[b] + x;
    s[d] = std::rotr(s[d] ^ s[a], 16);
    s[c] = s[c] + s[d];
    s[b] = std::rotr(s[b] ^ s[c], 12);
    s[a] = s[a] + s[b] + y;
    s[d] = std::rotr(s[d] ^ s[a], 8);
    s[c] = s[c] + s[d];
    s[b] = std::rotr(s[b] ^ s[c], 7);
}

// The compression function, keeping the first 8 output words (the chaining value).
Words compress(const Words& cv, const std::array<std::uint32_t, 16>& block, std::uint32_t len, std::uint32_t flags) {
    std::array<std::uint32_t, 16> s{cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
                                    IV[0], IV[1], IV[2], IV[3], 0,     0,     len,   flags};
    auto m = block;
    for (int round = 0; round < 7; ++round) {
        g(s, 0, 4, 8, 12, m[0], m[1]);
        g(s, 1, 5, 9, 13, m[2], m[3]);
        g(s, 2, 6, 10, 14, m[4], m[5]);
        g(s, 3, 7, 11, 15, m[6], m[7]);
        g(s, 0, 5, 10, 15, m[8], m[9]);
        g(s, 1, 6, 11, 12, m[10], m[11]);
        g(s, 2, 7, 8, 13, m[12], m[13]);
        g(s, 3, 4, 9, 14, m[14], m[15]);
        std::array<std::uint32_t, 16> permuted;
        for (std::size_t i = 0; i < 16; ++i) permuted[i] = m[PERMUTATION[i]];
        m = permuted;
    }
    Words out;
    for (std::size_t i = 0; i < 8; ++i) out[i] = s[i] ^ s[i + 8];
    return out;
}

// One chunk (counter 0) under `key` with `flags`, as the root.
Words chunk(const Words& key, std::span<const std::uint8_t> input, std::uint32_t flags) {
    assert(input.size() <= 1024);
    Words cv = key;
    const std::size_t blocks = input.empty() ? 1 : (input.size() + 63) / 64;
    for (std::size_t i = 0; i < blocks; ++i) {
        std::array<std::uint8_t, 64> bytes{};
        const std::size_t len = std::min<std::size_t>(64, input.size() - i * 64);
        if (len) std::memcpy(bytes.data(), input.data() + i * 64, len);
        std::array<std::uint32_t, 16> block;
        for (std::size_t w = 0; w < 16; ++w)
            block[w] = std::uint32_t(bytes[4 * w]) | std::uint32_t(bytes[4 * w + 1]) << 8 |
                       std::uint32_t(bytes[4 * w + 2]) << 16 | std::uint32_t(bytes[4 * w + 3]) << 24;
        std::uint32_t f = flags;
        if (i == 0) f |= CHUNK_START;
        if (i + 1 == blocks) f |= CHUNK_END | ROOT;
        cv = compress(cv, block, static_cast<std::uint32_t>(len), f);
    }
    return cv;
}

Digest bytes_of(const Words& w) {
    Digest out;
    for (std::size_t i = 0; i < 8; ++i)
        for (std::size_t b = 0; b < 4; ++b) out[4 * i + b] = static_cast<std::uint8_t>(w[i] >> (8 * b));
    return out;
}

} // namespace

Digest blake3_hash(std::span<const std::uint8_t> input) { return bytes_of(chunk(IV, input, 0)); }

Digest blake3_derive_key(std::string_view context, std::span<const std::uint8_t> material) {
    const auto ctx = chunk(IV, {reinterpret_cast<const std::uint8_t*>(context.data()), context.size()}, DERIVE_KEY_CONTEXT);
    return bytes_of(chunk(ctx, material, DERIVE_KEY_MATERIAL));
}

} // namespace loa::p2p::quic
