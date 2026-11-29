#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <deque>
#include <format>
#include <future>
#include <mutex>
#include <thread>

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

// The first byte of every yamux stream: an application stream (1 was datagrams).
constexpr std::uint8_t STREAM_FRAME = 0;
// Accepted streams waiting for `accept_stream`.
constexpr std::size_t TCP_QUEUE = 64;

// An in-process pipe for `duplex`.
struct Pipe {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<std::uint8_t> data;
    std::size_t capacity;
    bool writer_done = false, reader_gone = false;
    explicit Pipe(std::size_t cap) : capacity(cap) {}
};

class PipeSend final : public SendHalf {
  public:
    explicit PipeSend(std::shared_ptr<Pipe> pipe) : pipe_(std::move(pipe)) {}
    ~PipeSend() override { (void)shutdown(); }
    Result<> write_all(std::span<const std::uint8_t> data) override {
        std::unique_lock lock(pipe_->mutex);
        while (!data.empty()) {
            pipe_->changed.wait(lock, [&] { return pipe_->reader_gone || pipe_->data.size() < pipe_->capacity; });
            if (pipe_->reader_gone) return fail(Errc::io, "broken pipe");
            if (pipe_->writer_done) return fail(Errc::io, "write after shutdown");
            const auto n = std::min(data.size(), pipe_->capacity - pipe_->data.size());
            pipe_->data.insert(pipe_->data.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
            data = data.subspan(n);
            pipe_->changed.notify_all();
        }
        return {};
    }
    Result<> shutdown() override {
        std::lock_guard lock(pipe_->mutex);
        pipe_->writer_done = true;
        pipe_->changed.notify_all();
        return {};
    }

  private:
    std::shared_ptr<Pipe> pipe_;
};

class PipeRecv final : public RecvHalf {
  public:
    explicit PipeRecv(std::shared_ptr<Pipe> pipe) : pipe_(std::move(pipe)) {}
    ~PipeRecv() override {
        std::lock_guard lock(pipe_->mutex);
        pipe_->reader_gone = true;
        pipe_->changed.notify_all();
    }
    Result<std::size_t> read(std::span<std::uint8_t> buf) override {
        if (buf.empty()) return std::size_t{0};
        std::unique_lock lock(pipe_->mutex);
        pipe_->changed.wait(lock, [&] { return pipe_->writer_done || !pipe_->data.empty(); });
        const auto n = std::min(buf.size(), pipe_->data.size());
        std::copy_n(pipe_->data.begin(), n, buf.begin());
        pipe_->data.erase(pipe_->data.begin(), pipe_->data.begin() + static_cast<std::ptrdiff_t>(n));
        pipe_->changed.notify_all();
        return n;
    }

