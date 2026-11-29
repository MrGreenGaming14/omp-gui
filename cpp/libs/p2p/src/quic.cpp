#include <arpa/inet.h>
#include <gnutls/crypto.h>
#include <ifaddrs.h>
#include <netinet/udp.h>
#include <ngtcp2/ngtcp2_crypto_gnutls.h>

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <cstring>
#include <deque>
#include <format>
#include <future>
#include <unordered_map>

#include "loa/runtime/log.hpp"
#include "quic.hpp"

namespace loa::p2p::quic {
namespace {

using namespace std::chrono_literals;

// Connection timing; iroh 1.5's.
constexpr auto IDLE_TIMEOUT = 30'000ms; // silence after which a connection is gone
constexpr auto KEEP_ALIVE = 5'000ms;    // PING cadence on idle connections
constexpr auto DIAL_TIMEOUT = 30'000ms; // how long `dial` waits for a handshake
constexpr auto STAGGER = 250ms;
constexpr auto RELAY_AFTER = 500ms;
constexpr int SOCKET_BUFFER = 4 << 20;
constexpr int RECV_BATCH = 64;
constexpr std::uint64_t STREAM_WINDOW = 1'250'000;
constexpr std::uint64_t CONN_WINDOW = 16 * 1024 * 1024;
constexpr std::uint64_t MAX_BUFFERED = 1024 * 1024;
constexpr std::size_t CREDIT_BATCH = 64 * 1024;
constexpr std::size_t CHUNK = 64 * 1024;
constexpr std::size_t MAX_VECS = 16;
constexpr std::size_t MAX_PACKET = 1500;
constexpr std::size_t MAX_BATCH = 64;
// Our source connection ids are this long, so short headers decode.
constexpr std::size_t SCID_LEN = 8;

constexpr std::array<std::uint8_t, 6> RELAY_PREFIX{0xfd, 0x15, 0x7e, 0x1a, 0x7b, 0x0e};
// The DER SubjectPublicKeyInfo of an Ed25519 key, before its 32 key bytes.
constexpr std::array<std::uint8_t, 12> SPKI_PREFIX{0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
constexpr std::array<std::uint8_t, 16> PKCS8_PREFIX{0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06,
                                                    0x03, 0x2b, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20};
constexpr char PRIORITY[] =
    "%DISABLE_TLS13_COMPAT_MODE:NORMAL:-VERS-ALL:+VERS-TLS1.3:-CIPHER-ALL:+AES-128-GCM:+AES-256-GCM:"
    "+CHACHA20-POLY1305:-GROUP-ALL:+GROUP-X25519:+GROUP-SECP256R1:+GROUP-SECP384R1:"
    "-SIGN-ALL:+SIGN-EDDSA-ED25519:-CTYPE-ALL:+CTYPE-CLI-RAWPK:+CTYPE-SRV-RAWPK";

ngtcp2_tstamp now_ts() {
    return static_cast<ngtcp2_tstamp>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::string cid_key(const ngtcp2_cid& cid) { return {reinterpret_cast<const char*>(cid.data), cid.datalen}; }

ngtcp2_cid random_cid(std::size_t len) {
    ngtcp2_cid cid{};
    cid.datalen = len;
    gnutls_rnd(GNUTLS_RND_RANDOM, cid.data, len);
    return cid;
}

std::unexpected<Error> tls_error(std::string_view what, int rv) {
    return fail(Errc::io, std::format("TLS {}: {}", what, gnutls_strerror(rv)));
}

int verify_peer(gnutls_session_t s) {
    auto* ref = static_cast<SessionRef*>(gnutls_session_get_ptr(s));
    if (gnutls_certificate_type_get2(s, GNUTLS_CTYPE_PEERS) != GNUTLS_CRT_RAWPK) return -1;
    unsigned n = 0;
    const gnutls_datum_t* certs = gnutls_certificate_get_peers(s, &n);
    if (n != 1 || certs[0].size != SPKI_PREFIX.size() + 32 ||
        std::memcmp(certs[0].data, SPKI_PREFIX.data(), SPKI_PREFIX.size()) != 0)
        return -1;
    Key key;
    std::memcpy(key.data(), certs[0].data + SPKI_PREFIX.size(), key.size());
    ref->proved = key;
    return ref->expected && *ref->expected != key ? -1 : 0;
}

void log_printf(void*, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

std::string peer_reason(ngtcp2_conn* conn) {
    const ngtcp2_ccerr* e = ngtcp2_conn_get_ccerr(conn);
    const std::string reason(reinterpret_cast<const char*>(e->reason), e->reasonlen);
    if (e->type == NGTCP2_CCERR_TYPE_APPLICATION)
        return "closed by peer: " + (reason.empty() ? std::to_string(e->error_code)
                                                    : std::format("{} (code {})", reason, e->error_code));
    if (e->error_code >= 0x100 && e->error_code < 0x200)
        return std::format("aborted by peer: the cryptographic handshake failed: TLS alert {}", e->error_code - 0x100);
    return std::format("aborted by peer: transport error {:#x}{}", e->error_code, reason.empty() ? "" : ": " + reason);
}

} // namespace

// A path endpoint: a real socket address, or a relay peer's synthetic one.
struct Address {
    sockaddr_storage storage{};
    socklen_t len = 0;

    static Address of(const void* addr, std::size_t len) {
        Address a;
        std::memcpy(&a.storage, addr, len);
        a.len = static_cast<socklen_t>(len);
        return a;
    }
    static Address of(const Endpoint& ep) { return of(ep.data(), ep.size()); }
    static Address of(const ngtcp2_addr& addr) { return of(addr.addr, addr.addrlen); }
    // `fd15:7e1a:7b0e::<index>` port 1: the relay path to peer `index` (0 = this node).
    static Address relay(std::uint32_t index) {
        sockaddr_in6 sin6{};
        sin6.sin6_family = AF_INET6;
        sin6.sin6_port = htons(1);
        std::memcpy(sin6.sin6_addr.s6_addr, RELAY_PREFIX.data(), RELAY_PREFIX.size());
        for (int i = 0; i < 4; ++i) sin6.sin6_addr.s6_addr[12 + i] = static_cast<std::uint8_t>(index >> (24 - 8 * i));
        return of(&sin6, sizeof sin6);
    }
    [[nodiscard]] std::optional<std::uint32_t> relay_index() const {
        if (storage.ss_family != AF_INET6) return std::nullopt;
        const auto& sin6 = reinterpret_cast<const sockaddr_in6&>(storage);
        if (std::memcmp(sin6.sin6_addr.s6_addr, RELAY_PREFIX.data(), RELAY_PREFIX.size()) != 0) return std::nullopt;
        std::uint32_t index = 0;
        for (int i = 0; i < 4; ++i) index = index << 8 | sin6.sin6_addr.s6_addr[12 + i];
        return index;
    }
    [[nodiscard]] Endpoint endpoint() const {
        Endpoint ep;
        std::memcpy(ep.data(), &storage, len);
        ep.resize(len);
        return ep;
    }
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

// The unsent part of `s.tx`; false when it needs more than `vec` holds.
inline bool gather(StreamState& s, std::array<ngtcp2_vec, MAX_VECS>& vec, std::size_t& count) {
    count = 0;
    std::uint64_t offset = s.tx_acked;
    for (auto& chunk : s.tx) {
        const std::uint64_t end = offset + chunk.size();
        if (end > s.tx_sent) {
            if (count == vec.size()) return false;
            const auto skip = static_cast<std::size_t>(std::max(s.tx_sent, offset) - offset);
            vec[count++] = {chunk.data() + skip, chunk.size() - skip};
        }
        offset = end;
    }
    return true;
}

inline bool pending(const StreamState& s) { return !s.tx_stopped && (s.tx_sent < s.tx_end || (s.fin_wanted && !s.fin_sent)); }

class Conn;
using Notify = std::function<void(const std::shared_ptr<Conn>&, const std::string& error)>;

// One dial: the first handshake to finish wins.
struct Race {
    std::mutex mutex;
    std::condition_variable cv;
    std::shared_ptr<Conn> winner;
    std::vector<std::shared_ptr<Conn>> attempts;
    std::size_t total = 0, failed = 0;
    std::string error = "timed out";
    bool done = false;

    void lose(std::string why) {
        std::scoped_lock lock(mutex);
        ++failed;
        error = std::move(why);
        cv.notify_all();
    }
};

class Engine : public std::enable_shared_from_this<Engine> {
  public:
    struct Config {
        Key seed{};
        Endpoint bind;
        std::vector<std::string> alpns;
        std::optional<RelayUrl> relay;
        // A connection whose handshake an incoming peer completed; runs on the I/O thread.
        std::function<void(std::shared_ptr<Conn>)> on_accept;
    };

    Engine(Config c, Credentials credentials)
        : config(std::move(c)), creds(std::move(credentials)), socket_(io), work_(asio::make_work_guard(io)) {}
    ~Engine() { shutdown(); }

    static Result<std::shared_ptr<Engine>> start(Config config) {
        auto creds = make_credentials(config.seed);
        if (!creds) return std::unexpected(creds.error());
        const auto bind = config.bind;
        auto engine = std::make_shared<Engine>(std::move(config), std::move(*creds));
        auto& socket = engine->socket_;
        std::error_code ec;
        socket.open(bind.protocol(), ec);
        if (!ec) socket.bind(bind, ec);
        if (ec) return fail(Errc::io, std::format("binding {}: {}", endpoint_text(bind), ec.message()));
        socket.set_option(asio::socket_base::receive_buffer_size(SOCKET_BUFFER), ec);
        socket.set_option(asio::socket_base::send_buffer_size(SOCKET_BUFFER), ec);
        socket.non_blocking(true, ec);
        const int one = 1;
        (void)::setsockopt(socket.native_handle(), SOL_UDP, UDP_GRO, &one, sizeof one);
        engine->local_ = Address::of(socket.local_endpoint());
        auto* raw = engine.get();
        if (engine->config.relay)
            engine->relay_ = Relay::start(*engine->config.relay, trust::NodeIdentity::from_secret_bytes(engine->config.seed),
                                          [raw](const Key& from, std::vector<std::uint8_t> packet) {
                                              asio::post(raw->io, [raw, from, packet = std::move(packet)] {
                                                  raw->deliver(Address::relay(0), raw->relay_address(from), packet);
                                              });
                                          });
        asio::post(engine->io, [raw] { raw->receive(); });
        engine->thread_ = std::thread([raw] { raw->io.run(); });
        return engine;
    }

    void shutdown() {
        std::call_once(shutdown_, [&] {
            closing_ = true;
            if (relay_) relay_->stop();
            if (!thread_.joinable()) return;
            std::promise<void> done;
            asio::post(io, [&] {
                for (const auto& conn : std::set(conns_)) retire(conn, true);
                std::error_code ec;
                socket_.close(ec);
                done.set_value();
            });
            done.get_future().wait();
            work_.reset();
            io.stop();
            thread_.join();
        });
    }

    void post(std::function<void()> work) { asio::post(io, std::move(work)); }

    // Any thread: the first of the direct addresses, then the relay, to finish a handshake proving `peer`.
    Result<std::shared_ptr<Conn>> dial(const Key& peer, const std::vector<Address>& direct, const std::string& alpn);

    [[nodiscard]] std::vector<std::string> local_addrs() const {
        std::error_code ec;
        const auto ep = socket_.local_endpoint(ec);
        if (ec) return {};
        if (!ep.address().is_unspecified()) return {endpoint_text(ep)};
        std::vector<std::string> out;
        ifaddrs* list = nullptr;
        if (::getifaddrs(&list) != 0) return out;
        for (auto* ifa = list; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
            char text[INET_ADDRSTRLEN] = {};
            ::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr)->sin_addr, text, sizeof text);
            out.push_back(std::format("{}:{}", text, ep.port()));
        }
        ::freeifaddrs(list);
        std::ranges::sort(out);
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

    // ---- I/O thread ----

    void send_packet(const Address& to, std::span<const std::uint8_t> data) {
        if (const auto index = to.relay_index()) {
            if (relay_ && *index > 0 && *index <= relay_peers_.size()) relay_->send(relay_peers_[*index - 1], data);
            return;
        }
        std::error_code ec;
        socket_.send_to(asio::buffer(data.data(), data.size()), to.endpoint(), 0, ec);
    }

    // `data` is packets of `segment` bytes (the last may be shorter): one GSO send when possible.
    void send_batch(const Address& to, std::span<const std::uint8_t> data, std::size_t segment) {
        if (data.size() > segment && gso_ && !to.relay_index()) {
            Address dest = to;
            iovec iov{const_cast<std::uint8_t*>(data.data()), data.size()};
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(std::uint16_t))] = {};
            msghdr msg{.msg_name = dest.sa(), .msg_namelen = dest.len, .msg_iov = &iov, .msg_iovlen = 1,
                       .msg_control = control, .msg_controllen = sizeof control, .msg_flags = 0};
            auto* c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_UDP;
            c->cmsg_type = UDP_SEGMENT;
            c->cmsg_len = CMSG_LEN(sizeof(std::uint16_t));
            const auto size = static_cast<std::uint16_t>(segment);
            std::memcpy(CMSG_DATA(c), &size, sizeof size);
            ssize_t n;
            do n = ::sendmsg(socket_.native_handle(), &msg, 0);
            while (n < 0 && errno == EINTR);
            if (n >= 0 || (errno != EIO && errno != EINVAL && errno != ENOPROTOOPT)) return; // sent, or dropped like any datagram
            gso_ = false; // no GSO here: one datagram at a time from now on
        }
        for (std::size_t at = 0; at < data.size(); at += segment) send_packet(to, data.subspan(at, std::min(segment, data.size() - at)));
    }

    void add_cid(const ngtcp2_cid& cid, const std::shared_ptr<Conn>& conn);
    void remove_cid(const ngtcp2_cid& cid) { by_cid_.erase(cid_key(cid)); }
    // Forgets `conn` (closing it first when `close`) and frees its ngtcp2 and TLS state.
    void retire(const std::shared_ptr<Conn>& conn, bool close = false);

    const Config config;
    const Credentials creds;
    asio::io_context io;

  private:
    void receive() {
        socket_.async_wait(asio::socket_base::wait_read, [this](const std::error_code& ec) {
            if (ec == asio::error::operation_aborted || !socket_.is_open()) return;
            std::vector<std::shared_ptr<Conn>> touched;
            for (int i = 0; i < RECV_BATCH; ++i) {
                Address from;
                std::size_t segment = 0;
                const auto n = receive_one(from, segment);
                if (n < 0) break;
                for (std::size_t at = 0; at < static_cast<std::size_t>(n); at += segment) {
                    const auto len = std::min(segment, static_cast<std::size_t>(n) - at);
                    auto conn = on_datagram(local_, from, {rx_buffer_.data() + at, len});
                    if (conn && std::ranges::find(touched, conn) == touched.end()) touched.push_back(std::move(conn));
                }
            }
            settle(touched);
            receive();
        });
    }

    // One datagram into `rx_buffer_` (GRO: several of `segment` bytes); -1 when none is waiting.
    ssize_t receive_one(Address& from, std::size_t& segment) {
        iovec iov{rx_buffer_.data(), rx_buffer_.size()};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
        msghdr msg{.msg_name = &from.storage, .msg_namelen = sizeof from.storage, .msg_iov = &iov, .msg_iovlen = 1,
                   .msg_control = control, .msg_controllen = sizeof control, .msg_flags = 0};
        ssize_t n;
        do n = ::recvmsg(socket_.native_handle(), &msg, 0);
        while (n < 0 && (errno == EINTR || errno == ECONNREFUSED));
        if (n < 0) return -1;
        from.len = msg.msg_namelen;
        segment = static_cast<std::size_t>(n);
        for (auto* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
            if (c->cmsg_level == SOL_UDP && c->cmsg_type == UDP_GRO) {
                int size = 0;
                std::memcpy(&size, CMSG_DATA(c), sizeof size);
                if (size > 0) segment = static_cast<std::size_t>(size);
            }
        if (segment == 0) segment = 1; // an empty datagram
        return n;
    }

    void deliver(const Address& local, const Address& remote, std::span<const std::uint8_t> data) {
        if (auto conn = on_datagram(local, remote, data)) settle({conn});
    }
    static void settle(const std::vector<std::shared_ptr<Conn>>& conns);

    // The connection the datagram reached, if any.
    std::shared_ptr<Conn> on_datagram(const Address& local, const Address& remote, std::span<const std::uint8_t> data);
    std::shared_ptr<Conn> accept(const Address& local, const Address& remote, std::span<const std::uint8_t> data);
    std::shared_ptr<Conn> launch(const Key& peer, const Address& to, const std::string& alpn, const Notify& notify);

    Address relay_address(const Key& peer) {
        auto [it, added] = relay_index_.try_emplace(peer, static_cast<std::uint32_t>(relay_peers_.size() + 1));
        if (added) relay_peers_.push_back(peer);
        return Address::relay(it->second);
    }

    asio::ip::udp::socket socket_;
    Address local_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::thread thread_;
    std::atomic<bool> closing_{false};
    std::once_flag shutdown_;
    std::unique_ptr<Relay> relay_;
    // I/O thread only.
    std::unordered_map<std::string, std::shared_ptr<Conn>> by_cid_;
    std::set<std::shared_ptr<Conn>> conns_;
    std::vector<Key> relay_peers_;
    std::map<Key, std::uint32_t> relay_index_;
    std::vector<std::uint8_t> rx_buffer_ = std::vector<std::uint8_t>(65536);
    bool gso_ = true;
};

// Packets for one destination, sent as a GSO batch of equal segments.
class TxBatch {
  public:
    TxBatch(Engine& engine, std::size_t max_packets) : engine_(engine), max_(max_packets) {}
    ~TxBatch() { send(); }

    std::uint8_t* room() { return buffer().data() + used_; }
    void commit(const Address& to, std::size_t n) {
        auto& buf = buffer();
        if (used_ > 0 && (n > segment_ || to.len != to_.len || std::memcmp(&to.storage, &to_.storage, to.len) != 0)) {
            std::array<std::uint8_t, MAX_PACKET> packet;
            std::memcpy(packet.data(), buf.data() + used_, n);
            send();
            std::memcpy(buf.data(), packet.data(), n);
        }
        if (used_ == 0) {
            to_ = to;
            segment_ = n;
            count_ = 0;
        }
        used_ += n;
        if (++count_ >= max_ || n < segment_) send();
    }
    void send() {
        if (used_ > 0) engine_.send_batch(to_, {buffer().data(), used_}, segment_);
        used_ = 0;
    }

  private:
    static std::vector<std::uint8_t>& buffer() {
        thread_local std::vector<std::uint8_t> buf(MAX_PACKET * MAX_BATCH);
        return buf;
    }

    Engine& engine_;
    std::size_t max_;
    Address to_;
    std::size_t used_ = 0, segment_ = 0, count_ = 0;
};

using Half = std::pair<std::shared_ptr<Conn>, std::shared_ptr<StreamState>>;

// One QUIC connection. ngtcp2 callbacks run with `mutex` held; the stream API is for any thread.
class Conn final : public p2p::Conn, public std::enable_shared_from_this<Conn> {
  public:
    enum class State { handshaking, established, closed };

    Conn(Engine& e, bool is_server, Address l, Address r)
        : engine(e), server(is_server), local_ep(l), remote_ep(r), weak_(e.weak_from_this()), timer_(std::in_place, e.io) {
        ref.ref.get_conn = [](ngtcp2_crypto_conn_ref* r) { return static_cast<Conn*>(r->user_data)->conn; };
        ref.ref.user_data = this;
    }
    ~Conn() override {
        if (conn) ngtcp2_conn_del(conn);
        if (tls) gnutls_deinit(tls);
    }

    // ---- p2p::Conn ----
    NodeId remote() const override {
        std::scoped_lock lock(mutex);
        return NodeId{ref.proved.value_or(Key{})};
    }
    std::string alpn() const override {
        std::scoped_lock lock(mutex);
        return selected_alpn;
    }
    TransportKind kind() const override {
        std::scoped_lock lock(mutex);
        return remote_ep.relay_index() ? TransportKind::relay : TransportKind::quic;
    }
    Result<Stream> open_stream() override { return split(open_bi()); }
    Result<Stream> accept_stream() override { return split(accept_bi()); }
    void close(std::uint32_t code, std::string_view reason) override {
        if (auto engine_ref = weak_.lock())
            engine_ref->post([self = shared_from_this(), code, why = std::string(reason)] { self->close_now(code, why); });
    }

    // ---- I/O thread ----
    Result<> init_client(const Key& expected, const std::string& alpn) {
        ref.expected = expected;
        return init({alpn}, random_cid(16), random_cid(SCID_LEN), NGTCP2_PROTO_VER_V1, nullptr);
    }
    Result<> init_server(const ngtcp2_pkt_hd& hd, const std::vector<std::string>& alpns) {
        return init(alpns, hd.scid, random_cid(SCID_LEN), hd.version, &hd);
    }

    void on_packet(const Address& from_local, const Address& from_remote, std::span<const std::uint8_t> data) {
        std::unique_lock lock(mutex);
        if (!live()) return;
        Address l = from_local, r = from_remote;
        ngtcp2_path path{l.addr(), r.addr(), nullptr};
        ngtcp2_pkt_info info{};
        if (const int rv = ngtcp2_conn_read_pkt(conn, &path, &info, data.data(), data.size(), now_ts()); rv != 0)
            read_failed_locked(rv);
    }

    // Sends what a batch of packets produced (or a client's first flight) and reports the handshake.
    void settle() {
        std::unique_lock lock(mutex);
        flush_locked();
        report(lock);
    }

    void close_now(std::uint64_t code, std::string_view reason) {
        std::unique_lock lock(mutex);
        if (!live()) return;
        ngtcp2_ccerr error;
        ngtcp2_ccerr_default(&error);
        ngtcp2_ccerr_set_application_error(&error, code, reinterpret_cast<const std::uint8_t*>(reason.data()), reason.size());
        send_close_locked(error);
        terminate_locked("closed");
        report(lock);
    }

    // Frees ngtcp2, TLS and the timer; the connection stays readable as closed.
    void release() {
        std::scoped_lock lock(mutex);
        if (state != State::closed) {
            state = State::closed;
            if (close_reason.empty()) close_reason = "closed";
        }
        timer_.reset();
        if (conn) ngtcp2_conn_del(std::exchange(conn, nullptr));
        if (tls) gnutls_deinit(std::exchange(tls, nullptr));
        cv.notify_all();
    }

    // Set before the first packet: the handshake finished (`error` empty) or failed.
    Notify on_handshake;
    std::vector<std::string> cids;

  private:
    [[nodiscard]] bool live() const { return conn && state != State::closed; }

    Result<> init(const std::vector<std::string>& alpns, const ngtcp2_cid& dcid, const ngtcp2_cid& scid, std::uint32_t version,
                  const ngtcp2_pkt_hd* hd) {
        auto session = tls_session(server, GNUTLS_NO_END_OF_EARLY_DATA, engine.creds.get(), alpns, ref);
        if (!session) return std::unexpected(session.error());
        tls = *session;
        if ((server ? ngtcp2_crypto_gnutls_configure_server_session(tls) : ngtcp2_crypto_gnutls_configure_client_session(tls)) != 0)
            return tls_error("QUIC session", GNUTLS_E_INTERNAL_ERROR);
        if (hd) engine.add_cid(hd->dcid, shared_from_this());
        ngtcp2_settings settings;
        ngtcp2_settings_default(&settings);
        settings.initial_ts = now_ts();
        settings.no_pmtud = 1;
        if (std::getenv("LOA_QUIC_LOG")) settings.log_printf = log_printf;
        ngtcp2_transport_params params;
        ngtcp2_transport_params_default(&params);
        params.initial_max_streams_bidi = params.initial_max_streams_uni = 100;
        params.initial_max_stream_data_bidi_local = params.initial_max_stream_data_bidi_remote = STREAM_WINDOW;
        params.initial_max_stream_data_uni = STREAM_WINDOW;
        params.initial_max_data = CONN_WINDOW;
        params.max_idle_timeout = static_cast<ngtcp2_duration>(IDLE_TIMEOUT.count()) * NGTCP2_MILLISECONDS;
        if (hd) {
            params.original_dcid = hd->dcid;
            params.original_dcid_present = 1;
            gnutls_rnd(GNUTLS_RND_RANDOM, params.stateless_reset_token, sizeof params.stateless_reset_token);
            params.stateless_reset_token_present = 1;
        }
        const auto cb = callbacks(server);
        ngtcp2_path path{local_ep.addr(), remote_ep.addr(), nullptr};
        const int rv = server ? ngtcp2_conn_server_new(&conn, &dcid, &scid, &path, version, &cb, &settings, &params, nullptr, this)
                              : ngtcp2_conn_client_new(&conn, &dcid, &scid, &path, version, &cb, &settings, &params, nullptr, this);
        if (rv != 0) return fail(Errc::io, std::format("QUIC: {}", ngtcp2_strerror(rv)));
        ngtcp2_conn_set_tls_native_handle(conn, tls);
        ngtcp2_conn_set_keep_alive_timeout(conn, static_cast<ngtcp2_duration>(KEEP_ALIVE.count()) * NGTCP2_MILLISECONDS);
        engine.add_cid(scid, shared_from_this());
        return {};
    }

    static Conn& self(void* user_data) { return *static_cast<Conn*>(user_data); }
    StreamState* stream_of(std::int64_t id) {
        auto it = streams.find(id);
        return it == streams.end() ? nullptr : it->second.get();
    }

    static ngtcp2_callbacks callbacks(bool server) {
        ngtcp2_callbacks cb{};
        if (server) cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
        else cb.client_initial = ngtcp2_crypto_client_initial_cb, cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
        cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
        cb.encrypt = ngtcp2_crypto_encrypt_cb;
        cb.decrypt = ngtcp2_crypto_decrypt_cb;
        cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
        cb.update_key = ngtcp2_crypto_update_key_cb;
        cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
        cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        cb.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
        cb.rand = [](std::uint8_t* dest, std::size_t len, const ngtcp2_rand_ctx*) { gnutls_rnd(GNUTLS_RND_RANDOM, dest, len); };
        cb.get_new_connection_id2 = [](ngtcp2_conn*, ngtcp2_cid* cid, ngtcp2_stateless_reset_token* token, std::size_t len, void* ud) {
            if (gnutls_rnd(GNUTLS_RND_RANDOM, cid->data, len) != 0) return int{NGTCP2_ERR_CALLBACK_FAILURE};
            cid->datalen = len;
            gnutls_rnd(GNUTLS_RND_RANDOM, token->data, sizeof token->data);
            self(ud).engine.add_cid(*cid, self(ud).shared_from_this());
            return 0;
        };
        cb.remove_connection_id = [](ngtcp2_conn*, const ngtcp2_cid* cid, void* ud) {
            self(ud).engine.remove_cid(*cid);
            return 0;
        };
        cb.handshake_completed = [](ngtcp2_conn*, void* ud) {
            auto& c = self(ud);
            gnutls_datum_t proto{};
            if (gnutls_alpn_get_selected_protocol(c.tls, &proto) == 0)
                c.selected_alpn.assign(reinterpret_cast<const char*>(proto.data), proto.size);
            c.state = State::established;
            c.cv.notify_all();
            return 0;
        };
        cb.stream_open = [](ngtcp2_conn*, std::int64_t id, void* ud) {
            if (!ngtcp2_is_bidi_stream(id)) return 0; // uni streams are drained and ignored
            auto& c = self(ud);
            auto s = std::make_shared<StreamState>(StreamState{.id = id});
            c.streams[id] = s;
            c.incoming.push_back(std::move(s));
            c.cv.notify_all();
            return 0;
        };
        cb.recv_stream_data = [](ngtcp2_conn* conn, std::uint32_t flags, std::int64_t id, std::uint64_t, const std::uint8_t* data,
                                 std::size_t len, void* ud, void*) {
            auto& c = self(ud);
            auto* s = c.stream_of(id);
            if (!s || s->rx_stopped) {
                ngtcp2_conn_extend_max_stream_offset(conn, id, len);
                ngtcp2_conn_extend_max_offset(conn, len);
                return 0;
            }
            const bool fin = flags & NGTCP2_STREAM_DATA_FLAG_FIN;
            const bool wake = s->rx_read == s->rx.size() || fin;
            s->rx.append(reinterpret_cast<const char*>(data), len);
            s->rx_fin = s->rx_fin || fin;
            if (wake) c.cv.notify_all();
            return 0;
        };
        cb.acked_stream_data_offset = [](ngtcp2_conn*, std::int64_t id, std::uint64_t offset, std::uint64_t len, void* ud, void*) {
            auto& c = self(ud);
            auto* s = c.stream_of(id);
            if (!s) return 0;
            const bool full = s->tx_end - s->tx_acked > MAX_BUFFERED;
            while (!s->tx.empty() && s->tx_acked + s->tx.front().size() <= offset + len) {
                s->tx_acked += s->tx.front().size();
                s->tx.pop_front();
            }
            if (full && s->tx_end - s->tx_acked <= MAX_BUFFERED) c.cv.notify_all();
            return 0;
        };
        cb.stream_close2 = [](ngtcp2_conn*, std::uint32_t, std::int64_t id, std::uint64_t rx_code, std::uint64_t, void* ud, void*) {
            auto& c = self(ud);
            if (auto* s = c.stream_of(id)) {
                s->closed = true;
                if (!s->rx_fin && !s->rx_reset) s->rx_reset = rx_code;
                c.streams.erase(id);
            }
            c.cv.notify_all();
            return 0;
        };
        cb.stream_reset = [](ngtcp2_conn*, std::int64_t id, std::uint64_t, std::uint64_t code, void* ud, void*) {
            if (auto* s = self(ud).stream_of(id)) s->rx_reset = code;
            self(ud).cv.notify_all();
            return 0;
        };
        cb.recv_stop_sending = [](ngtcp2_conn*, std::int64_t id, std::uint64_t code, void* ud, void*) {
            if (auto* s = self(ud).stream_of(id)) s->tx_stopped = code;
            self(ud).cv.notify_all();
            return 0;
        };
        cb.extend_max_local_streams_bidi = [](ngtcp2_conn*, std::uint64_t, void* ud) {
            self(ud).cv.notify_all();
            return 0;
        };
        return cb;
    }

    void read_failed_locked(int rv) {
        if (rv == NGTCP2_ERR_DRAINING) return terminate_locked(peer_reason(conn));
        if (rv == NGTCP2_ERR_CLOSING) return;
        if (rv == NGTCP2_ERR_DROP_CONN) return terminate_locked("connection dropped");
        if (rv != NGTCP2_ERR_CRYPTO) return abort_locked(rv);
        const auto alert = ngtcp2_conn_get_tls_alert2(conn);
        ngtcp2_ccerr error;
        ngtcp2_ccerr_default(&error);
        ngtcp2_ccerr_set_tls_alert(&error, alert, nullptr, 0);
        send_close_locked(error);
        if (ref.expected && ref.proved && *ref.expected != *ref.proved) terminate_locked("the peer proved a different node key");
        else terminate_locked(std::format("the cryptographic handshake failed: TLS alert {}", alert));
    }

    void abort_locked(int rv) {
        ngtcp2_ccerr error;
        ngtcp2_ccerr_default(&error);
        ngtcp2_ccerr_set_liberr(&error, rv, nullptr, 0);
        send_close_locked(error);
        terminate_locked(std::format("QUIC error: {}", ngtcp2_strerror(rv)));
    }

    void on_timer() {
        std::unique_lock lock(mutex);
        if (!live()) return;
        const int rv = ngtcp2_conn_handle_expiry(conn, now_ts());
        if (rv == NGTCP2_ERR_IDLE_CLOSE || rv == NGTCP2_ERR_HANDSHAKE_TIMEOUT) terminate_locked("timed out");
        else if (rv != 0) abort_locked(rv);
        else flush_locked();
        report(lock);
    }

    void send_close_locked(const ngtcp2_ccerr& error) {
        std::array<std::uint8_t, MAX_PACKET> buf;
        ngtcp2_path_storage ps;
        ngtcp2_path_storage_zero(&ps);
        ngtcp2_pkt_info info{};
        const auto n = ngtcp2_conn_write_connection_close(conn, &ps.path, &info, buf.data(), buf.size(), &error, now_ts());
        if (n > 0) engine.send_packet(Address::of(ps.path.remote), {buf.data(), static_cast<std::size_t>(n)});
    }

    void terminate_locked(std::string reason) {
        if (state == State::closed) return;
        state = State::closed;
        close_reason = std::move(reason);
        if (timer_) timer_->cancel();
        cv.notify_all();
        engine.post([self = shared_from_this()] { self->engine.retire(self); });
    }

    void report(std::unique_lock<std::mutex>& lock) {
        if (reported || state == State::handshaking) return;
        reported = true;
        const std::string error = state == State::established ? "" : close_reason;
        auto notify = on_handshake;
        lock.unlock();
        if (notify) notify(shared_from_this(), error);
    }

    void flush_locked() {
        if (!live()) return;
        std::vector<std::int64_t> ready;
        for (const auto& [id, s] : streams)
            if (pending(*s)) ready.push_back(id);
        const std::size_t max = std::min(MAX_PACKET, ngtcp2_conn_get_path_max_tx_udp_payload_size(conn));
        TxBatch batch(engine, std::clamp<std::size_t>(ngtcp2_conn_get_send_quantum2(conn) / max, 1, MAX_BATCH));
        const auto ts = now_ts();
        std::size_t next = 0;
        for (;;) {
            std::shared_ptr<StreamState> hold;
            for (; next < ready.size() && !hold; ++next)
                if (auto it = streams.find(ready[next]); it != streams.end() && pending(*it->second)) hold = it->second;
            if (hold) --next; // stay on it until it drains or blocks
            StreamState* s = hold.get();
            std::array<ngtcp2_vec, MAX_VECS> vec{};
            std::size_t count = 0;
            std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
            if (s && gather(*s, vec, count) && s->fin_wanted) flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
            ngtcp2_path_storage ps;
            ngtcp2_path_storage_zero(&ps);
            ngtcp2_pkt_info info{};
            ngtcp2_ssize accepted = -1;
            const auto n = ngtcp2_conn_writev_stream(conn, &ps.path, &info, batch.room(), max, &accepted, flags, s ? s->id : -1,
                                                     vec.data(), count, ts);
            if (s && accepted >= 0) {
                s->tx_sent += static_cast<std::uint64_t>(accepted);
                if ((flags & NGTCP2_WRITE_STREAM_FLAG_FIN) && s->tx_sent == s->tx_end) s->fin_sent = true;
            }
            if (n == NGTCP2_ERR_WRITE_MORE) continue;
            if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED || n == NGTCP2_ERR_STREAM_SHUT_WR || n == NGTCP2_ERR_STREAM_NOT_FOUND) {
                if (s && n != NGTCP2_ERR_STREAM_DATA_BLOCKED) s->tx_stopped = s->tx_stopped.value_or(0);
                ++next;
                continue;
            }
            if (n < 0) {
                batch.send();
                return abort_locked(static_cast<int>(n));
            }
            if (n == 0) break;
            batch.commit(Address::of(ps.path.remote), static_cast<std::size_t>(n));
        }
        ngtcp2_conn_update_pkt_tx_time(conn, ts);
        arm_timer_locked();
    }

    void arm_timer_locked() {
        if (!timer_) return;
        const auto expiry = ngtcp2_conn_get_expiry2(conn);
        if (expiry == UINT64_MAX) return (void)timer_->cancel();
        const auto now = now_ts();
        timer_->expires_after(std::chrono::nanoseconds(expiry > now ? expiry - now : 0));
        timer_->async_wait([weak = weak_from_this()](const std::error_code& ec) {
            if (auto c = weak.lock(); c && !ec) c->on_timer();
        });
    }

    void request_flush_locked() {
        if (flush_queued_) return;
        auto engine_ref = weak_.lock();
        if (!engine_ref) return;
        flush_queued_ = true;
        engine_ref->post([weak = weak_from_this()] {
            auto c = weak.lock();
            if (!c) return;
            std::unique_lock lock(c->mutex);
            c->flush_queued_ = false;
            c->flush_locked();
            c->report(lock);
        });
    }

    [[nodiscard]] std::unexpected<Error> lost_locked() const {
        return fail(Errc::io, "connection lost: " + (close_reason.empty() ? std::string("closed") : close_reason));
    }

  public: // ---- streams, any thread ----
    Result<Stream> split(Result<std::shared_ptr<StreamState>> s);

    Result<std::shared_ptr<StreamState>> open_bi() {
        std::unique_lock lock(mutex);
        for (;;) {
            if (!conn || state != State::established) return lost_locked();
            std::int64_t id = -1;
            const int rv = ngtcp2_conn_open_bidi_stream(conn, &id, nullptr);
            if (rv == 0) return streams[id] = std::make_shared<StreamState>(StreamState{.id = id});
            if (rv != NGTCP2_ERR_STREAM_ID_BLOCKED) return fail(Errc::io, ngtcp2_strerror(rv));
            cv.wait(lock);
        }
    }

    Result<std::shared_ptr<StreamState>> accept_bi() {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return !incoming.empty() || !live(); });
        if (incoming.empty()) return lost_locked();
        auto s = std::move(incoming.front());
        incoming.pop_front();
        return s;
    }

