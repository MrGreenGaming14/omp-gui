#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/surface.hpp"

namespace loa::surfaces::vnc {

class RfbError {
  public:
    enum class Kind : std::uint8_t { Io, Timeout, Protocol, Refused, Auth, NoPassword, Security, Zlib, Key, ForwardButton, Disconnected };

    [[nodiscard]] static RfbError io(std::string m) { return {Kind::Io, "i/o: " + m}; }
    [[nodiscard]] static RfbError timeout(std::string address) { return {Kind::Timeout, "connecting to " + address + " timed out"}; }
    [[nodiscard]] static RfbError protocol(std::string m) { return {Kind::Protocol, "protocol error: " + m}; }
    [[nodiscard]] static RfbError refused(std::string reason) {
        return {Kind::Refused, "the server refused the connection: " + reason};
    }
    [[nodiscard]] static RfbError auth(std::string reason) { return {Kind::Auth, "authentication failed: " + reason}; }
    [[nodiscard]] static RfbError no_password(std::string endpoint) {
        return {Kind::NoPassword, "no password available for endpoint " + endpoint};
    }
    [[nodiscard]] static RfbError security(const std::vector<std::uint8_t>& types);
    [[nodiscard]] static RfbError zlib(std::string m) { return {Kind::Zlib, "zlib: " + m}; }
    [[nodiscard]] static RfbError key(std::string_view key);
    [[nodiscard]] static RfbError forward_button() { return {Kind::ForwardButton, "RFB pointer events have no forward button"}; }
    [[nodiscard]] static RfbError disconnected() { return {Kind::Disconnected, "not connected, reconnecting"}; }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] const std::string& message() const noexcept { return text_; }
    [[nodiscard]] loa::contracts::surface::SurfaceError to_surface_error() const {
        return loa::contracts::surface::SurfaceError::backend(text_);
    }

    friend bool operator==(const RfbError&, const RfbError&) = default;

  private:
    RfbError(Kind kind, std::string text) : kind_(kind), text_(std::move(text)) {}

    Kind kind_;
    std::string text_;
};

template <typename T>
using RfbResult = std::expected<T, RfbError>;

class PasswordSource {
  public:
    virtual ~PasswordSource() = default;
    [[nodiscard]] virtual loa::contracts::Awaitable<std::optional<std::string>> password(std::string endpoint) = 0;
};

[[nodiscard]] std::shared_ptr<PasswordSource>
password_fn(std::function<std::optional<std::string>(std::string_view endpoint)> fn);

struct Cursor {
    std::uint32_t hotspot_x = 0;
    std::uint32_t hotspot_y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;

    friend bool operator==(const Cursor&, const Cursor&) = default;
};

inline constexpr std::string_view SERVER_NAME = "vm";

struct RfbEndpoint {
    std::string name;
    std::string address;

    friend bool operator==(const RfbEndpoint&, const RfbEndpoint&) = default;
};

struct RfbOptions {
    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds backoff_initial{250};
    std::chrono::milliseconds backoff_max{30'000};
    float scroll_step = 40.0F;
    std::size_t frame_capacity = 16;
    bool shared = true;
};

} // namespace loa::surfaces::vnc