  private:
    std::shared_ptr<Pipe> pipe_;
};

template <auto F>
struct Free {
    template <class T>
    void operator()(T* p) const noexcept { F(p); }
};
using Pkey = std::unique_ptr<EVP_PKEY, Free<EVP_PKEY_free>>;
using Cert = std::unique_ptr<X509, Free<X509_free>>;
using Ctx = std::unique_ptr<SSL_CTX, Free<SSL_CTX_free>>;
using Ssl = std::unique_ptr<SSL, Free<SSL_free>>;

std::string ssl_errors() {
    std::string out;
    while (const auto code = ERR_get_error()) {
        char buf[256];
        ERR_error_string_n(code, buf, sizeof buf);
        if (!out.empty()) out += "; ";
        out += buf;
    }
    return out.empty() ? "TLS failure" : out;
}

std::unexpected<Error> net_error(std::string_view what) {
    return fail(Errc::io, std::format("{}: {}", what, ssl_errors()));
}

struct Identity {
    Pkey key;
    Cert cert;
};

Result<Identity> make_identity(const std::array<std::uint8_t, 32>& seed) {
    Pkey key(EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size()));
    if (!key) return net_error("ed25519 key");
    Cert cert(X509_new());
    if (!cert) return net_error("certificate");
    std::array<std::uint8_t, 16> serial{};
    RAND_bytes(serial.data(), serial.size());
    serial[0] &= 0x7f;
    std::unique_ptr<BIGNUM, Free<BN_free>> bn(BN_bin2bn(serial.data(), serial.size(), nullptr));
    X509_NAME* name = X509_get_subject_name(cert.get());
    const bool ok =
        X509_set_version(cert.get(), X509_VERSION_3) == 1 && bn &&
        BN_to_ASN1_INTEGER(bn.get(), X509_get_serialNumber(cert.get())) &&
        ASN1_TIME_set_string_X509(X509_getm_notBefore(cert.get()), "19750101000000Z") == 1 &&
        ASN1_TIME_set_string_X509(X509_getm_notAfter(cert.get()), "40960101000000Z") == 1 &&
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8,
                                   reinterpret_cast<const unsigned char*>("rcgen self signed cert"), -1, -1, 0) == 1 &&
        X509_set_issuer_name(cert.get(), name) == 1 && X509_set_pubkey(cert.get(), key.get()) == 1;
    if (!ok) return net_error("certificate");
    X509V3_CTX v3;
    X509V3_set_ctx_nodb(&v3);
    X509V3_set_ctx(&v3, cert.get(), cert.get(), nullptr, nullptr, 0);
    std::unique_ptr<X509_EXTENSION, Free<X509_EXTENSION_free>> san(
        X509V3_EXT_conf_nid(nullptr, &v3, NID_subject_alt_name, "DNS:localhost"));
    if (!san || X509_add_ext(cert.get(), san.get(), -1) != 1) return net_error("certificate");
    if (X509_sign(cert.get(), key.get(), nullptr) <= 0) return net_error("certificate signature");
    return Identity{std::move(key), std::move(cert)};
}

Result<NodeId> id_of(X509* cert) {
    const auto invalid = [] { return fail(Errc::invalid_argument, "not an Ed25519 node certificate"); };
    unsigned char* out = nullptr;
    const int len = i2d_X509_PUBKEY(X509_get_X509_PUBKEY(cert), &out);
    if (len <= 0) return invalid();
    const std::span<const std::uint8_t> spki(out, static_cast<std::size_t>(len));
    const bool ed25519 = spki.size() == ED25519_SPKI_PREFIX.size() + 32 &&
                         std::equal(ED25519_SPKI_PREFIX.begin(), ED25519_SPKI_PREFIX.end(), spki.begin());
    std::string hex;
    if (ed25519)
        for (auto b : spki.subspan(ED25519_SPKI_PREFIX.size())) hex += std::format("{:02x}", b);
    OPENSSL_free(out);
    if (!ed25519) return invalid();
    auto key = NodeId::parse(hex); // curve check, as `NodeId::from_bytes`
    if (!key) return fail(Errc::invalid_argument, key.error().to_string());
    return *key;
}

struct Verify {
    std::optional<NodeId> expected;
    std::string error;
};

int verify_node(X509_STORE_CTX* store, void*) {
    auto* ssl = static_cast<SSL*>(X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx()));
    auto* verify = ssl ? static_cast<Verify*>(SSL_get_app_data(ssl)) : nullptr;
    const auto refuse = [&](std::string why) {
        if (verify) verify->error = std::move(why);
        X509_STORE_CTX_set_error(store, X509_V_ERR_APPLICATION_VERIFICATION);
        return 0;
    };
    STACK_OF(X509)* chain = X509_STORE_CTX_get0_untrusted(store);
    if (!chain || sk_X509_num(chain) != 1) return refuse("node certificate must be a single leaf");
    auto id = id_of(X509_STORE_CTX_get0_cert(store));
    if (!id) return refuse(id.error().to_string());
    if (verify && verify->expected && *verify->expected != *id)
        return refuse("remote node key differs from requested peer");
    return 1;
}

// `arg` is the served labels in wire format, in preference order.
int select_alpn(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in, unsigned inlen, void* arg) {
    const auto& served = *static_cast<const Bytes*>(arg);
    if (served.empty()) return SSL_TLSEXT_ERR_NOACK;
    unsigned char* chosen = nullptr;
    if (SSL_select_next_proto(&chosen, outlen, served.data(), static_cast<unsigned>(served.size()), in, inlen) != OPENSSL_NPN_NEGOTIATED)
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    *out = chosen;
    return SSL_TLSEXT_ERR_OK;
}

