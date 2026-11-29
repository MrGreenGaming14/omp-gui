// Loopback echo micro-benchmark of the QUIC transport (`loa::p2p::Quic`).
//
//   loa_p2p_quic_bench                      C++ client and C++ echo server in one process
//   loa_p2p_quic_bench <key-hex> <ip:port>  C++ client against an external echo server
//                                           (e.g. `loa-interop quic-echo`, ALPN omp/bench/1)
//
// Prints round-trip latency of 64-byte messages on one stream and echo
// throughput of a 64 MiB stream (bytes sent, echoed and read back).

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include "loa/p2p/quic.hpp"
#include "loa/trust/key.hpp"

using namespace loa::p2p;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::string_view ALPN = "omp/bench/1";
constexpr int ROUND_TRIPS = 2000;
constexpr std::size_t BULK = 64u << 20;

std::array<std::uint8_t, 32> seed(std::uint8_t b) {
    std::array<std::uint8_t, 32> s;
    s.fill(b);
    return s;
}

class Echo final : public ProtocolHandler {
  public:
    void handle(Connection conn) override {
        while (auto s = conn->accept_stream()) {
            std::thread([s = std::make_shared<Stream>(std::move(*s))] {
                std::vector<std::uint8_t> buf(65536);
                for (;;) {
                    auto n = s->recv->read(buf);
                    if (!n || *n == 0) break;
                    if (!s->send->write_all({buf.data(), *n})) return;
                }
                (void)s->send->shutdown();
            }).detach();
        }
    }
};

int fail(const std::string& what) {
    std::fprintf(stderr, "bench: %s\n", what.c_str());
    return 1;
}

int run(PeerConnection& conn) {
    // Latency: one stream, 64-byte message, wait for its echo, repeat.
    auto stream = conn.open_stream();
    if (!stream) return fail(stream.error().to_string());
    std::vector<std::uint8_t> msg(64, 0x5a), back(64);
    std::vector<double> us;
    for (int i = 0; i < ROUND_TRIPS; ++i) {
        const auto t0 = Clock::now();
        if (!stream->send->write_all(msg) || !stream->recv->read_exact(back)) return fail("round trip failed");
        us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
    }
    (void)stream->send->shutdown();
    std::ranges::sort(us);
    std::printf("latency  64 B round trip: p50 %.1f us, p99 %.1f us (%d trips)\n", us[us.size() / 2], us[us.size() * 99 / 100],
                ROUND_TRIPS);

    // Throughput: write BULK bytes while reading the echo back.
    auto bulk = conn.open_stream();
    if (!bulk) return fail(bulk.error().to_string());
    const auto t0 = Clock::now();
    auto writer = std::async(std::launch::async, [&] {
        std::vector<std::uint8_t> chunk(256 * 1024, 0xa5);
        for (std::size_t sent = 0; sent < BULK; sent += chunk.size())
            if (!bulk->send->write_all(chunk)) return false;
        return bulk->send->shutdown().has_value();
    });
    std::vector<std::uint8_t> buf(256 * 1024);
    std::size_t got = 0;
    for (;;) {
        auto n = bulk->recv->read(buf);
        if (!n) return fail(n.error().to_string());
        if (*n == 0) break;
        got += *n;
    }
    if (!writer.get() || got != BULK) return fail("bulk echo incomplete");
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    std::printf("throughput echo %zu MiB: %.2f s, %.1f MiB/s each way\n", BULK >> 20, secs, (BULK >> 20) / secs);
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    auto client = Quic::bind(seed(2), "127.0.0.1:0", RelayConfig::off(), Router{});
    if (!client) return fail(client.error().to_string());
    if (argc == 3) {
        auto peer = loa::trust::PublicKey::parse(argv[1]);
        if (!peer) return fail("bad key");
        auto conn = (*client)->dial(*peer, std::vector<SocketAddr>{argv[2]}, ALPN);
        if (!conn) return fail(conn.error().to_string());
        return run(**conn);
    }
    Router router;
    router.handler(ALPN, std::make_shared<Echo>());
    auto server = Quic::bind(seed(1), "127.0.0.1:0", RelayConfig::off(), router);
    if (!server) return fail(server.error().to_string());
    const auto id = loa::trust::NodeIdentity::from_secret_bytes(seed(1)).public_key();
    auto conn = (*client)->dial(id, (*server)->local_addrs(), ALPN);
    if (!conn) return fail(conn.error().to_string());
    const int rc = run(**conn);
    (*client)->close();
    (*server)->close();
    std::fflush(stdout);
    std::_Exit(rc); // detached echo threads may still be draining
}
