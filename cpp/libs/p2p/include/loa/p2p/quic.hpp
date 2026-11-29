#pragma once

// The QUIC transport (Rust `transport::quic`), wire-compatible with iroh 1.5 on
// direct paths and through a self-hosted iroh relay, with an explicit relay policy.

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "loa/p2p/transport.hpp"
#include "loa/settings/app/schema.hpp"

namespace loa::p2p {

// The default UDP port of a node (re-exported from settings, like Rust `loa_p2p::DEFAULT_PORT`).
using loa::settings::app::DEFAULT_PORT;

// Only explicitly configured relays may carry peer traffic.
struct RelayConfig {
    // Empty = `Off`; otherwise `SelfHosted(url)`.
    std::string self_hosted;

    static RelayConfig off() { return {}; }
    static RelayConfig self_hosted_at(std::string url) { return {std::move(url)}; }
    friend bool operator==(const RelayConfig&, const RelayConfig&) = default;
};

// Connection timing; the defaults are iroh 1.5's.
struct QuicOptions {
    // Silence after which a connection is gone (noq `max_idle_timeout`).
    std::chrono::milliseconds idle_timeout{30'000};
    // PING cadence on idle connections; 0 sends none (iroh `HEARTBEAT_INTERVAL`).
    std::chrono::milliseconds keep_alive{5'000};
    // How long `dial` waits for a handshake.
    std::chrono::milliseconds dial_timeout{30'000};
};

// One UDP endpoint serving every label of its router.
class Quic final : public Transport {
  public:
    // `seed` is the node secret; `bind` an IPv4 "ip:port" (port `DEFAULT_PORT` in the app).
    // With a self-hosted relay, the endpoint also serves and dials through it.
    static Result<std::shared_ptr<Quic>> bind(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                              const RelayConfig& relay, Router router, QuicOptions options = {});
    ~Quic() override;

    // Dials the direct `hints`; with a relay, also through it (alone when there are no hints).
    Result<Connection> dial(const NodeId& peer, std::span<const SocketAddr> hints, std::string_view alpn) override;
    // Unsupported: QUIC needs the node's key.
    Result<Connection> dial_any(const SocketAddr& addr, std::string_view alpn) override;
    [[nodiscard]] std::vector<SocketAddr> local_addrs() const override;
    // Closes every connection (code 0) and the socket.
    void close() override;

    struct Impl;

  private:
    explicit Quic(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace loa::p2p
