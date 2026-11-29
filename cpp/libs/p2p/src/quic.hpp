#pragma once

// QUIC on ngtcp2 + GnuTLS raw public keys (quic.cpp), the TLS setup the TCP fallback shares, and the iroh relay
// client (relay.cpp).

#include <gnutls/gnutls.h>
#include <ngtcp2/ngtcp2_crypto.h>

#include <asio/ip/udp.hpp>

#include "p2p.hpp"

namespace loa::p2p::quic {

using Key = std::array<std::uint8_t, 32>;

using Endpoint = asio::ip::udp::endpoint; // also holds TCP addresses
// `ip:port` or `[ipv6]:port`.
[[nodiscard]] Result<Endpoint> parse_endpoint(std::string_view text);
[[nodiscard]] SocketAddr endpoint_text(const Endpoint& ep);

// A TLS session's pointer: ngtcp2's connection ref first, then the key the dialer expects and the key the peer proved.
struct SessionRef {
    ngtcp2_crypto_conn_ref ref{};
    std::optional<Key> expected, proved;
};

struct FreeCredentials {
    void operator()(gnutls_certificate_credentials_t c) const { gnutls_certificate_free_credentials(c); }
};
using Credentials = std::unique_ptr<std::remove_pointer_t<gnutls_certificate_credentials_t>, FreeCredentials>;
// Raw-public-key credentials for the node seed; the verify callback fills the session's `SessionRef`.
[[nodiscard]] Result<Credentials> make_credentials(const Key& seed);
// A TLS 1.3 session on `creds` offering `alpns`; `ref` receives the key the peer proves.
[[nodiscard]] Result<gnutls_session_t> tls_session(bool server, unsigned flags, gnutls_certificate_credentials_t creds,
                                                   const std::vector<std::string>& alpns, SessionRef& ref);

struct RelayUrl {
    bool tls = false;
    std::string host;
    std::string port;
    std::string path; // the URL's path joined with `relay` (iroh `RELAY_RELATIVE_PATH`)

    // `http://` or `https://` URLs only, like iroh `RelayUrl`.
    static Result<RelayUrl> parse(std::string_view url);
};

// A connection to an iroh relay, reconnecting until stopped.
class Relay {
  public:
    // A datagram from `from`; runs on the relay thread.
    using OnDatagram = std::function<void(const Key& from, std::vector<std::uint8_t> packet)>;
    static std::unique_ptr<Relay> start(RelayUrl url, trust::NodeIdentity identity, OnDatagram on_datagram);
    virtual ~Relay() = default;
    // Queues one QUIC packet for `to`; dropped while the queue is full.
    virtual void send(const Key& to, std::span<const std::uint8_t> packet) = 0;
    virtual void stop() = 0;
};

class Engine;

} // namespace loa::p2p::quic

namespace loa::p2p {

// One UDP endpoint serving every label in `alpns`.
class Quic {
  public:
    static Result<std::shared_ptr<Quic>> bind(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                              const RelayConfig& relay, std::vector<std::string> alpns, Accept accept);
    ~Quic();
    // Dials the direct `hints`; with a relay, also through it (alone when there are no hints).
    Result<Connection> dial(const NodeId& peer, std::span<const SocketAddr> hints, std::string_view alpn);
    [[nodiscard]] std::vector<SocketAddr> local_addrs() const;
    void close(); // every connection (code 0) and the socket

  private:
    explicit Quic(std::shared_ptr<quic::Engine> engine) : engine_(std::move(engine)) {}
    std::shared_ptr<quic::Engine> engine_;
};

} // namespace loa::p2p
