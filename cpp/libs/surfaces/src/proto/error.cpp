#include "loa/surfaces/proto/error.hpp"

#include <format>

#include "loa/surfaces/proto/fragment.hpp"

namespace loa::surfaces::proto {

std::string DatagramError::message() const {
    switch (kind_) {
    case Kind::TooLarge: return std::format("datagram of {} bytes exceeds the {} byte limit", len_, max_);
    case Kind::Unsupported: return "the connection does not carry datagrams";
    case Kind::Closed: break;
    }
    return "the connection is closed";
}

ProtoError::ProtoError(contracts::surface::SurfaceError e) : kind_(Kind::Surface), text_(e.message()), surface_(std::move(e)) {}
ProtoError::ProtoError(DatagramError e) : kind_(Kind::Datagram), text_("datagram: " + e.message()), datagram_(e) {}

ProtoError ProtoError::too_large(std::uint64_t len, std::uint64_t max) {
    return {Kind::TooLarge, std::format("{} bytes exceed the {} byte limit", len, max)};
}

ProtoError ProtoError::datagram_too_small(std::size_t max_datagram) {
    return {Kind::DatagramTooSmall, std::format("a {} byte datagram limit leaves no room for frame data", max_datagram)};
}

ProtoError ProtoError::frame_too_large(std::size_t len, std::size_t max_datagram) {
    return {Kind::FrameTooLarge,
            std::format("a {} byte frame needs more than {} fragments of {} bytes", len, MAX_FRAGMENTS, max_datagram)};
}

ProtoError ProtoError::rejected(RejectCode code, std::string reason) {
    static constexpr std::string_view NAMES[] = {"Unspecified", "Version", "NotFound", "Unavailable"};
    const auto i = static_cast<std::size_t>(code);
    ProtoError e(Kind::Rejected,
                 std::format("the server rejected the surface ({}): {}", i < 4 ? NAMES[i] : NAMES[0], reason));
    e.code_ = code;
    return e;
}

loa::Error ProtoError::to_error() const {
    auto code = ErrorCode::unknown;
    switch (kind_) {
    case Kind::Surface: return surface_->to_error();
    case Kind::Io:
    case Kind::Closed:
    case Kind::Datagram: code = ErrorCode::io; break;
    case Kind::Rejected: code = code_ == RejectCode::NotFound ? ErrorCode::not_found : ErrorCode::unsupported; break;
    case Kind::TooLarge:
    case Kind::DatagramTooSmall:
    case Kind::FrameTooLarge: code = ErrorCode::invalid_argument; break;
    case Kind::Decode:
    case Kind::Protocol:
    case Kind::Checksum: code = ErrorCode::parse; break;
    case Kind::Video: code = ErrorCode::internal; break;
    }
    return {code, text_};
}

} // namespace loa::surfaces::proto