    Result<> write(StreamState& s, std::span<const std::uint8_t> data) {
        std::unique_lock lock(mutex);
        auto stopped = [&] { return fail(Errc::io, std::format("stream stopped by peer: error {}", *s.tx_stopped)); };
        if (!live()) return lost_locked();
        if (s.tx_stopped) return stopped();
        if (s.fin_wanted || s.closed) return fail(Errc::io, "stream already finished");
        for (std::size_t n = 0; !data.empty(); data = data.subspan(n)) {
            n = std::min(CHUNK, data.size());
            s.tx.emplace_back(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
            s.tx_end += n;
        }
        request_flush_locked();
        cv.wait(lock, [&] { return !live() || s.tx_stopped || s.closed || s.tx_end - s.tx_acked <= MAX_BUFFERED; });
        if (s.tx_stopped) return stopped();
        if (!live()) return lost_locked();
        return {};
    }

    Result<> finish(StreamState& s) {
        std::unique_lock lock(mutex);
        if (s.fin_wanted) return {};
        if (!live()) return lost_locked();
        if (s.tx_stopped) return fail(Errc::io, std::format("stream stopped by peer: error {}", *s.tx_stopped));
        s.fin_wanted = true;
        request_flush_locked();
        return {};
    }

    Result<std::size_t> read(StreamState& s, std::span<std::uint8_t> buf) {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return s.rx_read < s.rx.size() || s.rx_fin || s.rx_reset || !live(); });
        if (s.rx_read < s.rx.size()) {
            const auto n = std::min(buf.size(), s.rx.size() - s.rx_read);
            std::memcpy(buf.data(), s.rx.data() + s.rx_read, n);
            s.rx_read += n;
            if (s.rx_read == s.rx.size() || s.rx_read > CHUNK) s.rx.erase(0, std::exchange(s.rx_read, 0));
            if (live()) {
                if (streams.contains(s.id)) ngtcp2_conn_extend_max_stream_offset(conn, s.id, n);
                ngtcp2_conn_extend_max_offset(conn, n);
                credit_ += n;
                if (credit_ >= CREDIT_BATCH || s.rx.empty()) {
                    credit_ = 0;
                    request_flush_locked();
                }
            }
            return n;
        }
        if (s.rx_fin) return 0;
        if (s.rx_reset) return fail(Errc::io, std::format("stream reset by peer: error {}", *s.rx_reset));
        return lost_locked();
    }

    void drop_recv(StreamState& s) {
        std::unique_lock lock(mutex);
        if (s.rx_fin || s.rx_reset || s.closed || !live()) return;
        const auto unread = s.rx.size() - s.rx_read;
        s.rx_stopped = true;
        s.rx.clear();
        s.rx_read = 0;
        ngtcp2_conn_shutdown_stream_read(conn, 0, s.id, 0);
        ngtcp2_conn_extend_max_offset(conn, unread);
        request_flush_locked();
    }

  private:
    Engine& engine;
    mutable std::mutex mutex;
    std::condition_variable cv;
    ngtcp2_conn* conn = nullptr;
    gnutls_session_t tls = nullptr;
    SessionRef ref;
    const bool server;
    Address local_ep, remote_ep;
    State state = State::handshaking;
    std::string close_reason;
    std::string selected_alpn;
    std::map<std::int64_t, std::shared_ptr<StreamState>> streams;
    std::deque<std::shared_ptr<StreamState>> incoming;
    bool reported = false;
    std::weak_ptr<Engine> weak_;
    // Reset by `release` on the I/O thread, so no timer outlives the io_context.
    std::optional<asio::steady_timer> timer_;
    bool flush_queued_ = false;
    // Receive credit granted since the last flush request.
    std::size_t credit_ = 0;
};