Result<Ctx> make_ctx(const Identity& id) {
    Ctx ctx(SSL_CTX_new(TLS_method()));
    const bool ok = ctx && SSL_CTX_set_min_proto_version(ctx.get(), TLS1_3_VERSION) == 1 &&
                    SSL_CTX_set_max_proto_version(ctx.get(), TLS1_3_VERSION) == 1 &&
                    SSL_CTX_use_certificate(ctx.get(), id.cert.get()) == 1 &&
                    SSL_CTX_use_PrivateKey(ctx.get(), id.key.get()) == 1 &&
                    SSL_CTX_set1_sigalgs_list(ctx.get(), "ed25519") == 1 &&
                    SSL_CTX_set1_client_sigalgs_list(ctx.get(), "ed25519") == 1 &&
                    SSL_CTX_set_num_tickets(ctx.get(), 0) == 1;
    if (!ok) return net_error("TLS config");
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    SSL_CTX_set_cert_verify_callback(ctx.get(), verify_node, nullptr);
    SSL_CTX_set_options(ctx.get(), SSL_OP_IGNORE_UNEXPECTED_EOF | SSL_OP_NO_TICKET);
    SSL_CTX_set_mode(ctx.get(), SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    return ctx;
}

struct Addr {
    sockaddr_storage storage{};
    socklen_t len = 0;
    int family() const { return storage.ss_family; }
    const sockaddr* get() const { return reinterpret_cast<const sockaddr*>(&storage); }
};

Result<Addr> parse_addr(const SocketAddr& text) {
    const auto bad = [&] { return fail(Errc::invalid_argument, std::format("invalid address \"{}\"", text)); };
    const bool v6 = text.starts_with('[');
    const auto colon = v6 ? text.find("]:") : text.rfind(':');
    if (colon == std::string::npos) return bad();
    const auto host = v6 ? text.substr(1, colon - 1) : text.substr(0, colon);
    const std::string_view port = std::string_view(text).substr(colon + (v6 ? 2 : 1));
    unsigned p = 0;
    const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), p);
    if (port.empty() || port.size() > 5 || ec != std::errc{} || end != port.data() + port.size() || p > 65535) return bad();
    Addr addr;
    auto& v4 = reinterpret_cast<sockaddr_in&>(addr.storage);
    auto& in6 = reinterpret_cast<sockaddr_in6&>(addr.storage);
    addr.storage.ss_family = v6 ? AF_INET6 : AF_INET;
    (v6 ? in6.sin6_port : v4.sin_port) = htons(static_cast<std::uint16_t>(p));
    addr.len = v6 ? sizeof in6 : sizeof v4;
    if (inet_pton(addr.family(), host.c_str(), v6 ? static_cast<void*>(&in6.sin6_addr) : &v4.sin_addr) != 1) return bad();
    return addr;
}

SocketAddr format_addr(const sockaddr_storage& s) {
    char buf[INET6_ADDRSTRLEN] = {};
    const bool v6 = s.ss_family == AF_INET6;
    const auto& v4 = reinterpret_cast<const sockaddr_in&>(s);
    const auto& in6 = reinterpret_cast<const sockaddr_in6&>(s);
    inet_ntop(s.ss_family, v6 ? static_cast<const void*>(&in6.sin6_addr) : &v4.sin_addr, buf, sizeof buf);
    return v6 ? std::format("[{}]:{}", buf, ntohs(in6.sin6_port)) : std::format("{}:{}", buf, ntohs(v4.sin_port));
}

std::string errno_text() { return std::strerror(errno); }

class TlsSocket final : public Socket {
  public:
    TlsSocket(Ssl ssl, int fd, std::unique_ptr<Verify> verify)
        : ssl_(std::move(ssl)), fd_(fd), verify_(std::move(verify)) {
        ::fcntl(fd_, F_SETFL, ::fcntl(fd_, F_GETFL) | O_NONBLOCK);
    }
    ~TlsSocket() override {
        ssl_.reset();
        ::close(fd_);
    }

    Result<std::size_t> read(std::span<std::uint8_t> buf) override {
        return pump(true, [&] { return SSL_read(ssl_.get(), buf.data(), clamp(buf.size())); });
    }

