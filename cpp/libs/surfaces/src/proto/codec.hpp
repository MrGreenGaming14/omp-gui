#pragma once

// Contract <-> wire conversions for the generated `omp/surface/1` messages.

#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "loa/contracts/surface.hpp"
#include "loa/surfaces/proto/error.hpp"
#include "loa/surfaces/proto/wire.hpp"
#include "surface.pb.h"

namespace loa::surfaces::proto {

// Wire enums number the contract enumerators from 1; 0 is `Unspecified`.
[[nodiscard]] std::int32_t encoding_to_wire(contracts::surface::Encoding value) noexcept;
[[nodiscard]] std::optional<contracts::surface::Encoding> encoding_from_wire(std::int32_t value) noexcept;
[[nodiscard]] bool is_video(contracts::surface::Encoding encoding) noexcept;

void stream_info_to_wire(pb::StreamInfoMsg& out, const contracts::surface::StreamInfo& stream);
[[nodiscard]] std::optional<contracts::surface::StreamInfo> stream_info_from_wire(const pb::StreamInfoMsg& msg);
void surface_info_to_wire(pb::SurfaceInfoMsg& out, const contracts::surface::SurfaceInfo& info);
[[nodiscard]] Result<contracts::surface::SurfaceInfo> surface_info_from_wire(const pb::SurfaceInfoMsg& msg);

void frame_header(pb::FrameHeader& out, const contracts::surface::Frame& frame);
// `nullopt` for an unknown encoding.
[[nodiscard]] std::optional<contracts::surface::Frame> into_frame(const pb::FrameHeader& header, std::string_view data);

void input_msg(pb::InputMsg& out, const contracts::surface::InputEvent& event);
// `nullopt` without a kind or with an unknown button.
[[nodiscard]] std::optional<contracts::surface::InputEvent> into_event(const pb::InputMsg& msg);

// A stream message whose body `fill` sets.
template <typename F>
[[nodiscard]] pb::StreamMessage message(F&& fill) {
    pb::StreamMessage msg;
    fill(msg);
    return msg;
}

[[nodiscard]] inline pb::StreamMessage close_message(std::string reason) {
    return message([&](pb::StreamMessage& m) { m.mutable_close()->set_reason(std::move(reason)); });
}

// CRC-32 (IEEE) of a whole document.
[[nodiscard]] std::uint32_t crc32_of(std::span<const std::uint8_t> data);

// Varint length prefix, then the message.
void encode_length_delimited(Bytes& out, const pb::StreamMessage& msg);

template <typename M>
[[nodiscard]] Bytes encode_to_vec(const M& msg) {
    Bytes out(msg.ByteSizeLong());
    msg.SerializeWithCachedSizesToArray(out.data());
    return out;
}

// Decoding errors are `ErrorCode::parse`.
template <typename M>
[[nodiscard]] std::expected<M, loa::Error> decode(std::span<const std::uint8_t> bytes) {
    M msg;
    if (!msg.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())))
        return std::unexpected(loa::Error(ErrorCode::parse, "proto: malformed " + msg.GetTypeName()));
    return msg;
}

} // namespace loa::surfaces::proto