struct QuicSend final : SendHalf {
    Half h;
    explicit QuicSend(Half half) : h(std::move(half)) {}
    ~QuicSend() override { (void)h.first->finish(*h.second); }
    Result<> write_all(std::span<const std::uint8_t> data) override { return h.first->write(*h.second, data); }
    Result<> shutdown() override { return h.first->finish(*h.second); }
};

struct QuicRecv final : RecvHalf {
    Half h;
    explicit QuicRecv(Half half) : h(std::move(half)) {}
    ~QuicRecv() override { h.first->drop_recv(*h.second); }
    Result<std::size_t> read(std::span<std::uint8_t> buf) override { return h.first->read(*h.second, buf); }
};

Result<Stream> Conn::split(Result<std::shared_ptr<StreamState>> s) {
    if (!s) return std::unexpected(s.error());
    return Stream{std::make_unique<QuicSend>(Half{shared_from_this(), *s}), std::make_unique<QuicRecv>(Half{shared_from_this(), *s})};
}

void Engine::settle(const std::vector<std::shared_ptr<Conn>>& conns) {
    for (const auto& conn : conns) conn->settle();
}

void Engine::add_cid(const ngtcp2_cid& cid, const std::shared_ptr<Conn>& conn) {
    auto key = cid_key(cid);
    by_cid_[key] = conn;
    conn->cids.push_back(std::move(key));
}

