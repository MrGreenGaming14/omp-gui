#include "quic/relay.hpp"

#include <fcntl.h>
#include <gnutls/crypto.h>
#include <gnutls/gnutls.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <format>
#include <optional>

#include "loa/runtime/log.hpp"
#include "quic/blake3.hpp"

namespace loa::p2p::quic {
namespace {

using namespace std::chrono_literals;

// iroh-relay `protos/handshake.rs` DOMAIN_SEP_CHALLENGE.
constexpr char DOMAIN_SEP_CHALLENGE[] = "iroh-relay handshake v1 challenge signature";
constexpr char WS_GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr std::size_t MAX_QUEUE = 1024;
// iroh-relay `MAX_FRAME_SIZE`.
constexpr std::size_t MAX_MESSAGE = 1024 * 1024;
constexpr int IO_TIMEOUT_MS = 10'000;

std::unexpected<NodeError> relay_error(std::string message) {
    return fail(NodeError::Kind::net, "relay: " + std::move(message));
}

std::string base64(std::span<const std::uint8_t> data) {
    std::string out(4 * ((data.size() + 2) / 3) + 1, '\0');
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data.data(), static_cast<int>(data.size()));
    out.resize(static_cast<std::size_t>(n));
    return out;
}

// Sec-WebSocket-Accept for `key` (RFC 6455 4.2.2).
std::string ws_accept(const std::string& key) {
    const std::string joined = key + WS_GUID;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned len = 0;
    EVP_Digest(joined.data(), joined.size(), digest, &len, EVP_sha1(), nullptr);
    return base64({digest, len});
}

// QUIC varint (relay frame types).
std::optional<std::uint64_t> read_varint(std::span<const std::uint8_t>& in) {
    if (in.empty()) return std::nullopt;
    const std::size_t len = std::size_t{1} << (in[0] >> 6);
    if (in.size() < len) return std::nullopt;
    std::uint64_t v = in[0] & 0x3f;
    for (std::size_t i = 1; i < len; ++i) v = v << 8 | in[i];
    in = in.subspan(len);
    return v;
}

std::string lower(std::string_view s) {
    std::string out(s);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// The value of header `name` (lowercase) in an HTTP head, trimmed.
std::optional<std::string> header(std::string_view head, std::string_view name) {
    std::size_t pos = head.find("\r\n");
    while (pos != std::string_view::npos && pos + 2 < head.size()) {
        const std::size_t start = pos + 2;
        const std::size_t end = std::min(head.find("\r\n", start), head.size());
        const auto line = head.substr(start, end - start);
        if (const auto colon = line.find(':'); colon != std::string_view::npos && lower(line.substr(0, colon)) == name) {
            auto value = line.substr(colon + 1);
            while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
            while (!value.empty() && value.back() == ' ') value.remove_suffix(1);
            return std::string(value);
        }
        pos = end;
    }
    return std::nullopt;
}

struct WsMessage {
    std::uint8_t opcode = 0;
    std::string payload;
};

} // namespace

Result<RelayUrl> RelayUrl::parse(std::string_view url) {
    auto invalid = [&](std::string_view why) {
        return fail(NodeError::Kind::invalid_address, std::format("invalid address \"{}\": {}", url, why));
    };
    RelayUrl out;
    std::string_view rest;
    if (url.starts_with("http://")) {
        rest = url.substr(7);
    } else if (url.starts_with("https://")) {
        out.tls = true;
        rest = url.substr(8);
    } else {
        return invalid("not a relay URL");
    }
    const auto slash = rest.find('/');
    const auto authority = rest.substr(0, slash);
    std::string path(slash == std::string_view::npos ? "/" : rest.substr(slash));
    path = path.substr(0, path.find_first_of("?#"));
    if (authority.empty()) return invalid("not a relay URL");
    std::string_view port;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) return invalid("not a relay URL");
        out.host = authority.substr(1, close - 1);
        if (authority.size() > close + 1) {
            if (authority[close + 1] != ':') return invalid("not a relay URL");
            port = authority.substr(close + 2);
        }
    } else {
        const auto colon = authority.rfind(':');
        out.host = authority.substr(0, colon);
        if (colon != std::string_view::npos) port = authority.substr(colon + 1);
    }
    if (out.host.empty() || (!port.empty() && !std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; })))
        return invalid("not a relay URL");
    out.port = port.empty() ? (out.tls ? "443" : "80") : std::string(port);
    out.path = path.substr(0, path.rfind('/') + 1) + "relay";
    return out;
}

