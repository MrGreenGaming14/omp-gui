#include <fcntl.h>
#include <gnutls/crypto.h>
#include <gnutls/gnutls.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <blake3.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <format>
#include <optional>
#include "loa/core/base64.hpp"
#include "loa/runtime/log.hpp"

#include "quic.hpp"

namespace loa::p2p::quic {
namespace {

// Relay frame types (iroh-relay `protos::{common,relay,handshake}`).
namespace relay_frame {
constexpr std::uint8_t SERVER_CHALLENGE = 0, CLIENT_AUTH = 1, SERVER_CONFIRMS_AUTH = 2, SERVER_DENIES_AUTH = 3,
                              CLIENT_TO_RELAY_DATAGRAM = 4, RELAY_TO_CLIENT_DATAGRAM = 6,
                              RELAY_TO_CLIENT_DATAGRAM_BATCH = 7, PING = 9, PONG = 10;
} // namespace relay_frame

using namespace std::chrono_literals;

constexpr char DOMAIN_SEP_CHALLENGE[] = "iroh-relay handshake v1 challenge signature";
constexpr char WS_GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr std::size_t MAX_QUEUE = 1024;
constexpr std::size_t MAX_MESSAGE = 1024 * 1024;
constexpr int IO_TIMEOUT_MS = 10'000;
constexpr std::uint8_t WS_BINARY = 0x2, WS_CLOSE = 0x8, WS_PING = 0x9, WS_PONG = 0xA;

std::unexpected<Error> relay_error(std::string message) { return fail(Errc::io, "relay: " + std::move(message)); }

std::span<const std::uint8_t> bytes(std::string_view s) { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }

std::string ws_accept(const std::string& key) {
    const std::string joined = key + WS_GUID;
    std::array<std::uint8_t, 20> digest{};
    gnutls_hash_fast(GNUTLS_DIG_SHA1, joined.data(), joined.size(), digest.data());
    return core::base64::encode(digest);
}

std::optional<std::uint64_t> read_varint(std::span<const std::uint8_t>& in) {
    if (in.empty()) return std::nullopt;
    const std::size_t len = std::size_t{1} << (in[0] >> 6);
    if (in.size() < len) return std::nullopt;
    std::uint64_t v = in[0] & 0x3f;
    for (std::size_t i = 1; i < len; ++i) v = v << 8 | in[i];
    in = in.subspan(len);
    return v;
}

// The value of HTTP header `name` (lower case) in `head`.
std::optional<std::string> header(std::string_view head, std::string_view name) {
    for (std::size_t pos = head.find("\r\n"); pos != std::string_view::npos && pos + 2 < head.size();) {
        const std::size_t start = pos + 2;
        pos = std::min(head.find("\r\n", start), head.size());
        const auto line = head.substr(start, pos - start);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon != name.size() ||
            !std::ranges::equal(line.substr(0, colon), name, [](char a, char b) { return std::tolower(a) == b; }))
            continue;
        auto value = line.substr(colon + 1);
        value.remove_prefix(std::min(value.find_first_not_of(' '), value.size()));
        value.remove_suffix(value.size() - std::min(value.find_last_not_of(' ') + 1, value.size()));
        return std::string(value);
    }
    return std::nullopt;
}

struct WsMessage {
    std::uint8_t opcode = 0;
    std::string payload;
};

} // namespace

static Key blake3_hash(std::span<const std::uint8_t> input) {
    blake3_hasher h;
    blake3_hasher_init(&h);
    blake3_hasher_update(&h, input.data(), input.size());
    Key out;
    blake3_hasher_finalize(&h, out.data(), out.size());
    return out;
}

static Key blake3_derive_key(std::string_view context, std::span<const std::uint8_t> material) {
    blake3_hasher h;
    blake3_hasher_init_derive_key_raw(&h, context.data(), context.size());
    blake3_hasher_update(&h, material.data(), material.size());
    Key out;
    blake3_hasher_finalize(&h, out.data(), out.size());
    return out;
}