void Engine::retire(const std::shared_ptr<Conn>& conn, bool close) {
    if (close) conn->close_now(0, "");
    for (const auto& key : conn->cids)
        if (auto it = by_cid_.find(key); it != by_cid_.end() && it->second == conn) by_cid_.erase(it);
    conns_.erase(conn);
    conn->release();
}

std::shared_ptr<Conn> Engine::on_datagram(const Address& local, const Address& remote, std::span<const std::uint8_t> data) {
    ngtcp2_version_cid vc{};
    const int rv = ngtcp2_pkt_decode_version_cid(&vc, data.data(), data.size(), SCID_LEN);
    if (rv == NGTCP2_ERR_VERSION_NEGOTIATION) {
        std::array<std::uint8_t, 256> buf;
        const std::uint32_t versions[] = {NGTCP2_PROTO_VER_V1};
        std::uint8_t unused = 0;
        gnutls_rnd(GNUTLS_RND_NONCE, &unused, 1);
        const auto n = ngtcp2_pkt_write_version_negotiation(buf.data(), buf.size(), unused, vc.scid, vc.scidlen, vc.dcid,
                                                            vc.dcidlen, versions, 1);
        if (n > 0) send_packet(remote, {buf.data(), static_cast<std::size_t>(n)});
        return nullptr;
    }
    if (rv != 0) return nullptr;
    if (auto it = by_cid_.find(std::string(reinterpret_cast<const char*>(vc.dcid), vc.dcidlen)); it != by_cid_.end()) {
        auto conn = it->second;
        conn->on_packet(local, remote, data);
        return conn;
    }
    return data[0] & 0x80 ? accept(local, remote, data) : nullptr; // unknown short headers are dropped
}