namespace relay_frame {

std::vector<std::uint8_t> client_auth(const trust::NodeIdentity& identity, std::span<const std::uint8_t, 16> challenge) {
    const auto message = blake3_derive_key(DOMAIN_SEP_CHALLENGE, challenge);
    const auto signature = identity.sign(message);
    const auto& key = identity.public_key().as_bytes();
    std::vector<std::uint8_t> out{CLIENT_AUTH};
    out.insert(out.end(), key.begin(), key.end());
    out.push_back(static_cast<std::uint8_t>(signature.size())); // postcard `serde_bytes` length
    out.insert(out.end(), signature.begin(), signature.end());
    return out;
}

std::vector<std::uint8_t> datagram(const RelayClient::NodeKey& to, std::span<const std::uint8_t> packet) {
    std::vector<std::uint8_t> out;
    out.reserve(1 + to.size() + 1 + packet.size());
    out.push_back(CLIENT_TO_RELAY_DATAGRAM);
    out.insert(out.end(), to.begin(), to.end());
    out.push_back(0); // ECN: not ECT
    out.insert(out.end(), packet.begin(), packet.end());
    return out;
}

} // namespace relay_frame

// One relay connection: TCP (plus TLS for https), WebSocket framing, the relay handshake.
struct RelayClient::Session {
    RelayClient& client;
    int fd = -1;
    gnutls_certificate_credentials_t creds = nullptr;
    gnutls_session_t tls = nullptr;
    std::string rx;
    std::string fragments;
    std::uint8_t fragment_op = 0;

    explicit Session(RelayClient& c) : client(c) {}
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() {
        if (tls) gnutls_deinit(tls);
        if (creds) gnutls_certificate_free_credentials(creds);
        if (fd >= 0) ::close(fd);
    }

    // 1 readable, 2 woken (queued sends), 0 timed out, -1 stopping.
    int wait_readable(int timeout_ms) {
        if (tls && gnutls_record_check_pending(tls) > 0) return 1;
        pollfd fds[2] = {{fd, POLLIN, 0}, {client.wake_, POLLIN, 0}};
        const int n = ::poll(fds, 2, timeout_ms);
        if (client.stopping_.load()) return -1;
        if (n <= 0) return 0;
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) return 1;
        std::uint64_t count = 0;
        (void)::read(client.wake_, &count, sizeof count);
        return 2;
    }

    // Waits for a non-blocking connect on `s`: 0 or the errno; queued-send wakeups are drained.
    int await_connected(int s) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(IO_TIMEOUT_MS);
        for (;;) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            if (client.stopping_.load()) return ECANCELED;
            if (left.count() <= 0) return ETIMEDOUT;
            pollfd fds[2] = {{s, POLLOUT, 0}, {client.wake_, POLLIN, 0}};
            if (::poll(fds, 2, static_cast<int>(left.count())) <= 0) continue;
            if (fds[1].revents & POLLIN) {
                std::uint64_t count = 0;
                (void)::read(client.wake_, &count, sizeof count);
            }
            if (fds[0].revents & (POLLOUT | POLLERR | POLLHUP)) {
                int err = 0;
                socklen_t len = sizeof err;
                ::getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
                return err;
            }
        }
    }
    Result<> connect_tcp();
    Result<> start_tls();
    Result<> upgrade();
    Result<> handshake();
    Result<> serve();
    Result<> handle(const WsMessage& message);

    Result<> write_all(std::span<const std::uint8_t> data) {
        while (!data.empty()) {
            const ssize_t n = tls ? gnutls_record_send(tls, data.data(), data.size())
                                  : ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
            if (n < 0 && (n == GNUTLS_E_AGAIN || n == GNUTLS_E_INTERRUPTED || (!tls && errno == EINTR))) continue;
            if (n <= 0) return relay_error("write failed");
            data = data.subspan(static_cast<std::size_t>(n));
        }
        return {};
    }

    // Appends what the socket has; false at the end of the stream or on an error.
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

    // Blocks until `rx` holds `want` (a predicate over `rx`), the timeout or stop.
    template <class Want>
    Result<> fill_until(Want want) {
        while (!want()) {
            const int r = wait_readable(IO_TIMEOUT_MS);
            if (r < 0) return relay_error("stopped");
            if (r == 0) return relay_error("timed out");
            if (r == 2) continue;
            if (!read_some()) return relay_error("connection closed");
        }
        return {};
    }

    Result<> send_ws(std::uint8_t opcode, std::span<const std::uint8_t> payload);
    Result<std::optional<WsMessage>> next_message();
    Result<WsMessage> read_binary();
};

