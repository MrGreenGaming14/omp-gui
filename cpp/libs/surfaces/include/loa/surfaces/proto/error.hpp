#pragma once

// Errors of `omp/surface/1`.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>

#include "loa/contracts/surface.hpp"
#include "loa/runtime/error.hpp"

namespace loa::surfaces::proto {

enum class RejectCode : std::int32_t { Unspecified = 0, Version = 1, NotFound = 2, Unavailable = 3 };

class DatagramError {
  public:
    enum class Kind : std::uint8_t { TooLarge, Unsupported, Closed };

    [[nodiscard]] static DatagramError too_large(std::size_t len, std::size_t max) { return {Kind::TooLarge, len, max}; }
    [[nodiscard]] static DatagramError unsupported() { return {Kind::Unsupported, 0, 0}; }
    [[nodiscard]] static DatagramError closed() { return {Kind::Closed, 0, 0}; }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] std::string message() const;
    friend bool operator==(const DatagramError&, const DatagramError&) = default;

  private:
    DatagramError(Kind kind, std::size_t len, std::size_t max) : kind_(kind), len_(len), max_(max) {}
    Kind kind_;
    std::size_t len_;
    std::size_t max_;
};

class ProtoError {
  public:
    enum class Kind : std::uint8_t {
        Surface, Io, Decode, Datagram, Protocol, TooLarge, DatagramTooSmall, FrameTooLarge, Rejected, Closed, Checksum, Video,
    };

    ProtoError(contracts::surface::SurfaceError e); // NOLINT: implicit like Rust `#[from]`
    ProtoError(DatagramError e);                    // NOLINT

    [[nodiscard]] static ProtoError io(std::string m) { return {Kind::Io, "stream: " + m}; }
    [[nodiscard]] static ProtoError decode(const loa::Error& e) { return {Kind::Decode, "malformed message: " + e.to_string()}; }
    [[nodiscard]] static ProtoError protocol(std::string what) { return {Kind::Protocol, "protocol violation: " + what}; }
    [[nodiscard]] static ProtoError too_large(std::uint64_t len, std::uint64_t max);
    [[nodiscard]] static ProtoError datagram_too_small(std::size_t max_datagram);
    [[nodiscard]] static ProtoError frame_too_large(std::size_t len, std::size_t max_datagram);
    [[nodiscard]] static ProtoError rejected(RejectCode code, std::string reason);
    [[nodiscard]] static ProtoError closed(std::string reason) { return {Kind::Closed, "session closed: " + reason}; }
    [[nodiscard]] static ProtoError checksum() { return {Kind::Checksum, "document checksum mismatch"}; }
    [[nodiscard]] static ProtoError video(std::string m) { return {Kind::Video, "video: " + m}; }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] RejectCode reject_code() const noexcept { return code_; }
    [[nodiscard]] const std::optional<DatagramError>& datagram() const noexcept { return datagram_; }
    [[nodiscard]] const std::string& message() const noexcept { return text_; }
    [[nodiscard]] loa::Error to_error() const;

  private:
    ProtoError(Kind kind, std::string text) : kind_(kind), text_(std::move(text)) {}
    Kind kind_;
    std::string text_;
    RejectCode code_ = RejectCode::Unspecified;
    std::optional<contracts::surface::SurfaceError> surface_;
    std::optional<DatagramError> datagram_;
};

template <typename T>
using Result = std::expected<T, ProtoError>;

} // namespace loa::surfaces::proto