std::shared_ptr<Conn> Engine::accept(const Address& local, const Address& remote, std::span<const std::uint8_t> data) {
    if (closing_ || config.alpns.empty()) return nullptr;
    ngtcp2_pkt_hd hd{};
    if (ngtcp2_accept(&hd, data.data(), data.size()) != 0) return nullptr;
    auto conn = std::make_shared<Conn>(*this, true, local, remote);
    conn->on_handshake = [this](const std::shared_ptr<Conn>& c, const std::string& error) {
        if (!error.empty()) runtime::log::debug("p2p", std::format("QUIC handshake failed: {}", error));
        else if (config.on_accept) config.on_accept(c);
    };
    if (auto r = conn->init_server(hd, config.alpns); !r) {
        runtime::log::debug("p2p", r.error().msg);
        retire(conn);
        return nullptr;
    }
    conns_.insert(conn);
    conn->on_packet(local, remote, data);
    return conn;
}

std::shared_ptr<Conn> Engine::launch(const Key& peer, const Address& to, const std::string& alpn, const Notify& notify) {
    auto conn = std::make_shared<Conn>(*this, false, to.relay_index() ? Address::relay(0) : local_, to);
    conn->on_handshake = notify;
    if (auto r = conn->init_client(peer, alpn); !r) {
        retire(conn);
        notify(conn, r.error().msg);
        return nullptr;
    }
    conns_.insert(conn);
    conn->settle();
    return conn;
}

