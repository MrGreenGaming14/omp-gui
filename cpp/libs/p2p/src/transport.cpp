// In-process pipes, the TCP fallback (TLS 1.3 on the node's raw key, as QUIC; one connection per stream) and `Net`.

#include <sys/socket.h>
#include <unistd.h>

#include <csignal>
#include <cstring>
#include <deque>
#include <format>
#include <future>

#include "loa/runtime/log.hpp"
#include "quic.hpp"

namespace loa::p2p {

Result<> RecvHalf::read_exact(std::span<std::uint8_t> buf) {
    while (!buf.empty()) {
        auto n = read(buf);
        if (!n) return std::unexpected(n.error());
        if (*n == 0) return fail(Errc::io, "early eof");
        buf = buf.subspan(*n);
    }
    return {};
}

Result<> check_alpn(const NodeId& peer, std::string_view asked, std::string_view got) {
    if (got == asked) return {};
    return fail(Errc::io, std::format("connecting to {}: the peer doesn't serve {}", peer.to_string(), asked));
}

namespace {

// An in-process pipe for `duplex`.
struct Pipe {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::uint8_t> data;
    std::size_t capacity;
    bool writer_done = false, reader_gone = false;
};

struct PipeSend final : SendHalf {
    std::shared_ptr<Pipe> p;
    explicit PipeSend(std::shared_ptr<Pipe> pipe) : p(std::move(pipe)) {}
    ~PipeSend() override { (void)shutdown(); }
    Result<> write_all(std::span<const std::uint8_t> data) override {
        std::unique_lock lock(p->mutex);
        while (!data.empty()) {
            p->changed.wait(lock, [&] { return p->reader_gone || p->data.size() < p->capacity; });
            if (p->reader_gone) return fail(Errc::io, "broken pipe");
            if (p->writer_done) return fail(Errc::io, "write after shutdown");
            const auto n = std::min(data.size(), p->capacity - p->data.size());
            p->data.insert(p->data.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
            data = data.subspan(n);
            p->changed.notify_all();
        }
        return {};
    }
    Result<> shutdown() override {
        std::lock_guard lock(p->mutex);
        p->writer_done = true;
        p->changed.notify_all();
        return {};
    }
};

struct PipeRecv final : RecvHalf {
    std::shared_ptr<Pipe> p;
    explicit PipeRecv(std::shared_ptr<Pipe> pipe) : p(std::move(pipe)) {}
    ~PipeRecv() override {
        std::lock_guard lock(p->mutex);
        p->reader_gone = true;
        p->changed.notify_all();
    }
    Result<std::size_t> read(std::span<std::uint8_t> buf) override {
        if (buf.empty()) return std::size_t{0};
        std::unique_lock lock(p->mutex);
        p->changed.wait(lock, [&] { return p->writer_done || !p->data.empty(); });
        const auto n = std::min(buf.size(), p->data.size());
        std::copy_n(p->data.begin(), n, buf.begin());
        p->data.erase(p->data.begin(), p->data.begin() + static_cast<std::ptrdiff_t>(n));
        p->changed.notify_all();
        return n;
    }
};

// A blocking TLS socket; one thread may read while another writes.
class TlsSocket {
  public:
    TlsSocket(int fd, gnutls_session_t tls) : fd_(fd), tls_(tls) {}
    ~TlsSocket() {
        gnutls_deinit(tls_);
        ::close(fd_);
    }
    // 0 at the end of the stream, also when the peer shut its side of the TCP connection.
    Result<std::size_t> read(std::span<std::uint8_t> buf) {
        for (;;) {
            const auto n = gnutls_record_recv(tls_, buf.data(), buf.size());
            if (n >= 0) return static_cast<std::size_t>(n);
            if (n == GNUTLS_E_PREMATURE_TERMINATION) return std::size_t{0};
            if (n != GNUTLS_E_AGAIN && n != GNUTLS_E_INTERRUPTED) return fail(Errc::io, gnutls_strerror(static_cast<int>(n)));
        }
    }
    Result<> write_all(std::span<const std::uint8_t> data) {
        while (!data.empty()) {
            const auto n = gnutls_record_send(tls_, data.data(), data.size());
            if (n == GNUTLS_E_AGAIN || n == GNUTLS_E_INTERRUPTED) continue;
            if (n < 0) return fail(Errc::io, gnutls_strerror(static_cast<int>(n)));
            data = data.subspan(static_cast<std::size_t>(n));
        }
        return {};
    }
    void shutdown(int how) { ::shutdown(fd_, how); }

