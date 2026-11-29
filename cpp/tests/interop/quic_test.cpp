// The C++ QUIC transport against Rust (`loa-interop quic-*`): the Rust
// `loa_p2p` transport and raw iroh 1.5, on the direct path and through a local
// self-hosted `iroh-relay` 1.5 server (`LOA_IROH_RELAY`, built by run.sh).

#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <thread>

#include "loa/p2p/quic.hpp"
#include "loa/p2p/wire.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/trust/key.hpp"
#include "rust_process.hpp"

using namespace loa::p2p;
using namespace std::chrono_literals;
using interop::Process;

namespace {

std::array<std::uint8_t, 32> seed(std::uint8_t b) {
    std::array<std::uint8_t, 32> s;
    s.fill(b);
    return s;
}
NodeId key(std::uint8_t b) { return loa::trust::NodeIdentity::from_secret_bytes(seed(b)).public_key(); }
std::string seed_hex(std::uint8_t b) {
    std::string out;
    for (int i = 0; i < 32; ++i) out += std::format("{:02x}", b);
    return out;
}

Bytes pattern(std::size_t n) {
    Bytes out(n);
    for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<std::uint8_t>(i % 251);
    return out;
}

std::uint16_t free_tcp_port() {
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    socklen_t len = sizeof addr;
    ::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len);
    ::close(s);
    return ntohs(addr.sin_port);
}

bool accepts(std::uint16_t port) {
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    const bool ok = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0;
    ::close(s);
    return ok;
}

// A local `iroh-relay --dev` on plain HTTP, QUIC address discovery off.
class RelayServer {
  public:
    RelayServer() {
        const char* binary = std::getenv("LOA_IROH_RELAY");
        REQUIRE_MESSAGE(binary != nullptr, "set LOA_IROH_RELAY to an iroh-relay 1.5 binary (cpp/tests/interop/run.sh does)");
        const auto port = free_tcp_port();
        const auto config = dir_.path() / "relay.toml";
        std::ofstream(config) << std::format("http_bind_addr = \"127.0.0.1:{}\"\nenable_quic_addr_discovery = false\n"
                                             "enable_metrics = false\n",
                                             port);
        url_ = std::format("http://127.0.0.1:{}", port);
        pid_ = ::fork();
        REQUIRE(pid_ >= 0);
        if (pid_ == 0) {
            const std::string path = config.string();
            ::execl(binary, binary, "--dev", "-c", path.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }
        for (int i = 0; i < 200 && !accepts(port); ++i) std::this_thread::sleep_for(50ms);
        REQUIRE_MESSAGE(accepts(port), "iroh-relay did not start");
    }
    RelayServer(const RelayServer&) = delete;
    RelayServer& operator=(const RelayServer&) = delete;
    ~RelayServer() {
        ::kill(pid_, SIGTERM);
        ::waitpid(pid_, nullptr, 0);
    }
    [[nodiscard]] const std::string& url() const { return url_; }

  private:
    loa::runtime::TempDir dir_ = *loa::runtime::TempDir::create();
    std::string url_;
    pid_t pid_ = -1;
};

// Echoes every stream; remembers how each connection arrived.
class Echo final : public ProtocolHandler {
  public:
    void handle(Connection conn) override {
        {
            std::scoped_lock lock(mutex_);
            kinds_.push_back(conn->kind());
            cv_.notify_all();
        }
        while (auto s = conn->accept_stream()) {
            std::thread([s = std::make_shared<Stream>(std::move(*s))] {
                std::uint8_t buf[65536];
                for (;;) {
                    auto n = s->recv->read(buf);
                    if (!n || *n == 0) break;
                    if (!s->send->write_all({buf, *n})) return;
                }
                (void)s->send->shutdown();
            }).detach();
        }
    }
    std::optional<TransportKind> wait(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        if (!cv_.wait_for(lock, timeout, [&] { return !kinds_.empty(); })) return std::nullopt;
        return kinds_.front();
    }

