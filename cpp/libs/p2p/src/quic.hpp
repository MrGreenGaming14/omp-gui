#pragma once

// QUIC on ngtcp2 + GnuTLS raw public keys, and the iroh relay client (quic.cpp, relay.cpp).

#include <gnutls/gnutls.h>
#include <netinet/in.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <sys/socket.h>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <asio/steady_timer.hpp>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include <array>
#include <cstdint>
#include <string_view>

#include "p2p.hpp"

namespace loa::p2p::quic {

using Key = std::array<std::uint8_t, 32>;

// Connection timing; the defaults are iroh 1.5's.
struct QuicOptions {
    std::chrono::milliseconds idle_timeout{30'000}; // silence after which a connection is gone
    std::chrono::milliseconds keep_alive{5'000};    // PING cadence on idle connections; 0 sends none
    std::chrono::milliseconds dial_timeout{30'000}; // how long `dial` waits for a handshake
};


// `blake3::hash(input)`.
[[nodiscard]] Key blake3_hash(std::span<const std::uint8_t> input);
// `blake3::derive_key(context, material)`.
[[nodiscard]] Key blake3_derive_key(std::string_view context, std::span<const std::uint8_t> material);

struct RelayUrl {
    bool tls = false;
    std::string host;
    std::string port;
    // The upgrade path: the URL's path joined with `relay` (iroh `RELAY_RELATIVE_PATH`).
    std::string path;

    // `http://` or `https://` URLs only, like iroh `RelayUrl`.
    static Result<RelayUrl> parse(std::string_view url);
};

class RelayClient {
  public:
    // A datagram from `from`; runs on the relay thread.
    using OnDatagram = std::function<void(const Key& from, std::vector<std::uint8_t> packet)>;

    RelayClient(RelayUrl url, trust::NodeIdentity identity, OnDatagram on_datagram);
    RelayClient(const RelayClient&) = delete;
    RelayClient& operator=(const RelayClient&) = delete;
    ~RelayClient();

    // Queues one QUIC packet for `to`; dropped while the queue is full.
    void send(const Key& to, std::span<const std::uint8_t> packet);
    void stop();

    struct Session;

  private:
    void run();
    void wake() const;
    void drain() const;

    RelayUrl url_;
    trust::NodeIdentity identity_;
    OnDatagram on_datagram_;
    int wake_ = -1; // eventfd: queued frames or stop
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    std::deque<std::vector<std::uint8_t>> queue_;
    std::thread thread_;
};

// Relay frame codec (iroh-relay `protos::{common,relay,handshake}`), exposed for tests.
namespace relay_frame {
inline constexpr std::uint8_t SERVER_CHALLENGE = 0, CLIENT_AUTH = 1, SERVER_CONFIRMS_AUTH = 2, SERVER_DENIES_AUTH = 3,
                              CLIENT_TO_RELAY_DATAGRAM = 4, RELAY_TO_CLIENT_DATAGRAM = 6,
                              RELAY_TO_CLIENT_DATAGRAM_BATCH = 7, PING = 9, PONG = 10;
// `ClientAuth`: the public key, then the signature of `blake3::derive_key(<domain>, challenge)`.
[[nodiscard]] std::vector<std::uint8_t> client_auth(const trust::NodeIdentity& identity, std::span<const std::uint8_t, 16> challenge);
[[nodiscard]] std::vector<std::uint8_t> datagram(const Key& to, std::span<const std::uint8_t> packet);
} // namespace relay_frame

} // namespace loa::p2p::quic

namespace loa::p2p::quic {

[[nodiscard]] ngtcp2_tstamp now_ts();

// Our source connection ids are this long, so short headers decode.
inline constexpr std::size_t SCID_LEN = 8;
[[nodiscard]] inline std::string cid_key(const ngtcp2_cid& cid) {
    return {reinterpret_cast<const char*>(cid.data), cid.datalen};
}

// A path endpoint: a real socket address, or a relay peer's synthetic one.
struct Address {
    sockaddr_storage storage{};
    socklen_t len = 0;

    static Address of(const void* addr, std::size_t len);
    static Address of(const asio::ip::udp::endpoint& ep) { return of(ep.data(), ep.size()); }
    static Address of(const ngtcp2_addr& addr) { return of(addr.addr, addr.addrlen); }
    // `fd15:7e1a:7b0e::<index>` port 1: the relay path to peer `index` (0 = this node).
    static Address relay(std::uint32_t index);
    [[nodiscard]] std::optional<std::uint32_t> relay_index() const;
    [[nodiscard]] asio::ip::udp::endpoint endpoint() const;
    [[nodiscard]] sockaddr* sa() { return reinterpret_cast<sockaddr*>(&storage); }
    [[nodiscard]] ngtcp2_addr addr() { return {sa(), len}; }
};

struct StreamState {
    std::int64_t id = 0;
    // Received, in order; `rx_read` of it consumed.
    std::string rx;
    std::size_t rx_read = 0;
    bool rx_fin = false, rx_stopped = false;
    std::optional<std::uint64_t> rx_reset;
    // Written and not yet acknowledged, in stable chunks (ngtcp2 keeps pointers until the ACK).
    std::deque<std::vector<std::uint8_t>> tx;
    std::uint64_t tx_acked = 0, tx_sent = 0, tx_end = 0;
    bool fin_wanted = false, fin_sent = false;
    std::optional<std::uint64_t> tx_stopped;
    bool closed = false;
};

struct SessionRef {
    ngtcp2_crypto_conn_ref ref{};
    // The dialer's expectation: the server key must equal it byte for byte.
    std::optional<Key> expected, proved;
};

struct FreeCredentials {
    void operator()(gnutls_certificate_credentials_t c) const { gnutls_certificate_free_credentials(c); }
};
using Credentials = std::unique_ptr<std::remove_pointer_t<gnutls_certificate_credentials_t>, FreeCredentials>;
// The endpoint's raw-public-key credentials, shared by its sessions.
[[nodiscard]] Result<Credentials> make_credentials(const Key& seed, const Key& public_key);

class Engine;

class Conn : public std::enable_shared_from_this<Conn> {
  public:
    enum class State { handshaking, established, closed };
    using Notify = std::function<void(const std::shared_ptr<Conn>&, const std::string& error)>;

    Conn(Engine& engine, std::weak_ptr<Engine> weak, bool server, Address local, Address remote);
    ~Conn();
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;

    // I/O thread.
    Result<> init_client(const Key& expected, const std::string& alpn);
    Result<> init_server(const ngtcp2_pkt_hd& hd, const std::vector<std::string>& alpns);
    void on_packet(const Address& local, const Address& remote, std::span<const std::uint8_t> data);
    // Sends what a batch of packets produced (or a client's first flight) and reports the handshake.
    void settle();
    void on_timer();
    void close_now(std::uint64_t code, std::string_view reason);
    // Frees ngtcp2, TLS and the timer; the connection stays readable as closed.
    void release();

    // Any thread.
    Result<std::shared_ptr<StreamState>> open_bi();
    Result<std::shared_ptr<StreamState>> accept_bi();
    Result<> write(StreamState& s, std::span<const std::uint8_t> data);
    Result<> finish(StreamState& s);
    Result<std::size_t> read(StreamState& s, std::span<std::uint8_t> buf);
    void drop_recv(StreamState& s);
    void close(std::uint32_t code, std::string_view reason);
    std::string closed();
    [[nodiscard]] Key remote_key();
    [[nodiscard]] std::string alpn();
    [[nodiscard]] bool via_relay();

    // Set before the first packet: the handshake finished (`error` empty) or failed.
    Notify on_handshake;

    // ngtcp2 callbacks reach these (the mutex is held).
    Engine& engine;
    std::mutex mutex;
    std::condition_variable cv;
    ngtcp2_conn* conn = nullptr;
    gnutls_session_t tls = nullptr;
    SessionRef ref;
    const bool server;
    Address local, remote;
    State state = State::handshaking;
    std::string close_reason;
    std::string selected_alpn;
    std::map<std::int64_t, std::shared_ptr<StreamState>> streams;
    std::deque<std::shared_ptr<StreamState>> incoming;
    std::vector<std::string> cids;
    bool reported = false;

  private:
    [[nodiscard]] bool live() const { return conn && state != State::closed; }
    void flush_locked();
    void arm_timer_locked();
    void read_failed_locked(int rv);
    void abort_locked(int rv);
    void send_close_locked(const ngtcp2_ccerr& error);
    void terminate_locked(std::string reason);
    void request_flush_locked();
    void report(std::unique_lock<std::mutex>& lock);
    Result<> init(const std::vector<std::string>& alpns, const ngtcp2_cid& dcid, const ngtcp2_cid& scid, std::uint32_t version,
                  const ngtcp2_pkt_hd* hd);
    [[nodiscard]] std::unexpected<Error> lost_locked() const;

    std::weak_ptr<Engine> weak_;
    // Reset by `release` on the I/O thread, so no timer outlives the io_context.
    std::optional<asio::steady_timer> timer_;
    bool flush_queued_ = false;
    // Receive credit granted since the last flush request.
    std::size_t credit_ = 0;
};

class Engine : public std::enable_shared_from_this<Engine> {
  public:
    struct Config {
        Key seed{};
        asio::ip::udp::endpoint bind;
        std::vector<std::string> alpns;
        std::optional<RelayUrl> relay;
        QuicOptions options;
        // A connection whose handshake an incoming peer completed; runs on the I/O thread.
        std::function<void(std::shared_ptr<Conn>)> on_accept;
    };

    static Result<std::shared_ptr<Engine>> start(Config config);
    Engine(Config config, Credentials creds);
    ~Engine();

    // Any thread.
    Result<std::shared_ptr<Conn>> dial(const Key& peer, const std::vector<Address>& direct, const std::string& alpn);
    [[nodiscard]] std::vector<std::string> local_addrs() const;
    void shutdown();
    void post(std::function<void()> work);

    // I/O thread.
    void send_packet(const Address& to, std::span<const std::uint8_t> data);
    // `data` is packets of `segment` bytes (the last may be shorter): one GSO send when possible.
    void send_batch(const Address& to, std::span<const std::uint8_t> data, std::size_t segment);
    void add_cid(const ngtcp2_cid& cid, const std::shared_ptr<Conn>& conn);
    void remove_cid(const ngtcp2_cid& cid) { by_cid_.erase(cid_key(cid)); }
    void retire(const std::shared_ptr<Conn>& conn);

    const Config config;
    const Credentials creds;
    asio::io_context io;

  private:
    void receive();
    // One datagram into `rx_buffer_` (GRO: several of `segment` bytes); -1 when none is waiting.
    ssize_t receive_one(Address& from, std::size_t& segment);
    // The connection the datagram reached, if any.
    std::shared_ptr<Conn> on_datagram(const Address& local, const Address& remote, std::span<const std::uint8_t> data);
    std::shared_ptr<Conn> accept(const Address& local, const Address& remote, std::span<const std::uint8_t> data);
    Address relay_address(const Key& peer);
    std::shared_ptr<Conn> launch(const Key& peer, const Address& to, const std::string& alpn, const Conn::Notify& notify);

    asio::ip::udp::socket socket_;
    Address local_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::thread thread_;
    std::atomic<bool> closing_{false};
    std::once_flag shutdown_;
    std::unique_ptr<RelayClient> relay_;
    // I/O thread only.
    std::unordered_map<std::string, std::shared_ptr<Conn>> by_cid_;
    std::set<std::shared_ptr<Conn>> conns_;
    std::vector<Key> relay_peers_;
    std::map<Key, std::uint32_t> relay_index_;
    std::vector<std::uint8_t> rx_buffer_ = std::vector<std::uint8_t>(65536);
    bool gso_ = true;
};

} // namespace loa::p2p::quic

namespace loa::p2p {

// The DER SubjectPublicKeyInfo of an Ed25519 key, before its 32 key bytes.
inline constexpr std::array<std::uint8_t, 12> ED25519_SPKI_PREFIX{0x30, 0x2a, 0x30, 0x05, 0x06, 0x03,
                                                                  0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};

// One UDP endpoint serving every label in `alpns`.
class Quic {
  public:
    static Result<std::shared_ptr<Quic>> bind(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                              const RelayConfig& relay, std::vector<std::string> alpns, Accept accept,
                                              quic::QuicOptions options = {});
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