    Result<> write_all(std::span<const std::uint8_t> data) override {
        while (!data.empty()) {
            auto n = pump(false, [&] { return SSL_write(ssl_.get(), data.data(), clamp(data.size())); });
            if (!n) return std::unexpected(n.error());
            data = data.subspan(*n);
        }
        return {};
    }

    void shutdown() override {
        std::lock_guard lock(mutex_);
        if (std::exchange(down_, true)) return;
        ERR_clear_error();
        SSL_shutdown(ssl_.get()); // best effort close_notify
        ::shutdown(fd_, SHUT_RDWR);
    }

  private:
    static int clamp(std::size_t n) { return static_cast<int>(std::min<std::size_t>(n, INT32_MAX)); }

    // Runs `op` until it moves bytes; 0 is a clean end of stream when reading.
    template <class Op>
    Result<std::size_t> pump(bool reading, Op op) {
        for (;;) {
            int code = 0;
            {
                std::lock_guard lock(mutex_);
                if (down_) return reading ? Result<std::size_t>(0) : fail(Errc::io, "connection is closed");
                ERR_clear_error();
                const int n = op();
                if (n > 0) return static_cast<std::size_t>(n);
                code = SSL_get_error(ssl_.get(), n);
                if (reading && (code == SSL_ERROR_ZERO_RETURN || (code == SSL_ERROR_SYSCALL && ERR_peek_error() == 0)))
                    return std::size_t{0};
                if (code != SSL_ERROR_WANT_READ && code != SSL_ERROR_WANT_WRITE) return fail(Errc::io, ssl_errors());
            }
            pollfd p{fd_, static_cast<short>(code == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT), 0};
            ::poll(&p, 1, 50);
        }
    }

    std::mutex mutex_;
    Ssl ssl_;
    int fd_;
    std::unique_ptr<Verify> verify_;
    bool down_ = false;
};

struct Inbound {
    std::mutex m;
    std::condition_variable cv;
    std::deque<Stream> queue;
    bool done = false;
};

Error closed_error() { return Error(Errc::io, "TCP connection ended"); }

class TcpConnection final : public Conn {
  public:
    TcpConnection(std::shared_ptr<Mux> session, NodeId peer, std::string alpn)
        : session_(std::move(session)), peer_(peer), alpn_(std::move(alpn)), inbound_(std::make_shared<Inbound>()) {
        std::thread([session = session_, inbound = inbound_] {
            while (auto stream = session->accept()) {
                std::thread([inbound, s = std::move(*stream)]() mutable {
                    std::uint8_t kind = 0xff;
                    if (!s.recv->read_exact(std::span(&kind, 1)) || kind != STREAM_FRAME) return;
                    std::unique_lock lock(inbound->m);
                    inbound->cv.wait(lock, [&] { return inbound->done || inbound->queue.size() < TCP_QUEUE; });
                    if (inbound->done) return;
                    inbound->queue.push_back(std::move(s));
                    inbound->cv.notify_all();
                }).detach();
            }
            std::lock_guard lock(inbound->m);
            inbound->done = true;
            inbound->cv.notify_all();
        }).detach();
    }
    ~TcpConnection() override { session_->close("connection handles dropped"); }

    NodeId remote() const override { return peer_; }
    std::string alpn() const override { return alpn_; }
    TransportKind kind() const override { return TransportKind::tcp; }

    Result<Stream> open_stream() override {
        auto stream = session_->open();
        if (!stream) return std::unexpected(closed_error());
        const std::uint8_t kind = STREAM_FRAME;
        if (auto ok = stream->send->write_all(std::span(&kind, 1)); !ok) return std::unexpected(ok.error());
        return stream;
    }

    Result<Stream> accept_stream() override {
        std::unique_lock lock(inbound_->m);
        inbound_->cv.wait(lock, [&] { return inbound_->done || !inbound_->queue.empty(); });
        if (inbound_->queue.empty()) return std::unexpected(closed_error());
        auto s = std::move(inbound_->queue.front());
        inbound_->queue.pop_front();
        inbound_->cv.notify_all();
        return s;
    }