  private:
    int fd_;
    gnutls_session_t tls_;
};

struct TcpSend final : SendHalf {
    std::shared_ptr<TlsSocket> s;
    explicit TcpSend(std::shared_ptr<TlsSocket> socket) : s(std::move(socket)) {}
    ~TcpSend() override { s->shutdown(SHUT_WR); }
    Result<> write_all(std::span<const std::uint8_t> data) override { return s->write_all(data); }
    Result<> shutdown() override {
        s->shutdown(SHUT_WR);
        return {};
    }
};

struct TcpRecv final : RecvHalf {
    std::shared_ptr<TlsSocket> s;
    explicit TcpRecv(std::shared_ptr<TlsSocket> socket) : s(std::move(socket)) {}
    ~TcpRecv() override { s->shutdown(SHUT_RD); }
    Result<std::size_t> read(std::span<std::uint8_t> buf) override { return s->read(buf); }
};

using Redial = std::function<Result<std::shared_ptr<TlsSocket>>()>;

// Every stream is its own TLS connection: the handshaken one first, then (dialing side) fresh ones.
class TcpConnection final : public Conn {
  public:
    TcpConnection(NodeId peer, std::string alpn, std::shared_ptr<TlsSocket> first, Redial redial)
        : peer_(peer), alpn_(std::move(alpn)), first_(std::move(first)), redial_(std::move(redial)) {}
    NodeId remote() const override { return peer_; }
    std::string alpn() const override { return alpn_; }
    TransportKind kind() const override { return TransportKind::tcp; }
    Result<Stream> open_stream() override {
        std::unique_lock lock(mutex_);
        auto socket = std::exchange(first_, nullptr);
        if (!socket && (closed_ || !redial_)) return fail(Errc::io, "TCP connection ended");
        if (!socket) {
            lock.unlock();
            auto fresh = redial_();
            if (!fresh) return std::unexpected(fresh.error());
            lock.lock();
            socket = std::move(*fresh);
        }
        open_.push_back(socket);
        return Stream{std::make_unique<TcpSend>(socket), std::make_unique<TcpRecv>(socket)};
    }
    Result<Stream> accept_stream() override { return open_stream(); }
    void close(std::uint32_t, std::string_view) override {
        std::scoped_lock lock(mutex_);
        closed_ = true;
        first_.reset();
        for (const auto& weak : open_)
            if (auto socket = weak.lock()) socket->shutdown(SHUT_RDWR);
    }