Result<> RelayClient::Session::connect_tcp() {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (int rv = ::getaddrinfo(client.url_.host.c_str(), client.url_.port.c_str(), &hints, &found); rv != 0)
        return relay_error(std::format("resolving {}: {}", client.url_.host, gai_strerror(rv)));
    std::string last = "no address";
    for (auto* ai = found; ai && fd < 0; ai = ai->ai_next) {
        const int s = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, ai->ai_protocol);
        if (s < 0) continue;
        fd = s;
        if (::connect(s, ai->ai_addr, ai->ai_addrlen) != 0 && errno != EINPROGRESS) {
            last = std::strerror(errno);
        } else {
            const int err = await_connected(s);
            if (err == 0) break;
            last = std::strerror(err);
        }
        ::close(s);
        fd = -1;
    }
    ::freeaddrinfo(found);
    if (fd < 0) return relay_error(std::format("connecting to {}:{}: {}", client.url_.host, client.url_.port, last));
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    const int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return {};
}

Result<> RelayClient::Session::start_tls() {
    auto failed = [](std::string_view what, int rv) { return relay_error(std::format("TLS {}: {}", what, gnutls_strerror(rv))); };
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

Result<> RelayClient::Session::upgrade() {
    std::array<std::uint8_t, 16> nonce;
    gnutls_rnd(GNUTLS_RND_NONCE, nonce.data(), nonce.size());
    const auto key = base64(nonce);
    const auto& url = client.url_;
    const bool v6 = url.host.find(':') != std::string::npos;
    const std::string host = (v6 ? "[" + url.host + "]" : url.host) + ":" + url.port;
    const auto request = std::format("GET {} HTTP/1.1\r\nHost: {}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                     "Sec-WebSocket-Key: {}\r\nSec-WebSocket-Version: 13\r\n"
                                     "Sec-WebSocket-Protocol: iroh-relay-v2, iroh-relay-v1\r\n\r\n",
                                     url.path, host, key);
    if (auto w = write_all({reinterpret_cast<const std::uint8_t*>(request.data()), request.size()}); !w) return w;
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

Result<> RelayClient::Session::send_ws(std::uint8_t opcode, std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> frame{static_cast<std::uint8_t>(0x80 | opcode)};
    const auto n = payload.size();
    if (n < 126) {
        frame.push_back(static_cast<std::uint8_t>(0x80 | n));
    } else if (n < 65536) {
        frame.insert(frame.end(), {0x80 | 126, static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n)});
    } else {
        frame.push_back(0x80 | 127);
        for (int shift = 56; shift >= 0; shift -= 8) frame.push_back(static_cast<std::uint8_t>(std::uint64_t(n) >> shift));
    }
    std::array<std::uint8_t, 4> mask;
    gnutls_rnd(GNUTLS_RND_NONCE, mask.data(), mask.size());
    frame.insert(frame.end(), mask.begin(), mask.end());
    const auto start = frame.size();
    frame.insert(frame.end(), payload.begin(), payload.end());
    for (std::size_t i = 0; i < n; ++i) frame[start + i] ^= mask[i % 4];
    return write_all(frame);
}

// The next complete message already in `rx` (control frames included), if any.
Result<std::optional<WsMessage>> RelayClient::Session::next_message() {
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

// The next binary message, answering WebSocket pings on the way (handshake only).
Result<WsMessage> RelayClient::Session::read_binary() {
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
        if (message->opcode == 0x8) return relay_error("closed by the relay");
        if (message->opcode == 0x9) {
            if (auto w = send_ws(0xA, {reinterpret_cast<const std::uint8_t*>(message->payload.data()), message->payload.size()}); !w)
                return std::unexpected(w.error());
            continue;
        }
        if (message->opcode == 0x2) return std::move(*message);
    }
}

Result<> RelayClient::Session::handshake() {
    auto message = read_binary();
    if (!message) return std::unexpected(message.error());
    std::span<const std::uint8_t> body(reinterpret_cast<const std::uint8_t*>(message->payload.data()), message->payload.size());
    auto type = read_varint(body);
    if (type == relay_frame::SERVER_CHALLENGE) {
        if (body.size() != 16) return relay_error("bad server challenge");
        const auto auth = relay_frame::client_auth(client.identity_, body.first<16>());
        if (auto w = send_ws(0x2, auth); !w) return w;
        message = read_binary();
        if (!message) return std::unexpected(message.error());
        body = {reinterpret_cast<const std::uint8_t*>(message->payload.data()), message->payload.size()};
        type = read_varint(body);
    }
    if (type == relay_frame::SERVER_CONFIRMS_AUTH) return {};
    if (type == relay_frame::SERVER_DENIES_AUTH) {
        const auto len = read_varint(body);
        const auto reason = len && *len <= body.size() ? std::string(reinterpret_cast<const char*>(body.data()), *len) : "";
        return relay_error(std::format("the relay denied our authentication ({})", reason));
    }
    return relay_error("unexpected handshake frame");
}

Result<> RelayClient::Session::handle(const WsMessage& message) {
    if (message.opcode == 0x8) return relay_error("closed by the relay");
    std::span<const std::uint8_t> body(reinterpret_cast<const std::uint8_t*>(message.payload.data()), message.payload.size());
    if (message.opcode == 0x9) return send_ws(0xA, body);
    if (message.opcode != 0x2) return {};
    const auto type = read_varint(body);
    if (type == relay_frame::PING) {
        if (body.size() != 8) return relay_error("bad ping");
        std::vector<std::uint8_t> pong{relay_frame::PONG};
        pong.insert(pong.end(), body.begin(), body.end());
        return send_ws(0x2, pong);
    }
    const bool batch = type == relay_frame::RELAY_TO_CLIENT_DATAGRAM_BATCH;
    if (type != relay_frame::RELAY_TO_CLIENT_DATAGRAM && !batch) return {}; // gone, health, status, restarting
    if (body.size() < 32 + (batch ? 3u : 1u)) return relay_error("bad datagram frame");
    NodeKey from;
    std::copy_n(body.begin(), 32, from.begin());
    body = body.subspan(33); // source key, ECN
    std::size_t segment = body.size();
    if (batch) {
        segment = std::size_t{body[0]} << 8 | body[1];
        body = body.subspan(2);
        if (segment == 0) segment = body.size();
    }
    while (!body.empty()) {
        const auto n = std::min(segment, body.size());
        client.on_datagram_(from, std::vector<std::uint8_t>(body.begin(), body.begin() + n));
        body = body.subspan(n);
    }
    return {};
}

Result<> RelayClient::Session::serve() {
    for (;;) {
        std::deque<std::vector<std::uint8_t>> out;
        {
            std::scoped_lock lock(client.mutex_);
            out.swap(client.queue_);
        }
        for (const auto& frame : out)
            if (auto w = send_ws(0x2, frame); !w) return w;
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

RelayClient::RelayClient(RelayUrl url, trust::NodeIdentity identity, OnDatagram on_datagram)
    : url_(std::move(url)), identity_(std::move(identity)), on_datagram_(std::move(on_datagram)),
      wake_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    thread_ = std::thread([this] { run(); });
}

RelayClient::~RelayClient() {
    stop();
    if (wake_ >= 0) ::close(wake_);
}

void RelayClient::send(const NodeKey& to, std::span<const std::uint8_t> packet) {
    {
        std::scoped_lock lock(mutex_);
        if (queue_.size() >= MAX_QUEUE) return;
        queue_.push_back(relay_frame::datagram(to, packet));
    }
    const std::uint64_t one = 1;
    (void)::write(wake_, &one, sizeof one);
}

void RelayClient::stop() {
    if (stopping_.exchange(true)) return;
    const std::uint64_t one = 1;
    (void)::write(wake_, &one, sizeof one);
    if (thread_.joinable()) thread_.join();
}

void RelayClient::run() {
    auto delay = 500ms;
    while (!stopping_.load()) {
        Session session(*this);
        auto result = session.connect_tcp();
        if (result && url_.tls) result = session.start_tls();
        if (result) result = session.upgrade();
        if (result) result = session.handshake();
        if (result) {
            runtime::log::debug("p2p", std::format("relay {}:{} connected", url_.host, url_.port));
            connected_ = true;
            delay = 500ms;
            result = session.serve();
            connected_ = false;
        }
        if (stopping_.load()) return;
        if (!result) runtime::log::debug("p2p", result.error().message());
        // Back off; queued sends signal `wake_` too, so drain it and keep waiting.
        const auto until = std::chrono::steady_clock::now() + delay;
        while (!stopping_.load()) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now());
            if (left.count() <= 0) break;
            pollfd wake{wake_, POLLIN, 0};
            if (::poll(&wake, 1, static_cast<int>(left.count())) > 0) {
                std::uint64_t count = 0;
                (void)::read(wake_, &count, sizeof count);
            }
        }
        delay = std::min(delay * 2, std::chrono::milliseconds(10s));
    }
}

} // namespace loa::p2p::quic