    void close(std::uint32_t code, std::string_view reason) override {
        session_->close(std::format("{}: {}", code, reason));
    }

    std::string closed() override { return session_->closed(); }

  private:
    std::shared_ptr<Mux> session_;
    NodeId peer_;
    std::string alpn_;
    std::shared_ptr<Inbound> inbound_;
};

struct Handshaken {
    std::shared_ptr<TlsSocket> socket;
    NodeId peer;
    std::string alpn;
};

Result<Handshaken> handshake(SSL_CTX* ctx, int fd, std::optional<NodeId> expected, std::string_view alpn, bool client) {
    Ssl ssl(SSL_new(ctx));
    if (!ssl) {
        ::close(fd);
        return net_error("TLS session");
    }
    auto verify = std::make_unique<Verify>(Verify{expected, {}});
    SSL_set_app_data(ssl.get(), verify.get());
    SSL_set_fd(ssl.get(), fd);
    if (client) {
        Bytes protos{static_cast<std::uint8_t>(alpn.size())};
        protos.insert(protos.end(), alpn.begin(), alpn.end());
        SSL_set_tlsext_host_name(ssl.get(), "localhost");
        SSL_set_alpn_protos(ssl.get(), protos.data(), static_cast<unsigned>(protos.size()));
    }
    ERR_clear_error();
    if ((client ? SSL_connect(ssl.get()) : SSL_accept(ssl.get())) != 1) {
        std::string why = verify->error.empty() ? ssl_errors() : verify->error;
        ssl.reset();
        ::close(fd);
        return fail(Errc::io, why);
    }
    X509* cert = SSL_get0_peer_certificate(ssl.get());
    if (!cert) {
        ::close(fd);
        return fail(Errc::io, "the peer sent no certificate");
    }
    auto peer = id_of(cert);
    const unsigned char* selected = nullptr;
    unsigned selected_len = 0;
    SSL_get0_alpn_selected(ssl.get(), &selected, &selected_len);
    std::string negotiated(selected, selected + selected_len);
    auto socket = std::make_shared<TlsSocket>(std::move(ssl), fd, std::move(verify));
    if (!peer) return std::unexpected(peer.error());
    return Handshaken{std::move(socket), *peer, std::move(negotiated)};
}


} // namespace

std::pair<Stream, Stream> duplex(std::size_t capacity) {
    auto ab = std::make_shared<Pipe>(capacity), ba = std::make_shared<Pipe>(capacity);
    return {Stream{std::make_unique<PipeSend>(ab), std::make_unique<PipeRecv>(ba)},
            Stream{std::make_unique<PipeSend>(ba), std::make_unique<PipeRecv>(ab)}};
}

// A TCP listener and dialer with TLS 1.3 on the node key, one yamux session per connection.
class Tcp : public std::enable_shared_from_this<Tcp> {
  public:
    Ctx server, client;
    Bytes alpns; // wire format
    Accept accept;
    int listener = -1;
    SocketAddr addr;
    std::mutex m;
    bool closing = false;
    std::thread accept_thread;

    ~Tcp() { shutdown(); }

    static Result<std::shared_ptr<Tcp>> bind(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                             const std::vector<std::string>& labels, Accept accept) {
        static std::once_flag sigpipe;
        std::call_once(sigpipe, [] { std::signal(SIGPIPE, SIG_IGN); });
        auto id = make_identity(seed);
        if (!id) return std::unexpected(id.error());
        auto server = make_ctx(*id);
        auto client = make_ctx(*id);
        if (!server || !client) return std::unexpected(server ? client.error() : server.error());
        auto target = parse_addr(bind);
        if (!target) return std::unexpected(target.error());
        auto tcp = std::make_shared<Tcp>();
        tcp->server = std::move(*server);
        tcp->client = std::move(*client);
        for (const auto& label : labels) {
            tcp->alpns.push_back(static_cast<std::uint8_t>(label.size()));
            tcp->alpns.insert(tcp->alpns.end(), label.begin(), label.end());
        }
        tcp->accept = std::move(accept);
        SSL_CTX_set_alpn_select_cb(tcp->server.get(), select_alpn, &tcp->alpns);
        const int fd = ::socket(target->family(), SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return fail(Errc::io, errno_text());
        const int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (::bind(fd, target->get(), target->len) != 0 || ::listen(fd, 1024) != 0) {
            auto reason = errno_text();
            ::close(fd);
            return fail(Errc::io, reason);
        }
        sockaddr_storage local{};
        socklen_t len = sizeof local;
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len);
        tcp->listener = fd;
        tcp->addr = format_addr(local);
        tcp->accept_thread = std::thread([raw = tcp.get()] { raw->accept_loop(); });
        return tcp;
    }