Result<RelayUrl> RelayUrl::parse(std::string_view url) {
    const auto invalid = [&] { return fail(Errc::invalid_argument, std::format("invalid address \"{}\": not a relay URL", url)); };
    RelayUrl out;
    out.tls = url.starts_with("https://");
    if (!out.tls && !url.starts_with("http://")) return invalid();
    const auto rest = url.substr(out.tls ? 8 : 7);
    const auto slash = rest.find('/');
    const auto authority = rest.substr(0, slash);
    std::string path(slash == std::string_view::npos ? "/" : rest.substr(slash));
    path = path.substr(0, path.find_first_of("?#"));
    if (authority.empty()) return invalid();
    std::string_view port;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) return invalid();
        out.host = authority.substr(1, close - 1);
        if (authority.size() > close + 1) {
            if (authority[close + 1] != ':') return invalid();
            port = authority.substr(close + 2);
        }
    } else {
        const auto colon = authority.rfind(':');
        out.host = authority.substr(0, colon);
        if (colon != std::string_view::npos) port = authority.substr(colon + 1);
    }
    if (out.host.empty() || !std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; })) return invalid();
    out.port = port.empty() ? (out.tls ? "443" : "80") : std::string(port);
    out.path = path.substr(0, path.rfind('/') + 1) + "relay";
    return out;
}

namespace {
namespace relay_frame {
std::vector<std::uint8_t> client_auth(const trust::NodeIdentity& identity, std::span<const std::uint8_t, 16> challenge) {
    const auto signature = identity.sign(blake3_derive_key(DOMAIN_SEP_CHALLENGE, challenge));
    const auto& key = identity.public_key().as_bytes();
    std::vector<std::uint8_t> out{CLIENT_AUTH};
    out.insert(out.end(), key.begin(), key.end());
    out.push_back(static_cast<std::uint8_t>(signature.size())); // postcard `serde_bytes` length
    out.insert(out.end(), signature.begin(), signature.end());
    return out;
}

std::vector<std::uint8_t> datagram(const Key& to, std::span<const std::uint8_t> packet) {
    std::vector<std::uint8_t> out{CLIENT_TO_RELAY_DATAGRAM};
    out.insert(out.end(), to.begin(), to.end());
    out.push_back(0); // ECN: not ECT
    out.insert(out.end(), packet.begin(), packet.end());
    return out;
}

} // namespace relay_frame
} // namespace

namespace {

class RelayClient final : public Relay {
  public:
    RelayClient(RelayUrl url, trust::NodeIdentity identity, OnDatagram on_datagram)
        : url_(std::move(url)), identity_(std::move(identity)), on_datagram_(std::move(on_datagram)),
          wake_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
        thread_ = std::thread([this] { run(); });
    }
    ~RelayClient() override {
        stop();
        if (wake_ >= 0) ::close(wake_);
    }
    void send(const Key& to, std::span<const std::uint8_t> packet) override {
        {
            std::scoped_lock lock(mutex_);
            if (queue_.size() >= MAX_QUEUE) return;
            queue_.push_back(relay_frame::datagram(to, packet));
        }
        wake();
    }
    void stop() override {
        if (stopping_.exchange(true)) return;
        wake();
        if (thread_.joinable()) thread_.join();
    }
    void wake() const {
        const std::uint64_t one = 1;
        (void)::write(wake_, &one, sizeof one);
    }
    void drain() const {
        std::uint64_t count = 0;
        (void)::read(wake_, &count, sizeof count);
    }
    void run();

    RelayUrl url_;
    trust::NodeIdentity identity_;
    OnDatagram on_datagram_;
    int wake_ = -1; // eventfd: queued frames or stop
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    std::deque<std::vector<std::uint8_t>> queue_;
    std::thread thread_;
};

struct Session {
    RelayClient& client;
    int fd = -1;
    gnutls_certificate_credentials_t creds = nullptr;
    gnutls_session_t tls = nullptr;
    std::string rx;
    std::string fragments;
    std::uint8_t fragment_op = 0;

    explicit Session(RelayClient& c) : client(c) {}
    Session(const Session&) = delete;
    ~Session() {
        if (tls) gnutls_deinit(tls);
        if (creds) gnutls_certificate_free_credentials(creds);
        if (fd >= 0) ::close(fd);
    }

