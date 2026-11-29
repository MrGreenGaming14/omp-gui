#include "wire.hpp"

#include <format>

#include "loa/bus/proto.hpp"

namespace loa::p2p::wire {

Result<> send_frame(SendHalf& tx, std::string_view body) {
    if (body.empty() || body.size() > MAX_FRAME_SIZE)
        return fail(Errc::protocol, std::format("frame of {} bytes is empty or exceeds {}", body.size(), MAX_FRAME_SIZE));
    const auto len = static_cast<std::uint32_t>(body.size());
    Bytes framed{static_cast<std::uint8_t>(len >> 24), static_cast<std::uint8_t>(len >> 16),
                 static_cast<std::uint8_t>(len >> 8), static_cast<std::uint8_t>(len)};
    framed.insert(framed.end(), body.begin(), body.end());
    return tx.write_all(framed);
}

Result<std::optional<std::string>> recv_frame(RecvHalf& rx) {
    std::uint8_t header[4];
    auto first = rx.read(std::span(header, 1));
    if (!first) return std::unexpected(first.error());
    if (*first == 0) return std::optional<std::string>();
    if (auto rest = rx.read_exact(std::span(header + 1, 3)); !rest) return std::unexpected(rest.error());
    const std::size_t len = std::size_t{header[0]} << 24 | std::size_t{header[1]} << 16 | std::size_t{header[2]} << 8 | header[3];
    if (len == 0 || len > MAX_FRAME_SIZE) return fail(Errc::protocol, std::format("invalid frame size: {}", len));
    std::string data(len, '\0');
    if (auto body = rx.read_exact(std::span(reinterpret_cast<std::uint8_t*>(data.data()), len)); !body)
        return std::unexpected(body.error());
    return std::optional(std::move(data));
}

std::string to_wire(const core::Patch& patch) {
    const auto bytes = bus::proto::encode_patch(patch);
    return {bytes.begin(), bytes.end()};
}

Result<core::Patch> patch(std::string_view wire) {
    auto patch = bus::proto::decode_patch(std::span(reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size()));
    if (!patch) return fail(Errc::protocol, bus::proto::to_string(patch.error()));
    return std::move(*patch);
}

} // namespace loa::p2p::wire