    void accept_loop() {
        for (;;) {
            const int fd = ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0) {
                {
                    std::lock_guard lock(m);
                    if (closing) return;
                }
                if (errno == EINTR || errno == ECONNABORTED || errno == EMFILE || errno == ENFILE) continue;
                return;
            }
            std::thread([self = shared_from_this(), fd] {
                auto done = handshake(self->server.get(), fd, std::nullopt, {}, false);
                if (done && done->alpn.empty()) done = fail(Errc::protocol, "no shared ALPN");
                if (!done) return loa::runtime::log::debug("p2p", "TCP peer handshake ended: " + done.error().to_string());
                auto session = Mux::start(done->socket, false);
                Connection conn = std::make_shared<TcpConnection>(session, done->peer, std::move(done->alpn));
                self->accept(conn);
                conn->closed();
            }).detach();
        }
    }

    void shutdown() {
        {
            std::lock_guard lock(m);
            if (closing) return;
            closing = true;
            ::shutdown(listener, SHUT_RDWR);
        }
        if (accept_thread.joinable()) accept_thread.join();
        ::close(listener);
    }

    Result<Connection> connect(std::optional<NodeId> expected, const SocketAddr& to, std::string_view alpn) {
        const auto failed = [&](std::string reason) { return fail(Errc::io, std::format("connecting to {}: {}", to, reason)); };
        auto target = parse_addr(to);
        if (!target) return std::unexpected(target.error());
        const int fd = ::socket(target->family(), SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return failed(errno_text());
        if (::connect(fd, target->get(), target->len) != 0) {
            auto reason = errno_text();
            ::close(fd);
            return failed(std::move(reason));
        }
        auto done = handshake(client.get(), fd, expected, alpn, true);
        if (!done) return failed(done.error().msg);
        if (expected && *expected != done->peer)
            return fail(Errc::auth, std::format("expected node {}, the peer proved {}", expected->to_string(), done->peer.to_string()));
        if (auto ok = check_alpn(done->peer, alpn, done->alpn); !ok) return std::unexpected(ok.error());
        auto session = Mux::start(done->socket, true);
        return Connection(std::make_shared<TcpConnection>(session, done->peer, std::move(done->alpn)));
    }
};

Result<std::unique_ptr<Net>> Net::start(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                        const RelayConfig& relay, std::vector<std::string> alpns, Accept accept) {
    auto tcp = Tcp::bind(seed, bind, alpns, accept);
    if (!tcp) return std::unexpected(tcp.error());
    auto quic = Quic::bind(seed, bind, relay, std::move(alpns), std::move(accept));
    if (!quic) return std::unexpected(quic.error());
    return std::unique_ptr<Net>(new Net(std::move(*quic), std::move(*tcp)));
}

Net::~Net() { close(); }

Result<Connection> Net::dial(const NodeId& peer, std::span<const SocketAddr> hints, std::string_view alpn) const {
    // QUIC on its own thread for `QUIC_TIMEOUT`; a late QUIC connection is closed by whoever holds it last.
    auto done = std::make_shared<std::promise<Result<Connection>>>();
    auto quick = done->get_future();
    std::thread([quic = quic_, peer, owned = std::vector<SocketAddr>(hints.begin(), hints.end()), a = std::string(alpn),
                 done] { done->set_value(quic->dial(peer, owned, a)); }).detach();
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

std::vector<SocketAddr> Net::udp_addrs() const { return quic_->local_addrs(); }

SocketAddr Net::tcp_addr() const { return tcp_->addr; }

void Net::close() {
    quic_->close();
    tcp_->shutdown();
}

} // namespace loa::p2p
