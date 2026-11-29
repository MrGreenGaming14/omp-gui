// The QUIC endpoint: the UDP socket and relay path, packet routing by
// connection id, accepting, and dialing with staggered attempts.

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/udp.h>

#include <cerrno>

#include <gnutls/crypto.h>

#include <asio/post.hpp>

#include <algorithm>
#include <cstring>
#include <format>
#include <future>

#include "loa/runtime/log.hpp"
#include "loa/trust/key.hpp"
#include "quic/internal.hpp"

namespace loa::p2p::quic {
namespace {

using namespace std::chrono_literals;

constexpr std::array<std::uint8_t, 6> RELAY_PREFIX{0xfd, 0x15, 0x7e, 0x1a, 0x7b, 0x0e};
// Direct hints start this far apart (happy eyeballs); the relay follows them.
constexpr auto STAGGER = 250ms;
constexpr auto RELAY_AFTER = 500ms;

constexpr int SOCKET_BUFFER = 4 << 20;
constexpr int RECV_BATCH = 64;
} // namespace

// ---- addresses ----

Address Address::of(const asio::ip::udp::endpoint& ep) {
    Address a;
    std::memcpy(&a.storage, ep.data(), ep.size());
    a.len = static_cast<socklen_t>(ep.size());
    return a;
}

Address Address::of(const ngtcp2_addr& addr) {
    Address a;
    std::memcpy(&a.storage, addr.addr, addr.addrlen);
    a.len = addr.addrlen;
    return a;
}

Address Address::relay(std::uint32_t index) {
    Address a;
    sockaddr_in6 sin6{};
    sin6.sin6_family = AF_INET6;
    sin6.sin6_port = htons(1);
    std::memcpy(sin6.sin6_addr.s6_addr, RELAY_PREFIX.data(), RELAY_PREFIX.size());
    for (int i = 0; i < 4; ++i) sin6.sin6_addr.s6_addr[12 + i] = static_cast<std::uint8_t>(index >> (24 - 8 * i));
    std::memcpy(&a.storage, &sin6, sizeof sin6);
    a.len = sizeof sin6;
    return a;
}

std::optional<std::uint32_t> Address::relay_index() const {
    if (storage.ss_family != AF_INET6) return std::nullopt;
    const auto& sin6 = reinterpret_cast<const sockaddr_in6&>(storage);
    if (std::memcmp(sin6.sin6_addr.s6_addr, RELAY_PREFIX.data(), RELAY_PREFIX.size()) != 0) return std::nullopt;
    std::uint32_t index = 0;
    for (int i = 0; i < 4; ++i) index = index << 8 | sin6.sin6_addr.s6_addr[12 + i];
    return index;
}

asio::ip::udp::endpoint Address::endpoint() const {
    asio::ip::udp::endpoint ep;
    std::memcpy(ep.data(), &storage, len);
    ep.resize(len);
    return ep;
}

// ---- lifecycle ----

Engine::Engine(Config c, TlsCredentials t, Key key)
    : config(std::move(c)), tls(std::move(t)), public_key(key), socket_(io), work_(asio::make_work_guard(io)) {}

Result<std::shared_ptr<Engine>> Engine::start(Config config) {
    const auto identity = trust::NodeIdentity::from_secret_bytes(config.seed);
    const Key key = identity.public_key().as_bytes();
    auto tls = TlsCredentials::make(config.seed, key);
    if (!tls) return std::unexpected(tls.error());
    const auto bind = config.bind;
    auto relay = config.relay;
    auto engine = std::make_shared<Engine>(std::move(config), std::move(*tls), key);
    std::error_code ec;
    engine->socket_.open(bind.protocol(), ec);
    if (!ec) engine->socket_.bind(bind, ec);
    if (ec) return fail(NodeError::Kind::net, std::format("binding {}:{}: {}", bind.address().to_string(), bind.port(), ec.message()));
    // Bursts of a full congestion window must not overflow the default 208 KiB.
    engine->socket_.set_option(asio::socket_base::receive_buffer_size(SOCKET_BUFFER), ec);
    engine->socket_.set_option(asio::socket_base::send_buffer_size(SOCKET_BUFFER), ec);
    engine->socket_.non_blocking(true, ec);
    const int one = 1;
    (void)::setsockopt(engine->socket_.native_handle(), SOL_UDP, UDP_GRO, &one, sizeof one);
    engine->local_ = Address::of(engine->socket_.local_endpoint());
    auto* raw = engine.get();
    if (relay)
        engine->relay_ = std::make_unique<RelayClient>(*relay, identity, [raw](const Key& from, std::vector<std::uint8_t> packet) {
            asio::post(raw->io, [raw, from, packet = std::move(packet)] {
                if (auto conn = raw->on_datagram(Address::relay(0), raw->relay_address(from), packet)) conn->settle();
            });
        });
    asio::post(engine->io, [raw] { raw->receive(); });
    engine->thread_ = std::thread([raw] { raw->io.run(); });
    return engine;
}

Engine::~Engine() { shutdown(); }

void Engine::shutdown() {
    std::call_once(shutdown_, [&] {
        closing_ = true;
        if (relay_) relay_->stop();
        if (!thread_.joinable()) return;
        std::promise<void> done;
        asio::post(io, [&] {
            close_all();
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

void Engine::close_all() {
    const auto all = conns_;
    for (const auto& conn : all) {
        conn->close_now(0, "");
        retire(conn);
    }
}

void Engine::post(std::function<void()> work) { asio::post(io, std::move(work)); }

// ---- packets ----

void Engine::receive() {
    socket_.async_wait(asio::socket_base::wait_read, [this](const std::error_code& ec) {
        if (ec == asio::error::operation_aborted || !socket_.is_open()) return;
        // Drain a batch, then send once per touched connection (ACKs coalesce).
        std::vector<std::shared_ptr<Conn>> touched;
        for (int i = 0; i < RECV_BATCH; ++i) {
            Address from;
            std::size_t segment = 0;
            const auto n = receive_one(from, segment);
            if (n < 0) break;
            // GRO may coalesce packets of one sender: `segment` bytes each.
            for (std::size_t at = 0; at < static_cast<std::size_t>(n); at += segment) {
                const auto len = std::min(segment, static_cast<std::size_t>(n) - at);
                auto conn = on_datagram(local_, from, {rx_buffer_.data() + at, len});
                if (conn && std::ranges::find(touched, conn) == touched.end()) touched.push_back(std::move(conn));
            }
        }
        for (const auto& conn : touched) conn->settle();
        receive();
    });
}

ssize_t Engine::receive_one(Address& from, std::size_t& segment) {
    iovec iov{rx_buffer_.data(), rx_buffer_.size()};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
    msghdr msg{};
    msg.msg_name = &from.storage;
    msg.msg_namelen = sizeof from.storage;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    ssize_t n;
    do {
        n = ::recvmsg(socket_.native_handle(), &msg, 0);
    } while (n < 0 && (errno == EINTR || errno == ECONNREFUSED));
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

void Engine::send_packet(const Address& to, std::span<const std::uint8_t> data) {
    if (const auto index = to.relay_index()) {
        if (relay_ && *index > 0 && *index <= relay_peers_.size()) relay_->send(relay_peers_[*index - 1], data);
        return;
    }
    std::error_code ec;
    socket_.send_to(asio::buffer(data.data(), data.size()), to.endpoint(), 0, ec);
}

void Engine::send_batch(const Address& to, std::span<const std::uint8_t> data, std::size_t segment) {
    if (data.size() > segment && gso_ && !to.relay_index()) {
        Address dest = to;
        iovec iov{const_cast<std::uint8_t*>(data.data()), data.size()};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(std::uint16_t))] = {};
        msghdr msg{};
        msg.msg_name = dest.sa();
        msg.msg_namelen = dest.len;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        auto* c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_UDP;
        c->cmsg_type = UDP_SEGMENT;
        c->cmsg_len = CMSG_LEN(sizeof(std::uint16_t));
        const auto size = static_cast<std::uint16_t>(segment);
        std::memcpy(CMSG_DATA(c), &size, sizeof size);
        ssize_t n;
        do {
            n = ::sendmsg(socket_.native_handle(), &msg, 0);
        } while (n < 0 && errno == EINTR);
        if (n >= 0 || (errno != EIO && errno != EINVAL && errno != ENOPROTOOPT)) return; // sent, or dropped like any datagram
        gso_ = false; // no GSO here: one datagram at a time from now on
    }
    for (std::size_t at = 0; at < data.size(); at += segment) send_packet(to, data.subspan(at, std::min(segment, data.size() - at)));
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
    if (data[0] & 0x80) return accept(local, remote, data); // unknown short headers are dropped
    return nullptr;
}

std::shared_ptr<Conn> Engine::accept(const Address& local, const Address& remote, std::span<const std::uint8_t> data) {
    if (closing_ || config.alpns.empty()) return nullptr;
    ngtcp2_pkt_hd hd{};
    if (ngtcp2_accept(&hd, data.data(), data.size()) != 0) return nullptr;
    auto conn = std::make_shared<Conn>(*this, weak_from_this(), true, local, remote);
    conn->on_handshake = [this](const std::shared_ptr<Conn>& c, const std::string& error) {
        if (!error.empty()) {
            runtime::log::debug("p2p", std::format("QUIC handshake failed: {}", error));
            return;
        }
        if (config.on_accept) config.on_accept(c);
    };
    if (auto r = conn->init_server(hd, config.alpns); !r) {
        runtime::log::debug("p2p", r.error().message());
        retire(conn);
        return nullptr;
    }
    conns_.insert(conn);
    conn->on_packet(local, remote, data);
    return conn;
}

void Engine::add_cid(const ngtcp2_cid& cid, const std::shared_ptr<Conn>& conn) {
    auto key = cid_key(cid);
    by_cid_[key] = conn;
    conn->cids.push_back(std::move(key));
}

void Engine::remove_cid(const ngtcp2_cid& cid) { by_cid_.erase(cid_key(cid)); }

void Engine::retire(const std::shared_ptr<Conn>& conn) {
    for (const auto& key : conn->cids)
        if (auto it = by_cid_.find(key); it != by_cid_.end() && it->second == conn) by_cid_.erase(it);
    conns_.erase(conn);
    conn->release();
}

Address Engine::relay_address(const Key& peer) {
    auto [it, added] = relay_index_.try_emplace(peer, static_cast<std::uint32_t>(relay_peers_.size() + 1));
    if (added) relay_peers_.push_back(peer);
    return Address::relay(it->second);
}

// ---- dialing ----

namespace {

// Attempts racing for one dial; the first finished handshake wins.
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

} // namespace

std::shared_ptr<Conn> Engine::launch(const Key& peer, const Address& to, const std::string& alpn, const Conn::Notify& notify) {
    const Address from = to.relay_index() ? Address::relay(0) : local_;
    auto conn = std::make_shared<Conn>(*this, weak_from_this(), false, from, to);
    conn->on_handshake = notify;
    if (auto r = conn->init_client(peer, alpn); !r) {
        retire(conn);
        notify(conn, r.error().message());
        return nullptr;
    }
    conns_.insert(conn);
    conn->start();
    return conn;
}

Result<std::shared_ptr<Conn>> Engine::dial(const Key& peer, const std::vector<Address>& direct, const std::string& alpn) {
    if (closing_) return fail(NodeError::Kind::net, "the endpoint is closed");
    if (direct.empty() && !relay_) return fail(NodeError::Kind::connect, "no addresses to dial");
    auto race = std::make_shared<Race>();
    race->total = direct.size() + (relay_ ? 1 : 0);
    Conn::Notify notify = [race](const std::shared_ptr<Conn>& c, const std::string& error) {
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
    const auto deadline = std::chrono::steady_clock::now() + config.options.dial_timeout;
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
    if (closing_) return fail(NodeError::Kind::net, "the endpoint is closed");
    return fail(exhausted ? NodeError::Kind::connect : NodeError::Kind::timeout, exhausted ? error : "timed out");
}

std::vector<std::string> Engine::local_addrs() const {
    std::error_code ec;
    const auto ep = socket_.local_endpoint(ec);
    if (ec) return {};
    const auto port = ep.port();
    if (!ep.address().is_unspecified()) return {std::format("{}:{}", ep.address().to_string(), port)};
    std::vector<std::string> out;
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return out;
    for (auto* ifa = list; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        char text[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr)->sin_addr, text, sizeof text);
        out.push_back(std::format("{}:{}", text, port));
    }
    ::freeifaddrs(list);
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

} // namespace loa::p2p::quic
