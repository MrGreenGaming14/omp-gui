#include "loa/p2p/quic.hpp"

#include <charconv>
#include <format>
#include <thread>

#include "quic/internal.hpp"

namespace loa::p2p {
namespace {

using quic::Conn;
using quic::StreamState;

class QuicSend final : public SendHalf {
  public:
    QuicSend(std::shared_ptr<Conn> c, std::shared_ptr<StreamState> s) : c_(std::move(c)), s_(std::move(s)) {}
    // Like a dropped noq `SendStream`: the stream finishes.
    ~QuicSend() override { (void)c_->finish(*s_); }
    Result<> write_all(std::span<const std::uint8_t> data) override { return c_->write(*s_, data); }
    Result<> shutdown() override { return c_->finish(*s_); }

  private:
    std::shared_ptr<Conn> c_;
    std::shared_ptr<StreamState> s_;
};

class QuicRecv final : public RecvHalf {
  public:
    QuicRecv(std::shared_ptr<Conn> c, std::shared_ptr<StreamState> s) : c_(std::move(c)), s_(std::move(s)) {}
    // Like a dropped noq `RecvStream`: STOP_SENDING unless the stream ended.
    ~QuicRecv() override { c_->drop_recv(*s_); }
    Result<std::size_t> read(std::span<std::uint8_t> buf) override { return c_->read(*s_, buf); }

  private:
    std::shared_ptr<Conn> c_;
    std::shared_ptr<StreamState> s_;
};

Stream split(const std::shared_ptr<Conn>& c, const std::shared_ptr<StreamState>& s) {
    return Stream{std::make_unique<QuicSend>(c, s), std::make_unique<QuicRecv>(c, s)};
}

class QuicConnection final : public PeerConnection {
  public:
    explicit QuicConnection(std::shared_ptr<Conn> c) : c_(std::move(c)), remote_(NodeId{c_->remote_key()}) {
        const auto alpn = c_->alpn();
        alpn_.assign(alpn.begin(), alpn.end());
    }

    NodeId remote() const override { return remote_; }
    Bytes alpn() const override { return alpn_; }
    TransportKind kind() const override { return c_->via_relay() ? TransportKind::relay : TransportKind::quic; }
    Result<Stream> open_stream() override {
        auto s = c_->open_bi();
        if (!s) return std::unexpected(s.error());
        return split(c_, *s);
    }
    Result<Stream> accept_stream() override {
        auto s = c_->accept_bi();
        if (!s) return std::unexpected(s.error());
        return split(c_, *s);
    }
    void close(std::uint32_t code, std::string_view reason) override { c_->close(code, reason); }
    std::string closed() override { return c_->closed(); }

  private:
    std::shared_ptr<Conn> c_;
    NodeId remote_;
    Bytes alpn_;
};

// "ip:port" or "[ip]:port".
std::optional<asio::ip::udp::endpoint> parse_socket_addr(std::string_view text) {
    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos) return std::nullopt;
    auto host = text.substr(0, colon);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    std::uint16_t port = 0;
    const auto digits = text.substr(colon + 1);
    if (std::from_chars(digits.data(), digits.data() + digits.size(), port).ec != std::errc{}) return std::nullopt;
    std::error_code ec;
    const auto address = asio::ip::make_address(std::string(host), ec);
    if (ec) return std::nullopt;
    return asio::ip::udp::endpoint(address, port);
}

} // namespace

struct Quic::Impl {
    std::shared_ptr<quic::Engine> engine;
};

Quic::Quic(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Quic::~Quic() { impl_->engine->shutdown(); }

Result<std::shared_ptr<Quic>> Quic::bind(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                         const RelayConfig& relay, Router router, QuicOptions options) {
    quic::Engine::Config config;
    config.seed = seed;
    config.options = options;
    if (!relay.self_hosted.empty()) {
        auto url = quic::RelayUrl::parse(relay.self_hosted);
        if (!url) return std::unexpected(url.error());
        config.relay = std::move(*url);
    }
    const auto at = parse_socket_addr(bind);
    if (!at || !at->address().is_v4())
        return fail(NodeError::Kind::invalid_address, std::format("invalid address \"{}\": the QUIC endpoint binds IPv4", bind));
    config.bind = *at;
    config.alpns = router.alpns();
    config.on_accept = [router = std::move(router)](std::shared_ptr<Conn> c) {
        Connection shared = std::make_shared<QuicConnection>(std::move(c));
        std::thread([router, shared] { router.dispatch(shared); }).detach();
    };
    auto engine = quic::Engine::start(std::move(config));
    if (!engine) return std::unexpected(engine.error());
    return std::shared_ptr<Quic>(new Quic(std::make_unique<Impl>(Impl{std::move(*engine)})));
}

Result<Connection> Quic::dial(const NodeId& peer, std::span<const SocketAddr> hints, std::string_view alpn) {
    auto connect_error = [&](std::string why) {
        return fail(NodeError::Kind::connect, std::format("connecting to {}: {}", peer.to_string(), why));
    };
    std::vector<quic::Address> direct;
    for (const auto& hint : hints) {
        const auto at = parse_socket_addr(hint);
        if (!at) return connect_error("invalid address hint: " + hint);
        if (at->address().is_v4()) direct.push_back(quic::Address::of(*at)); // the socket is IPv4
    }
    const auto engine = impl_->engine;
    auto conn = engine->dial(peer.as_bytes(), direct, std::string(alpn));
    if (!conn) return connect_error(conn.error().message());
    Connection shared = std::make_shared<QuicConnection>(*conn);
    const auto proved = shared->remote();
    if (proved != peer) {
        shared->close(CLOSE_WRONG_PEER, "wrong node identity");
        return fail(NodeError::Kind::wrong_peer,
                    std::format("expected node {}, the peer proved {}", peer.to_string(), proved.to_string()));
    }
    const auto got = shared->alpn();
    if (auto ok = check_alpn(peer, alpn, &got); !ok) {
        shared->close(0, "");
        return std::unexpected(ok.error());
    }
    return shared;
}

Result<Connection> Quic::dial_any(const SocketAddr& addr, std::string_view) {
    return fail(NodeError::Kind::invalid_address, std::format("invalid address \"{}\": QUIC needs the node's key", addr));
}

std::vector<SocketAddr> Quic::local_addrs() const { return impl_->engine->local_addrs(); }

void Quic::close() { impl_->engine->shutdown(); }

} // namespace loa::p2p