  private:
    NodeId peer_;
    std::string alpn_;
    std::mutex mutex_;
    std::shared_ptr<TlsSocket> first_;
    Redial redial_;
    std::vector<std::weak_ptr<TlsSocket>> open_;
    bool closed_ = false;
};

struct Handshaken {
    std::shared_ptr<TlsSocket> socket;
    NodeId peer;
    std::string alpn;
};

Result<Handshaken> handshake(int fd, gnutls_certificate_credentials_t creds, const std::vector<std::string>& alpns,
                             bool server, std::optional<NodeId> expected) {
    quic::SessionRef ref;
    if (expected) ref.expected = expected->bytes;
    auto tls = quic::tls_session(server, GNUTLS_NO_TICKETS, creds, alpns, ref);
    if (!tls) {
        ::close(fd);
        return std::unexpected(tls.error());
    }
    auto socket = std::make_shared<TlsSocket>(fd, *tls);
    gnutls_transport_set_int(*tls, fd);
    gnutls_handshake_set_timeout(*tls, static_cast<unsigned>(CALL_TIMEOUT.count()));
    int rv = 0;
    do rv = gnutls_handshake(*tls);
    while (rv < 0 && gnutls_error_is_fatal(rv) == 0);
    gnutls_session_set_ptr(*tls, nullptr);
    if (ref.expected && ref.proved && *ref.expected != *ref.proved)
        return fail(Errc::auth, std::format("expected node {}, the peer proved {}", expected->to_string(), NodeId{*ref.proved}.to_string()));
    if (rv < 0 || !ref.proved) return fail(Errc::io, std::format("TLS handshake: {}", gnutls_strerror(rv)));
    gnutls_datum_t proto{};
    gnutls_alpn_get_selected_protocol(*tls, &proto);
    return Handshaken{std::move(socket), NodeId{*ref.proved}, std::string(proto.data, proto.data + proto.size)};
}

} // namespace

std::pair<Stream, Stream> duplex(std::size_t capacity) {
    auto ab = std::make_shared<Pipe>(), ba = std::make_shared<Pipe>();
    ab->capacity = ba->capacity = capacity;
    return {Stream{std::make_unique<PipeSend>(ab), std::make_unique<PipeRecv>(ba)},
            Stream{std::make_unique<PipeSend>(ba), std::make_unique<PipeRecv>(ab)}};
}

// A TCP listener and dialer on the node key.
class Tcp : public std::enable_shared_from_this<Tcp> {
  public:
    quic::Credentials creds;
    std::vector<std::string> alpns;
    Accept accept;
    int listener = -1;
    SocketAddr addr;
    std::mutex mutex;
    bool closing = false;
    std::thread accept_thread;

    ~Tcp() { shutdown(); }

    static Result<std::shared_ptr<Tcp>> bind(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                             std::vector<std::string> labels, Accept accept) {
        static std::once_flag sigpipe;
        std::call_once(sigpipe, [] { std::signal(SIGPIPE, SIG_IGN); });
        auto creds = quic::make_credentials(seed);
        if (!creds) return std::unexpected(creds.error());
        auto target = quic::parse_endpoint(bind);
        if (!target) return std::unexpected(target.error());
        auto tcp = std::make_shared<Tcp>();
        tcp->creds = std::move(*creds);
        tcp->alpns = std::move(labels);
        tcp->accept = std::move(accept);
        const int fd = ::socket(target->protocol().family(), SOCK_STREAM | SOCK_CLOEXEC, 0);
        const int one = 1;
        if (fd >= 0) ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (fd < 0 || ::bind(fd, target->data(), static_cast<socklen_t>(target->size())) != 0 || ::listen(fd, 1024) != 0) {
            auto reason = std::strerror(errno);
            if (fd >= 0) ::close(fd);
            return fail(Errc::io, reason);
        }
        quic::Endpoint local;
        socklen_t len = static_cast<socklen_t>(local.capacity());
        ::getsockname(fd, local.data(), &len);
        local.resize(len);
        tcp->listener = fd;
        tcp->addr = quic::endpoint_text(local);
        tcp->accept_thread = std::thread([raw = tcp.get()] { raw->accept_loop(); });
        return tcp;
    }

    void accept_loop() {
        for (;;) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0) {
                if (std::scoped_lock lock(mutex); closing) return;
                if (errno == EINTR || errno == ECONNABORTED || errno == EMFILE || errno == ENFILE) continue;
                return;
            }
            std::thread([self = shared_from_this(), fd] {
                auto done = handshake(fd, self->creds.get(), self->alpns, true, std::nullopt);
                if (done && done->alpn.empty()) done = fail(Errc::protocol, "no shared ALPN");
                if (!done) return runtime::log::debug("p2p", "TCP peer handshake ended: " + done.error().to_string());
                self->accept(std::make_shared<TcpConnection>(done->peer, std::move(done->alpn), std::move(done->socket), nullptr));
            }).detach();
        }
    }

