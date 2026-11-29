// The native QUIC transport: handshake identity and label checks, flow control
// on large streams, idle timeouts, concurrency, close reasons; plus the relay
// client's codec. Rust interop and the relay path: cpp/tests/interop.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>

#include "loa/p2p/quic.hpp"
#include "loa/trust/key.hpp"
#include "quic/blake3.hpp"
#include "quic/relay.hpp"

using namespace loa::p2p;
using namespace std::chrono_literals;

namespace {

constexpr std::string_view ALPN = "omp/test/1";

std::array<std::uint8_t, 32> seed(std::uint8_t b) {
    std::array<std::uint8_t, 32> s;
    s.fill(b);
    return s;
}
NodeId key(std::uint8_t b) { return loa::trust::NodeIdentity::from_secret_bytes(seed(b)).public_key(); }

std::string hex(std::span<const std::uint8_t> bytes) {
    std::string out;
    for (auto b : bytes) out += std::format("{:02x}", b);
    return out;
}

Bytes pattern(std::size_t n, std::uint8_t salt) {
    Bytes out(n);
    for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<std::uint8_t>((i * 31 + salt) % 251);
    return out;
}

Bytes read_all(RecvHalf& rx) {
    Bytes out;
    std::uint8_t buf[65536];
    for (;;) {
        auto n = rx.read(buf);
        REQUIRE_MESSAGE(n.has_value(), n.error().to_string());
        if (*n == 0) return out;
        out.insert(out.end(), buf, buf + *n);
    }
}

// Echoes every stream of every connection; counts connections.
class Echo final : public ProtocolHandler {
  public:
    void handle(Connection conn) override {
        {
            std::scoped_lock lock(mutex_);
            conns_.push_back(conn);
            cv_.notify_all();
        }
        while (auto s = conn->accept_stream()) {
            std::thread([s = std::make_shared<Stream>(std::move(*s))] {
                std::uint8_t buf[32768];
                for (;;) {
                    auto n = s->recv->read(buf);
                    if (!n || *n == 0) break;
                    if (!s->send->write_all({buf, *n})) return;
                }
                (void)s->send->shutdown();
            }).detach();
        }
    }
    Connection wait(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        if (!cv_.wait_for(lock, timeout, [&] { return taken_ < conns_.size(); })) return nullptr;
        return conns_[taken_++];
    }
    std::size_t count() {
        std::scoped_lock lock(mutex_);
        return conns_.size();
    }

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<Connection> conns_;
    std::size_t taken_ = 0;
};

struct Pair {
    std::shared_ptr<Echo> echo = std::make_shared<Echo>();
    std::shared_ptr<Quic> server, client;
    std::vector<SocketAddr> hints;

    explicit Pair(QuicOptions options = {}, std::uint8_t server_seed = 1, std::uint8_t client_seed = 2) {
        Router router;
        router.handler(ALPN, echo);
        auto s = Quic::bind(seed(server_seed), "127.0.0.1:0", RelayConfig::off(), router, options);
        auto c = Quic::bind(seed(client_seed), "127.0.0.1:0", RelayConfig::off(), Router{}, options);
        REQUIRE(s);
        REQUIRE(c);
        server = *s;
        client = *c;
        hints = server->local_addrs();
        REQUIRE(hints.size() == 1);
    }
    ~Pair() {
        client->close();
        server->close();
    }
};

// Sends `data` on a new stream while reading the echo; returns the echo.
Bytes round_trip(PeerConnection& conn, const Bytes& data) {
    auto stream = conn.open_stream();
    REQUIRE(stream);
    auto writer = std::async(std::launch::async, [&] {
        auto w = stream->send->write_all(data);
        auto f = stream->send->shutdown();
        return w.has_value() && f.has_value();
    });
    auto echoed = read_all(*stream->recv);
    CHECK(writer.get());
    return echoed;
}

} // namespace

TEST_CASE("blake3 matches the reference implementation") {
    CHECK(hex(loa::p2p::quic::blake3_hash({})) == "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262");
    Bytes input(1000);
    for (std::size_t i = 0; i < input.size(); ++i) input[i] = static_cast<std::uint8_t>(i % 251);
    CHECK(hex(loa::p2p::quic::blake3_hash(input)) == "b43670a52d1af24abdac5d2c3ed19ff4e62b60a618e823ad555888b1b0b91cff");
    const Bytes challenge(16, 7);
    CHECK(hex(loa::p2p::quic::blake3_derive_key("iroh-relay handshake v1 challenge signature", challenge)) ==
          "f767323def67a32a46e288838714814aaae784141c769b9ffe53b64ae417bd21");
}