  private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<TransportKind> kinds_;
};

Bytes echo(PeerConnection& conn, const Bytes& data) {
    auto stream = conn.open_stream();
    REQUIRE_MESSAGE(stream, stream.error().to_string());
    std::thread writer([&] {
        CHECK(stream->send->write_all(data));
        CHECK(stream->send->shutdown());
    });
    Bytes out;
    std::uint8_t buf[65536];
    for (;;) {
        auto n = stream->recv->read(buf);
        REQUIRE_MESSAGE(n, n.error().to_string());
        if (*n == 0) break;
        out.insert(out.end(), buf, buf + *n);
    }
    writer.join();
    return out;
}

const wire::ControlFrame HELLO{wire::Control(wire::Hello{"0.1.0", {{"omp/control", 1}}, "cpp"})};

// `READY <key> <addr>` from `quic-serve`.
std::pair<std::string, std::string> ready(Process& rust) {
    const auto line = rust.read_line(30s);
    REQUIRE_MESSAGE(line.starts_with("READY "), line);
    const auto space = line.find(' ', 6);
    return {line.substr(6, space - 6), line.substr(space + 1)};
}

} // namespace

TEST_CASE("quic direct path: C++ dials the Rust transport, 4 MiB echo, both see QUIC") {
    Process rust({"quic-serve", seed_hex(1)});
    const auto [rust_key, addr] = ready(rust);
    CHECK(rust_key == key(1).to_string());
    auto cpp = Quic::bind(seed(2), "127.0.0.1:0", RelayConfig::off(), Router{});
    REQUIRE(cpp);
    auto conn = (*cpp)->dial(key(1), std::vector<SocketAddr>{addr}, "omp/bench/1");
    REQUIRE_MESSAGE(conn, conn.error().to_string());
    CHECK((*conn)->kind() == TransportKind::quic);
    const auto data = pattern(4 << 20);
    CHECK(echo(**conn, data) == data);
    CHECK(rust.read_line(10s) == "ACCEPTED " + key(2).to_string() + " quic");
    (*conn)->close(0, "done");
    (*cpp)->close();
}

TEST_CASE("relay: C++ dials the Rust transport through a self-hosted iroh-relay, omp/control/1 hello") {
    RelayServer relay;
    Process rust({"quic-serve", seed_hex(1), relay.url()});
    (void)ready(rust);
    auto cpp = Quic::bind(seed(2), "127.0.0.1:0", RelayConfig::self_hosted_at(relay.url()), Router{});
    REQUIRE(cpp);
    // No address hints: the relay is the only path.
    auto conn = (*cpp)->dial(key(1), {}, wire::CONTROL);
    REQUIRE_MESSAGE(conn, conn.error().to_string());
    CHECK((*conn)->kind() == TransportKind::relay);
    CHECK((*conn)->remote() == key(1));
    auto stream = (*conn)->open_stream();
    REQUIRE(stream);
    auto answer = wire::call<wire::ControlFrame>(*stream, HELLO);
    REQUIRE_MESSAGE(answer, answer.error().to_string());
    CHECK(*answer == HELLO);
    const auto data = pattern(512 * 1024);
    CHECK(echo(**conn, data) == data);
    CHECK(rust.read_line(10s) == "ACCEPTED " + key(2).to_string() + " relay");
    (*conn)->close(0, "done");
    (*cpp)->close();
}

TEST_CASE("relay: iroh dials the C++ transport through a self-hosted iroh-relay") {
    RelayServer relay;
    auto served = std::make_shared<Echo>();
    Router router;
    router.handler(wire::CONTROL, served);
    auto cpp = Quic::bind(seed(3), "127.0.0.1:0", RelayConfig::self_hosted_at(relay.url()), router);
    REQUIRE(cpp);
    Process rust({"quic-dial", relay.url(), key(3).to_string(), "300000"});
    CHECK(rust.read_line(60s) == "DIALED relay=true echo=true");
    CHECK(served->wait(5s) == TransportKind::relay);
    (*cpp)->close();
}

TEST_CASE("relay: two C++ endpoints through a self-hosted iroh-relay") {
    RelayServer relay;
    auto served = std::make_shared<Echo>();
    Router router;
    router.handler(wire::CONTROL, served);
    auto a = Quic::bind(seed(4), "127.0.0.1:0", RelayConfig::self_hosted_at(relay.url()), router);
    auto b = Quic::bind(seed(5), "127.0.0.1:0", RelayConfig::self_hosted_at(relay.url()), Router{});
    REQUIRE(a);
    REQUIRE(b);
    auto conn = (*b)->dial(key(4), {}, wire::CONTROL);
    REQUIRE_MESSAGE(conn, conn.error().to_string());
    CHECK((*conn)->kind() == TransportKind::relay);
    const auto data = pattern(256 * 1024);
    CHECK(echo(**conn, data) == data);
    CHECK(served->wait(5s) == TransportKind::relay);
    (*b)->close();
    (*a)->close();
}