    void shutdown() {
        {
            std::scoped_lock lock(mutex);
            if (std::exchange(closing, true)) return;
            ::shutdown(listener, SHUT_RDWR);
        }
        if (accept_thread.joinable()) accept_thread.join();
        ::close(listener);
    }

    Result<Handshaken> dial(std::optional<NodeId> expected, const SocketAddr& to, const std::string& alpn) {
        auto target = quic::parse_endpoint(to);
        if (!target) return std::unexpected(target.error());
        const int fd = ::socket(target->protocol().family(), SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0 || ::connect(fd, target->data(), static_cast<socklen_t>(target->size())) != 0) {
            auto reason = std::strerror(errno);
            if (fd >= 0) ::close(fd);
            return fail(Errc::io, std::format("connecting to {}: {}", to, reason));
        }
        auto done = handshake(fd, creds.get(), {alpn}, false, expected);
        if (!done && done.error().code != Errc::auth) return fail(Errc::io, std::format("connecting to {}: {}", to, done.error().msg));
        return done;
    }

    Result<Connection> connect(std::optional<NodeId> expected, const SocketAddr& to, std::string_view alpn) {
        auto first = dial(expected, to, std::string(alpn));
        if (!first) return std::unexpected(first.error());
        if (auto ok = check_alpn(first->peer, alpn, first->alpn); !ok) return std::unexpected(ok.error());
        const auto peer = first->peer;
        Redial redial = [self = shared_from_this(), peer, to, a = first->alpn]() -> Result<std::shared_ptr<TlsSocket>> {
            auto next = self->dial(peer, to, a);
            if (!next) return std::unexpected(next.error());
            return std::move(next->socket);
        };
        return Connection(std::make_shared<TcpConnection>(peer, first->alpn, std::move(first->socket), std::move(redial)));
    }
};

Result<std::unique_ptr<Net>> Net::start(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                        const RelayConfig& relay, std::vector<std::string> alpns, Accept accept) {
    auto tcp = Tcp::bind(seed, bind, alpns, accept);
    if (!tcp) return std::unexpected(tcp.error());
    auto quic = quic::bind(seed, bind, relay, std::move(alpns), std::move(accept));
    if (!quic) return std::unexpected(quic.error());
    return std::unique_ptr<Net>(new Net(std::move(*quic), std::move(*tcp)));
}

Net::~Net() { close(); }

Result<Connection> Net::dial(const NodeId& peer, std::span<const SocketAddr> hints, std::string_view alpn) const {
    // QUIC on its own thread for `QUIC_TIMEOUT`; a late QUIC connection is closed by whoever holds it last.
    auto done = std::make_shared<std::promise<Result<Connection>>>();
    auto quick = done->get_future();
    std::thread([quic = quic_, peer, owned = std::vector<SocketAddr>(hints.begin(), hints.end()), a = std::string(alpn),
                 done] { done->set_value(quic::dial(*quic, peer, owned, a)); }).detach();
    std::optional<Error> last;
    if (quick.wait_for(QUIC_TIMEOUT) == std::future_status::ready) {
        auto conn = quick.get();
        if (conn) return conn;
        last = conn.error();
    }
    for (const auto& addr : hints) {
        auto conn = tcp_->connect(peer, addr, alpn);
        if (conn || conn.error().code == Errc::auth) return conn;
        last = conn.error();
    }
    if (last) return std::unexpected(*last);
    return fail(Errc::timeout, std::format("connecting to {}: no transport answered", peer.to_string()));
}

Result<Connection> Net::dial_any(const SocketAddr& addr, std::string_view alpn) const {
    return tcp_->connect(std::nullopt, addr, alpn);
}

std::vector<SocketAddr> Net::udp_addrs() const { return quic::local_addrs(*quic_); }

SocketAddr Net::tcp_addr() const { return tcp_->addr; }

void Net::close() {
    quic::close(*quic_);
    tcp_->shutdown();
}

} // namespace loa::p2p