Result<std::shared_ptr<Conn>> Engine::dial(const Key& peer, const std::vector<Address>& direct, const std::string& alpn) {
    if (closing_) return fail(Errc::io, "the endpoint is closed");
    if (direct.empty() && !relay_) return fail(Errc::io, "no addresses to dial");
    auto race = std::make_shared<Race>();
    race->total = direct.size() + (relay_ ? 1 : 0);
    Notify notify = [race](const std::shared_ptr<Conn>& c, const std::string& error) {
        if (!error.empty()) return race->lose(error);
        std::scoped_lock lock(race->mutex);
        if (!race->winner && !race->done) race->winner = c;
        race->cv.notify_all();
    };
    auto schedule = [&](std::chrono::milliseconds delay, std::optional<Address> to) {
        post([this, race, notify, peer, alpn, delay, to] {
            auto timer = std::make_shared<asio::steady_timer>(io, delay);
            timer->async_wait([this, timer, race, notify, peer, alpn, to](const std::error_code& ec) {
                if (ec || closing_) return race->lose("the endpoint is closed");
                {
                    std::scoped_lock lock(race->mutex);
                    if (race->done || race->winner) return;
                }
                auto conn = launch(peer, to ? *to : relay_address(peer), alpn, notify);
                if (!conn) return;
                std::unique_lock lock(race->mutex);
                if (!race->done) return race->attempts.push_back(conn);
                lock.unlock();
                conn->close_now(0, "");
            });
        });
    };
    for (std::size_t i = 0; i < direct.size(); ++i) schedule(STAGGER * static_cast<int>(i), direct[i]);
    if (relay_) schedule(direct.empty() ? 0ms : RELAY_AFTER + STAGGER * static_cast<int>(direct.size() - 1), std::nullopt);

    std::unique_lock lock(race->mutex);
    const auto deadline = std::chrono::steady_clock::now() + DIAL_TIMEOUT;
    while (!race->winner && race->failed < race->total && !closing_ && std::chrono::steady_clock::now() < deadline)
        race->cv.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + 50ms));
    race->done = true;
    auto winner = race->winner;
    const auto attempts = race->attempts;
    const auto error = race->error;
    const bool exhausted = race->failed >= race->total;
    lock.unlock();
    for (const auto& c : attempts)
        if (c != winner) c->close(0, "");
    if (winner) return winner;
    if (closing_) return fail(Errc::io, "the endpoint is closed");
    return fail(exhausted ? Errc::io : Errc::timeout, exhausted ? error : "timed out");
}