TEST_CASE("relay URLs: http(s) only, joined with the relay path") {
    using loa::p2p::quic::RelayUrl;
    auto dev = RelayUrl::parse("http://127.0.0.1:3340");
    REQUIRE(dev);
    CHECK_FALSE(dev->tls);
    CHECK(dev->host == "127.0.0.1");
    CHECK(dev->port == "3340");
    CHECK(dev->path == "/relay");
    auto prefixed = RelayUrl::parse("https://relay.example.com/prefix/");
    REQUIRE(prefixed);
    CHECK(prefixed->tls);
    CHECK(prefixed->port == "443");
    CHECK(prefixed->path == "/prefix/relay");
    auto v6 = RelayUrl::parse("http://[::1]:8080/a");
    REQUIRE(v6);
    CHECK(v6->host == "::1");
    CHECK(v6->path == "/relay");
    for (const auto* bad : {"not a url", "ftp://relay.example.com", "http://", "http://host:port/"})
        CHECK(RelayUrl::parse(bad).error().kind() == NodeError::Kind::invalid_address);
}

TEST_CASE("relay frames: ClientAuth signs the derived challenge key, datagrams carry the destination") {
    namespace frame = loa::p2p::quic::relay_frame;
    const auto identity = loa::trust::NodeIdentity::from_secret_bytes(seed(1));
    std::array<std::uint8_t, 16> challenge;
    challenge.fill(7);
    const auto auth = frame::client_auth(identity, challenge);
    REQUIRE(auth.size() == 1 + 32 + 1 + 64);
    CHECK(auth[0] == frame::CLIENT_AUTH);
    CHECK(std::equal(auth.begin() + 1, auth.begin() + 33, identity.public_key().as_bytes().begin()));
    CHECK(auth[33] == 64);
    const auto message = loa::p2p::quic::blake3_derive_key("iroh-relay handshake v1 challenge signature", challenge);
    CHECK(identity.public_key().verify(message, std::span<const std::uint8_t, 64>(auth.data() + 34, 64)));

    const auto to = key(2).as_bytes();
    const Bytes packet{1, 2, 3};
    const auto dgram = frame::datagram(to, packet);
    REQUIRE(dgram.size() == 1 + 32 + 1 + 3);
    CHECK(dgram[0] == frame::CLIENT_TO_RELAY_DATAGRAM);
    CHECK(std::equal(dgram.begin() + 1, dgram.begin() + 33, to.begin()));
    CHECK(dgram[33] == 0);
    CHECK(Bytes(dgram.begin() + 34, dgram.end()) == packet);
}

TEST_CASE("quic handshake refuses a node that is not the dialed key") {
    Pair pair;
    auto wrong = pair.client->dial(key(9), pair.hints, ALPN);
    REQUIRE_FALSE(wrong);
    CHECK(wrong.error().kind() == NodeError::Kind::connect);
    CHECK(wrong.error().message().find("different node key") != std::string::npos);
    CHECK(pair.echo->wait(300ms) == nullptr);
    // The right key still connects on the same endpoint.
    auto right = pair.client->dial(key(1), pair.hints, ALPN);
    REQUIRE(right);
    CHECK((*right)->remote() == key(1));
}

TEST_CASE("quic handshake fails on a label the server does not serve") {
    Pair pair;
    auto other = pair.client->dial(key(1), pair.hints, "omp/other/1");
    REQUIRE_FALSE(other);
    CHECK(other.error().kind() == NodeError::Kind::connect);
    CHECK(other.error().message().find("TLS alert 120") != std::string::npos); // no_application_protocol
    CHECK(pair.echo->wait(300ms) == nullptr);
}

TEST_CASE("quic streams echo large payloads both ways under flow control") {
    Pair pair;
    auto conn = pair.client->dial(key(1), pair.hints, ALPN);
    REQUIRE(conn);
    // Larger than the 1.25 MB stream window and the 1 MiB write buffer.
    const auto big = pattern(8 * 1024 * 1024 + 17, 3);
    CHECK(round_trip(**conn, big) == big);
    // Three streams at once on one connection.
    std::vector<std::future<bool>> streams;
    for (std::uint8_t i = 0; i < 3; ++i)
        streams.push_back(std::async(std::launch::async, [&, i] {
            const auto data = pattern(3 * 1024 * 1024 + i, i);
            return round_trip(**conn, data) == data;
        }));
    for (auto& s : streams) CHECK(s.get());
    // An empty stream finishes cleanly.
    CHECK(round_trip(**conn, {}).empty());
}