    // 1: socket readable, 2: woken, 0: timed out, -1: stopping.
    int wait_readable(int timeout_ms) {
        if (tls && gnutls_record_check_pending(tls) > 0) return 1;
        pollfd fds[2] = {{fd, POLLIN, 0}, {client.wake_, POLLIN, 0}};
        const int n = ::poll(fds, 2, timeout_ms);
        if (client.stopping_.load()) return -1;
        if (n <= 0) return 0;
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) return 1;
        client.drain();
        return 2;
    }

    // The connect error of non-blocking socket `s` (0 once connected).
    int await_connected(int s) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(IO_TIMEOUT_MS);
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            if (client.stopping_.load()) return ECANCELED;
            if (left.count() <= 0) return ETIMEDOUT;
            pollfd fds[2] = {{s, POLLOUT, 0}, {client.wake_, POLLIN, 0}};
            if (::poll(fds, 2, static_cast<int>(left.count())) <= 0) continue;
            if (fds[1].revents & POLLIN) client.drain();
            if (fds[0].revents & (POLLOUT | POLLERR | POLLHUP)) {
                int err = 0;
                socklen_t len = sizeof err;
                ::getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
                return err;
            }
        }
    }

    Result<> connect_tcp() {
        const auto& url = client.url_;
        addrinfo hints{};
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* found = nullptr;
        if (int rv = ::getaddrinfo(url.host.c_str(), url.port.c_str(), &hints, &found); rv != 0)
            return relay_error(std::format("resolving {}: {}", url.host, gai_strerror(rv)));
        std::string last = "no address";
        for (auto* ai = found; ai && fd < 0; ai = ai->ai_next) {
            const int s = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, ai->ai_protocol);
            if (s < 0) continue;
            const int err = ::connect(s, ai->ai_addr, ai->ai_addrlen) != 0 && errno != EINPROGRESS ? errno : await_connected(s);
            if (err == 0) {
                fd = s;
                break;
            }
            last = std::strerror(err);
            ::close(s);
        }
        ::freeaddrinfo(found);
        if (fd < 0) return relay_error(std::format("connecting to {}:{}: {}", url.host, url.port, last));
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        const int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        return {};
    }

    Result<> start_tls() {
        const auto failed = [](std::string_view what, int rv) { return relay_error(std::format("TLS {}: {}", what, gnutls_strerror(rv))); };
        if (int rv = gnutls_certificate_allocate_credentials(&creds); rv < 0) return failed("credentials", rv);
        if (int rv = gnutls_certificate_set_x509_system_trust(creds); rv < 0) return failed("system trust", rv);
        if (int rv = gnutls_init(&tls, GNUTLS_CLIENT); rv < 0) return failed("init", rv);
        if (int rv = gnutls_set_default_priority(tls); rv < 0) return failed("priority", rv);
        if (int rv = gnutls_credentials_set(tls, GNUTLS_CRD_CERTIFICATE, creds); rv < 0) return failed("credentials", rv);
        const auto& host = client.url_.host;
        gnutls_server_name_set(tls, GNUTLS_NAME_DNS, host.data(), host.size());
        gnutls_session_set_verify_cert(tls, host.c_str(), 0);
        gnutls_transport_set_int(tls, fd);
        gnutls_handshake_set_timeout(tls, IO_TIMEOUT_MS);
        int rv = 0;
        do {
            rv = gnutls_handshake(tls);
        } while (rv < 0 && gnutls_error_is_fatal(rv) == 0);
        if (rv < 0) return failed("handshake", rv);
        return {};
    }

    Result<> write_all(std::span<const std::uint8_t> data) {
        while (!data.empty()) {
            const ssize_t n = tls ? gnutls_record_send(tls, data.data(), data.size()) : ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
            if (n < 0 && (n == GNUTLS_E_AGAIN || n == GNUTLS_E_INTERRUPTED || (!tls && errno == EINTR))) continue;
            if (n <= 0) return relay_error("write failed");
            data = data.subspan(static_cast<std::size_t>(n));
        }
        return {};
    }

    bool read_some() {
        char buf[16384];
        for (;;) {
            const ssize_t n = tls ? gnutls_record_recv(tls, buf, sizeof buf) : ::recv(fd, buf, sizeof buf, 0);
            if (n < 0 && (n == GNUTLS_E_AGAIN || n == GNUTLS_E_INTERRUPTED || (!tls && errno == EINTR))) continue;
            if (n <= 0) return false;
            rx.append(buf, static_cast<std::size_t>(n));
            return true;
        }
    }

    template <class Want>
    Result<> fill_until(Want want) {
        while (!want()) {
            const int r = wait_readable(IO_TIMEOUT_MS);
            if (r < 0) return relay_error("stopped");
            if (r == 0) return relay_error("timed out");
            if (r == 1 && !read_some()) return relay_error("connection closed");
        }
        return {};
    }

    Result<> upgrade() {
        std::array<std::uint8_t, 16> nonce;
        gnutls_rnd(GNUTLS_RND_NONCE, nonce.data(), nonce.size());
        const auto key = core::base64::encode(nonce);
        const auto& url = client.url_;
        const bool v6 = url.host.find(':') != std::string::npos;
        const auto request = std::format("GET {} HTTP/1.1\r\nHost: {}:{}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                         "Sec-WebSocket-Key: {}\r\nSec-WebSocket-Version: 13\r\n"
                                         "Sec-WebSocket-Protocol: iroh-relay-v2, iroh-relay-v1\r\n\r\n",
                                         url.path, v6 ? "[" + url.host + "]" : url.host, url.port, key);
        if (auto w = write_all(bytes(request)); !w) return w;
        if (auto r = fill_until([&] { return rx.find("\r\n\r\n") != std::string::npos || rx.size() > 16384; }); !r) return r;
        const auto end = rx.find("\r\n\r\n");
        if (end == std::string::npos) return relay_error("oversized upgrade response");
        const std::string head = rx.substr(0, end + 2);
        rx.erase(0, end + 4);
        const auto status = head.substr(0, head.find("\r\n"));
        if (status.find(" 101") == std::string::npos) return relay_error("unexpected upgrade status: " + status);
        if (header(head, "sec-websocket-accept") != ws_accept(key)) return relay_error("bad Sec-WebSocket-Accept");
        const auto version = header(head, "sec-websocket-protocol");
        if (version != "iroh-relay-v2" && version != "iroh-relay-v1")
            return relay_error("unsupported relay protocol version " + version.value_or("(none)"));
        return {};
    }

    Result<> send_ws(std::uint8_t opcode, std::span<const std::uint8_t> payload) {
        std::vector<std::uint8_t> frame{static_cast<std::uint8_t>(0x80 | opcode)};
        const std::uint64_t n = payload.size();
        const int extra = n < 126 ? 0 : n < 65536 ? 2 : 8;
        frame.push_back(static_cast<std::uint8_t>(0x80 | (extra == 0 ? n : extra == 2 ? 126 : 127)));
        for (int i = extra - 1; i >= 0; --i) frame.push_back(static_cast<std::uint8_t>(n >> (8 * i)));
        std::array<std::uint8_t, 4> mask;
        gnutls_rnd(GNUTLS_RND_NONCE, mask.data(), mask.size());
        frame.insert(frame.end(), mask.begin(), mask.end());
        for (std::size_t i = 0; i < n; ++i) frame.push_back(payload[i] ^ mask[i % 4]);
        return write_all(frame);
    }

    // The next complete message in `rx`, if any.
    Result<std::optional<WsMessage>> next_message() {
        for (;;) {
            if (rx.size() < 2) return std::nullopt;
            const auto* b = reinterpret_cast<const std::uint8_t*>(rx.data());
            const bool fin = b[0] & 0x80, masked = b[1] & 0x80;
            const std::uint8_t opcode = b[0] & 0x0f;
            std::uint64_t len = b[1] & 0x7f;
            std::size_t head = 2;
            if (len >= 126) {
                const std::size_t extra = len == 126 ? 2 : 8;
                if (rx.size() < head + extra) return std::nullopt;
                len = 0;
                for (std::size_t i = 0; i < extra; ++i) len = len << 8 | b[head + i];
                head += extra;
            }
            if (len > MAX_MESSAGE) return relay_error("oversized WebSocket frame");
            const std::size_t mask_at = head;
            if (masked) head += 4;
            if (rx.size() < head + len) return std::nullopt;
            std::string payload = rx.substr(head, len);
            if (masked)
                for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ b[mask_at + i % 4]);
            rx.erase(0, head + len);
            if (opcode >= 8) return WsMessage{opcode, std::move(payload)};
            if (opcode != 0) fragment_op = opcode;
            fragments += payload;
            if (fragments.size() > MAX_MESSAGE) return relay_error("oversized WebSocket message");
            if (fin) return WsMessage{fragment_op, std::exchange(fragments, {})};
        }
    }

    // The next binary message (answering WebSocket pings), as its relay frame type and body.
    Result<std::pair<std::optional<std::uint64_t>, std::string>> read_frame() {
        for (;;) {
            std::optional<WsMessage> message;
            auto ready = fill_until([&] {
                auto next = next_message();
                if (!next) return true;
                message = std::move(*next);
                return message.has_value();
            });
            if (!ready) return std::unexpected(ready.error());
            if (!message) return relay_error("bad WebSocket frame");
            if (message->opcode == WS_CLOSE) return relay_error("closed by the relay");
            if (message->opcode == WS_PING) {
                if (auto w = send_ws(WS_PONG, bytes(message->payload)); !w) return std::unexpected(w.error());
            } else if (message->opcode == WS_BINARY) {
                auto body = bytes(message->payload);
                const auto type = read_varint(body);
                return std::pair{type, std::string(reinterpret_cast<const char*>(body.data()), body.size())};
            }
        }
    }

    Result<> handshake() {
        auto frame = read_frame();
        if (!frame) return std::unexpected(frame.error());
        if (frame->first == relay_frame::SERVER_CHALLENGE) {
            if (frame->second.size() != 16) return relay_error("bad server challenge");
            const auto auth = relay_frame::client_auth(client.identity_, bytes(frame->second).first<16>());
            if (auto w = send_ws(WS_BINARY, auth); !w) return w;
            frame = read_frame();
            if (!frame) return std::unexpected(frame.error());
        }
        if (frame->first == relay_frame::SERVER_CONFIRMS_AUTH) return {};
        if (frame->first != relay_frame::SERVER_DENIES_AUTH) return relay_error("unexpected handshake frame");
        auto body = bytes(frame->second);
        const auto len = read_varint(body);
        const auto reason = len && *len <= body.size() ? std::string(reinterpret_cast<const char*>(body.data()), *len) : "";
        return relay_error(std::format("the relay denied our authentication ({})", reason));
    }

    Result<> handle(const WsMessage& message) {
        if (message.opcode == WS_CLOSE) return relay_error("closed by the relay");
        auto body = bytes(message.payload);
        if (message.opcode == WS_PING) return send_ws(WS_PONG, body);
        if (message.opcode != WS_BINARY) return {};
        const auto type = read_varint(body);
        if (type == relay_frame::PING) {
            if (body.size() != 8) return relay_error("bad ping");
            std::vector<std::uint8_t> pong{relay_frame::PONG};
            pong.insert(pong.end(), body.begin(), body.end());
            return send_ws(WS_BINARY, pong);
        }
        const bool batch = type == relay_frame::RELAY_TO_CLIENT_DATAGRAM_BATCH;
        if (type != relay_frame::RELAY_TO_CLIENT_DATAGRAM && !batch) return {}; // gone, health, status, restarting
        if (body.size() < 32 + (batch ? 3u : 1u)) return relay_error("bad datagram frame");
        Key from;
        std::copy_n(body.begin(), 32, from.begin());
        body = body.subspan(33); // source key, ECN
        std::size_t segment = body.size();
        if (batch) {
            segment = std::size_t{body[0]} << 8 | body[1];
            body = body.subspan(2);
            if (segment == 0) segment = body.size();
        }
        for (std::size_t n = 0; !body.empty(); body = body.subspan(n)) {
            n = std::min(segment, body.size());
            client.on_datagram_(from, std::vector<std::uint8_t>(body.begin(), body.begin() + n));
        }
        return {};
    }

    Result<> serve() {
        for (;;) {
            std::deque<std::vector<std::uint8_t>> out;
            {
                std::scoped_lock lock(client.mutex_);
                out.swap(client.queue_);
            }
            for (const auto& frame : out)
                if (auto w = send_ws(WS_BINARY, frame); !w) return w;
            for (;;) {
                auto message = next_message();
                if (!message) return std::unexpected(message.error());
                if (!*message) break;
                if (auto h = handle(**message); !h) return h;
            }
            const int r = wait_readable(-1);
            if (r < 0) return {};
            if (r == 1 && !read_some()) return relay_error("connection closed");
        }
    }
};

void RelayClient::run() {
    auto delay = 500ms;
    while (!stopping_.load()) {
        Session session{*this};
        auto result = session.connect_tcp();
        if (result && url_.tls) result = session.start_tls();
        if (result) result = session.upgrade();
        if (result) result = session.handshake();
        if (result) {
            runtime::log::debug("p2p", std::format("relay {}:{} connected", url_.host, url_.port));
            delay = 500ms;
            result = session.serve();
        }
        if (stopping_.load()) return;
        if (!result) runtime::log::debug("p2p", result.error().msg);
        const auto until = std::chrono::steady_clock::now() + delay;
        while (!stopping_.load()) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            if (left.count() <= 0) break;
            pollfd wake{wake_, POLLIN, 0};
            if (::poll(&wake, 1, static_cast<int>(left.count())) > 0) drain();
        }
        delay = std::min(delay * 2, std::chrono::milliseconds(10s));
    }
}

} // namespace

std::unique_ptr<Relay> Relay::start(RelayUrl url, trust::NodeIdentity identity, OnDatagram on_datagram) {
    return std::make_unique<RelayClient>(std::move(url), std::move(identity), std::move(on_datagram));
}

} // namespace loa::p2p::quic