Result<Credentials> make_credentials(const Key& seed) {
    const auto public_key = trust::NodeIdentity::from_secret_bytes(seed).public_key().as_bytes();
    std::vector<std::uint8_t> spki(SPKI_PREFIX.begin(), SPKI_PREFIX.end());
    spki.insert(spki.end(), public_key.begin(), public_key.end());
    std::vector<std::uint8_t> pkcs8(PKCS8_PREFIX.begin(), PKCS8_PREFIX.end());
    pkcs8.insert(pkcs8.end(), seed.begin(), seed.end());
    gnutls_datum_t spki_d{spki.data(), static_cast<unsigned>(spki.size())};
    gnutls_datum_t key_d{pkcs8.data(), static_cast<unsigned>(pkcs8.size())};
    gnutls_certificate_credentials_t raw = nullptr;
    if (int rv = gnutls_certificate_allocate_credentials(&raw); rv < 0) return tls_error("credentials", rv);
    Credentials creds(raw);
    const int rv = gnutls_certificate_set_rawpk_key_mem(raw, &spki_d, &key_d, GNUTLS_X509_FMT_DER, nullptr, 0, nullptr, 0, 0);
    std::fill(pkcs8.begin(), pkcs8.end(), 0);
    if (rv < 0) return tls_error("raw public key", rv);
    gnutls_certificate_set_verify_function(raw, verify_peer);
    return creds;
}