TEST_CASE("quic connections time out when the peer goes silent, and keep-alives prevent it") {
    SUBCASE("silent") {
        QuicOptions silent;
        silent.idle_timeout = 300ms;
        silent.keep_alive = 0ms;
        Pair pair(silent);
        auto conn = pair.client->dial(key(1), pair.hints, ALPN);
        REQUIRE(conn);
        auto incoming = pair.echo->wait(2s);
        REQUIRE(incoming);
        const auto started = std::chrono::steady_clock::now();
        CHECK((*conn)->closed() == "timed out");
        CHECK(incoming->closed() == "timed out");
        CHECK(std::chrono::steady_clock::now() - started < 3s);
        CHECK_FALSE((*conn)->open_stream());
    }
    SUBCASE("kept alive") {
        QuicOptions alive;
        alive.idle_timeout = 300ms;
        alive.keep_alive = 100ms;
        Pair pair(alive);
        auto conn = pair.client->dial(key(1), pair.hints, ALPN);
        REQUIRE(conn);
        std::this_thread::sleep_for(1s);
        const Bytes ping{'p', 'i', 'n', 'g'};
        CHECK(round_trip(**conn, ping) == ping);
    }
}

TEST_CASE("quic serves many concurrent connections") {
    Pair pair;
    constexpr int CLIENTS = 8;
    std::vector<std::future<bool>> clients;
    for (int i = 0; i < CLIENTS; ++i)
        clients.push_back(std::async(std::launch::async, [&, i] {
            auto ep = Quic::bind(seed(static_cast<std::uint8_t>(10 + i)), "127.0.0.1:0", RelayConfig::off(), Router{});
            if (!ep) return false;
            auto conn = (*ep)->dial(key(1), pair.hints, ALPN);
            if (!conn || (*conn)->remote() != key(1)) return false;
            const auto data = pattern(256 * 1024, static_cast<std::uint8_t>(i));
            const bool ok = round_trip(**conn, data) == data;
            (*ep)->close();
            return ok;
        }));
    for (auto& c : clients) CHECK(c.get());
    CHECK(pair.echo->count() == CLIENTS);
}

TEST_CASE("quic close reasons read like noq's") {
    Pair pair;
    auto conn = pair.client->dial(key(1), pair.hints, ALPN);
    REQUIRE(conn);
    auto incoming = pair.echo->wait(2s);
    REQUIRE(incoming);
    (*conn)->close(7, "done");
    CHECK(incoming->closed() == "closed by peer: done (code 7)");
    CHECK((*conn)->closed() == "closed");
    CHECK_FALSE((*conn)->open_stream());

    // Closing an endpoint closes its connections with code 0.
    auto again = pair.client->dial(key(1), pair.hints, ALPN);
    REQUIRE(again);
    auto second = pair.echo->wait(2s);
    REQUIRE(second);
    pair.client->close();
    CHECK(second->closed() == "closed by peer: 0");
    CHECK((*again)->closed() == "closed");
}

TEST_CASE("quic dial fails without a route or an answer") {
    QuicOptions quick;
    quick.dial_timeout = 300ms;
    auto ep = Quic::bind(seed(2), "127.0.0.1:0", RelayConfig::off(), Router{}, quick);
    REQUIRE(ep);
    CHECK((*ep)->dial(key(1), {}, ALPN).error().kind() == NodeError::Kind::connect);
    const std::vector<SocketAddr> bad{"not an address"};
    CHECK((*ep)->dial(key(1), bad, ALPN).error().kind() == NodeError::Kind::connect);
    // Nothing answers on the discard port.
    const std::vector<SocketAddr> silent{"127.0.0.1:9"};
    const auto started = std::chrono::steady_clock::now();
    CHECK_FALSE((*ep)->dial(key(1), silent, ALPN));
    CHECK(std::chrono::steady_clock::now() - started < 2s);
    CHECK(Quic::bind(seed(3), "[::1]:0", RelayConfig::off(), Router{}).error().kind() == NodeError::Kind::invalid_address);
}