Result<gnutls_session_t> tls_session(bool server, unsigned flags, gnutls_certificate_credentials_t creds,
                                     const std::vector<std::string>& alpns, SessionRef& ref) {
    gnutls_session_t tls = nullptr;
    if (int rv = gnutls_init(&tls, (server ? GNUTLS_SERVER : GNUTLS_CLIENT) | GNUTLS_ENABLE_RAWPK | flags); rv < 0)
        return tls_error("init", rv);
    std::vector<gnutls_datum_t> protocols;
    for (const auto& a : alpns)
        protocols.push_back({reinterpret_cast<unsigned char*>(const_cast<char*>(a.data())), static_cast<unsigned>(a.size())});
    int rv = gnutls_priority_set_direct(tls, PRIORITY, nullptr);
    if (rv >= 0) rv = gnutls_credentials_set(tls, GNUTLS_CRD_CERTIFICATE, creds);
    if (rv >= 0 && !protocols.empty())
        rv = gnutls_alpn_set_protocols(tls, protocols.data(), static_cast<unsigned>(protocols.size()), GNUTLS_ALPN_MANDATORY);
    if (rv < 0) {
        gnutls_deinit(tls);
        return tls_error("setup", rv);
    }
    if (server) gnutls_certificate_server_set_request(tls, GNUTLS_CERT_REQUIRE);
    gnutls_session_set_ptr(tls, &ref);
    return tls;
}

Result<Endpoint> parse_endpoint(std::string_view text) {
    const auto colon = text.rfind(':');
    auto host = text.substr(0, colon);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    std::uint16_t port = 0;
    const auto digits = colon == std::string_view::npos ? std::string_view() : text.substr(colon + 1);
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), port);
    std::error_code bad;
    const auto address = asio::ip::make_address(std::string(host), bad);
    if (digits.empty() || ec != std::errc{} || end != digits.data() + digits.size() || bad)
        return fail(Errc::invalid_argument, std::format("invalid address \"{}\"", text));
    return Endpoint(address, port);
}

SocketAddr endpoint_text(const Endpoint& ep) {
    const auto ip = ep.address().to_string();
    return ep.address().is_v6() ? std::format("[{}]:{}", ip, ep.port()) : std::format("{}:{}", ip, ep.port());
}

} // namespace loa::p2p::quic

namespace loa::p2p {

Quic::~Quic() { engine_->shutdown(); }

Result<std::shared_ptr<Quic>> Quic::bind(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                         const RelayConfig& relay, std::vector<std::string> alpns, Accept accept) {
    quic::Engine::Config config{.seed = seed};
    if (!relay.self_hosted.empty()) {
        auto url = quic::RelayUrl::parse(relay.self_hosted);
        if (!url) return std::unexpected(url.error());
        config.relay = std::move(*url);
    }
    const auto at = quic::parse_endpoint(bind);
    if (!at || !at->address().is_v4())
        return fail(Errc::invalid_argument, std::format("invalid address \"{}\": the QUIC endpoint binds IPv4", bind));
    config.bind = *at;
    config.alpns = std::move(alpns);
    config.on_accept = [accept = std::move(accept)](std::shared_ptr<quic::Conn> c) {
        std::thread([accept, conn = Connection(std::move(c))] { accept(conn); }).detach();
    };
    auto engine = quic::Engine::start(std::move(config));
    if (!engine) return std::unexpected(engine.error());
    return std::shared_ptr<Quic>(new Quic(std::move(*engine)));
}

Result<Connection> Quic::dial(const NodeId& peer, std::span<const SocketAddr> hints, std::string_view alpn) {
    const auto connect_error = [&](std::string why) {
        return fail(Errc::io, std::format("connecting to {}: {}", peer.to_string(), why));
    };
    std::vector<quic::Address> direct;
    for (const auto& hint : hints) {
        const auto at = quic::parse_endpoint(hint);
        if (!at) return connect_error("invalid address hint: " + hint);
        if (at->address().is_v4()) direct.push_back(quic::Address::of(*at)); // the socket is IPv4
    }
    auto dialed = engine_->dial(peer.as_bytes(), direct, std::string(alpn));
    if (!dialed) return connect_error(dialed.error().msg);
    Connection conn = std::move(*dialed);
    if (const auto proved = conn->remote(); proved != peer) {
        conn->close(CLOSE_WRONG_PEER, "wrong node identity");
        return fail(Errc::auth, std::format("expected node {}, the peer proved {}", peer.to_string(), proved.to_string()));
    }
    if (auto ok = check_alpn(peer, alpn, conn->alpn()); !ok) {
        conn->close(0, "");
        return std::unexpected(ok.error());
    }
    return conn;
}

std::vector<SocketAddr> Quic::local_addrs() const { return engine_->local_addrs(); }

void Quic::close() { engine_->shutdown(); }

} // namespace loa::p2p
