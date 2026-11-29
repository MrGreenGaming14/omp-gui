#include <algorithm>
#include <condition_variable>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <thread>

#include "p2p.hpp"

namespace loa::p2p {
namespace yamux {


enum class Tag : std::uint8_t { data = 0, window_update = 1, ping = 2, go_away = 3 };

inline constexpr std::uint16_t SYN = 1;
inline constexpr std::uint16_t ACK = 2;
inline constexpr std::uint16_t FIN = 4;
inline constexpr std::uint16_t RST = 8;

inline constexpr std::size_t HEADER_SIZE = 12;
// The initial window of every stream, per the yamux specification.
inline constexpr std::uint32_t DEFAULT_CREDIT = 256 * 1024;
// The largest data body a peer may send in one frame.
inline constexpr std::uint32_t MAX_FRAME_BODY = 1024 * 1024;

inline constexpr std::uint32_t GO_AWAY_NORMAL = 0;
inline constexpr std::uint32_t GO_AWAY_PROTOCOL_ERROR = 1;
inline constexpr std::uint32_t GO_AWAY_INTERNAL_ERROR = 2;

struct Header {
    std::uint8_t version = 0;
    Tag tag = Tag::data;
    std::uint16_t flags = 0;
    std::uint32_t stream_id = 0;
    // Body length for data; credit for window updates; opaque id for pings; code for go-away.
    std::uint32_t length = 0;

    static Header data(std::uint32_t id, std::uint32_t len, std::uint16_t flags = 0) { return {0, Tag::data, flags, id, len}; }
    static Header window_update(std::uint32_t id, std::uint32_t credit, std::uint16_t flags = 0) {
        return {0, Tag::window_update, flags, id, credit};
    }
    static Header ping(std::uint32_t id, std::uint16_t flags) { return {0, Tag::ping, flags, 0, id}; }
    static Header go_away(std::uint32_t code) { return {0, Tag::go_away, 0, 0, code}; }

    friend bool operator==(const Header&, const Header&) = default;
};

[[nodiscard]] std::array<std::uint8_t, HEADER_SIZE> encode(const Header& header);
// Refuses versions other than 0 and unknown tags (`decode` errors).
[[nodiscard]] Result<Header> decode(std::span<const std::uint8_t, HEADER_SIZE> bytes);

struct Config {
    std::size_t max_num_streams = 512;
    std::size_t split_send_size = 16 * 1024;
};


std::array<std::uint8_t, HEADER_SIZE> encode(const Header& h) {
    std::array<std::uint8_t, HEADER_SIZE> out{h.version, static_cast<std::uint8_t>(h.tag), static_cast<std::uint8_t>(h.flags >> 8),
                                              static_cast<std::uint8_t>(h.flags)};
    for (int i = 0; i < 4; ++i) {
        out[4 + i] = static_cast<std::uint8_t>(h.stream_id >> (24 - 8 * i));
        out[8 + i] = static_cast<std::uint8_t>(h.length >> (24 - 8 * i));
    }
    return out;
}

Result<Header> decode(std::span<const std::uint8_t, HEADER_SIZE> b) {
    if (b[0] != 0) return fail(Errc::parse, std::format("unknown yamux version {}", b[0]));
    if (b[1] > 3) return fail(Errc::parse, std::format("unknown yamux frame type {}", b[1]));
    const auto be32 = [&](std::size_t i) {
        return std::uint32_t{b[i]} << 24 | std::uint32_t{b[i + 1]} << 16 | std::uint32_t{b[i + 2]} << 8 | b[i + 3];
    };
    return Header{0, static_cast<Tag>(b[1]), static_cast<std::uint16_t>(b[2] << 8 | b[3]), be32(4), be32(8)};
}

namespace {

struct StreamState {
    std::uint32_t id;
    std::uint32_t send_window;
    std::uint32_t recv_window = DEFAULT_CREDIT; // credit the peer still has
    std::uint32_t consumed = 0;                 // read by the application, not yet credited back
    std::deque<std::uint8_t> buf;
    bool recv_closed = false, send_closed = false, reset = false;
};

Bytes frame(const Header& h, std::span<const std::uint8_t> body = {}) {
    const auto head = encode(h);
    Bytes out(head.begin(), head.end());
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

} // namespace

} // namespace yamux
using namespace yamux;

struct Mux::Impl : std::enable_shared_from_this<Impl> {
    Impl(std::shared_ptr<Socket> s, bool client_, Config c)
        : socket(std::move(s)), client(client_), config(c), next_id(client_ ? 1 : 2) {}

    std::shared_ptr<Socket> socket;
    bool client;
    Config config;
    std::mutex m;
    std::condition_variable cv;
    std::map<std::uint32_t, std::shared_ptr<StreamState>> streams;
    std::deque<std::shared_ptr<StreamState>> inbound;
    std::deque<Bytes> out;
    std::uint32_t next_id;
    bool ended = false;
    std::string reason;

    void enqueue(Bytes bytes) {
        out.push_back(std::move(bytes));
        cv.notify_all();
    }
    void end(std::string why) {
        if (ended) return;
        ended = true;
        reason = std::move(why);
        for (auto& [_, st] : streams) st->recv_closed = st->send_closed = true;
        streams.clear();
        cv.notify_all();
    }
    void terminate(std::uint32_t code, std::string why) {
        if (ended) return;
        enqueue(frame(Header::go_away(code)));
        end(std::move(why));
    }
    void forget_if_done(const std::shared_ptr<StreamState>& st) {
        if (!st->reset && !(st->send_closed && st->recv_closed)) return;
        if (auto it = streams.find(st->id); it != streams.end() && it->second == st) streams.erase(it);
    }

    void writer() {
        std::unique_lock lock(m);
        for (;;) {
            cv.wait(lock, [&] { return !out.empty() || ended; });
            if (out.empty()) break;
            auto bytes = std::move(out.front());
            out.pop_front();
            lock.unlock();
            auto ok = socket->write_all(bytes);
            lock.lock();
            if (!ok) {
                out.clear();
                end(ok.error().to_string());
                break;
            }
        }
        lock.unlock();
        socket->shutdown();
    }

    // False at a clean end of stream before any byte.
    Result<bool> read_exact(std::span<std::uint8_t> buf) {
        for (bool any = false; !buf.empty(); any = true) {
            auto n = socket->read(buf);
            if (!n) return std::unexpected(n.error());
            if (*n == 0) return any ? fail(Errc::io, "early eof") : Result<bool>(false);
            buf = buf.subspan(*n);
        }
        return true;
    }

    void reader() {
        const auto stop = [&](std::string why, bool protocol) {
            std::lock_guard lock(m);
            protocol ? terminate(GO_AWAY_PROTOCOL_ERROR, std::move(why)) : end(std::move(why));
        };
        std::array<std::uint8_t, HEADER_SIZE> head{};
        for (;;) {
            auto got = read_exact(head);
            if (!got || !*got) return stop(got ? "peer closed the connection" : got.error().to_string(), false);
            auto header = decode(head);
            if (!header) return stop(header.error().to_string(), true);
            Bytes body;
            if (header->tag == Tag::data && header->length > 0) {
                if (header->length > MAX_FRAME_BODY) return stop("yamux frame body too large", true);
                body.resize(header->length);
                auto full = read_exact(body);
                if (!full || !*full) return stop(full ? "early eof" : full.error().to_string(), false);
            }
            std::lock_guard lock(m);
            if (ended || !on_frame(*header, std::move(body))) return;
        }
    }

    bool on_frame(const Header& h, Bytes body) {
        const auto protocol = [&](std::string why) {
            terminate(GO_AWAY_PROTOCOL_ERROR, std::move(why));
            return false;
        };
        if (h.tag == Tag::go_away) {
            end("connection is closed");
            return false;
        }
        if (h.tag == Tag::ping) {
            if (!(h.flags & ACK) && (h.stream_id == 0 || streams.contains(h.stream_id)))
                enqueue(frame(Header::ping(h.length, ACK)));
            return true;
        }
        const bool data = h.tag == Tag::data, fin = h.flags & FIN;
        const auto id = h.stream_id;
        auto it = streams.find(id);
        if (h.flags & RST) {
            if (it != streams.end()) {
                it->second->reset = true;
                streams.erase(it);
                cv.notify_all();
            }
            return true;
        }
        if (h.flags & SYN) {
            const bool remote_id = id != 0 && id % 2 == (client ? 0u : 1u);
            if (!remote_id || it != streams.end()) return protocol(std::format("invalid stream id {}", id));
            if (streams.size() >= config.max_num_streams) {
                terminate(data ? GO_AWAY_INTERNAL_ERROR : GO_AWAY_PROTOCOL_ERROR, "maximum number of streams reached");
                return false;
            }
            if (data && body.size() > DEFAULT_CREDIT) return protocol("1st body of stream exceeds default credit");
            if (!data && h.length > UINT32_MAX - DEFAULT_CREDIT) return protocol("header contains invalid credit");
            auto st = std::make_shared<StreamState>(StreamState{.id = id, .send_window = DEFAULT_CREDIT + (data ? 0 : h.length)});
            st->recv_window -= static_cast<std::uint32_t>(body.size());
            st->buf.assign(body.begin(), body.end());
            st->recv_closed = fin;
            streams.emplace(id, st);
            inbound.push_back(st);
            enqueue(frame(Header::window_update(id, 0, ACK)));
            cv.notify_all();
            return true;
        }
        if (it == streams.end()) return true; // possibly dropped earlier
        auto& st = *it->second;
        if (data) {
            if (body.size() > st.recv_window) return protocol("frame body larger than window of stream");
            st.recv_window -= static_cast<std::uint32_t>(body.size());
            st.buf.insert(st.buf.end(), body.begin(), body.end());
        } else {
            if (h.length > UINT32_MAX - st.send_window) return protocol("could not increase the send window");
            st.send_window += h.length;
        }
        if (fin) st.recv_closed = true;
        forget_if_done(it->second);
        cv.notify_all();
        return true;
    }
};

namespace {

using Impl = Mux::Impl;

struct Handle {
    std::shared_ptr<Impl> session;
    std::shared_ptr<StreamState> st;

    ~Handle() {
        std::lock_guard lock(session->m);
        if (!session->ended && !st->reset && !(st->send_closed && st->recv_closed)) {
            if (!st->send_closed && !st->recv_closed)
                session->enqueue(frame(Header::data(st->id, 0, RST)));
            else if (!st->send_closed)
                session->enqueue(frame(Header::data(st->id, 0, FIN)));
        }
        st->send_closed = st->recv_closed = true;
        session->forget_if_done(st);
    }
};

struct YamuxSend final : SendHalf {
    std::shared_ptr<Handle> h;
    explicit YamuxSend(std::shared_ptr<Handle> handle) : h(std::move(handle)) {}

    Result<> write_all(std::span<const std::uint8_t> data) override {
        auto& s = *h->session;
        auto& st = *h->st;
        std::unique_lock lock(s.m);
        while (!data.empty()) {
            s.cv.wait(lock, [&] { return st.send_window > 0 || st.reset || st.send_closed || s.ended; });
            if (s.ended) return fail(Errc::io, "connection is closed");
            if (st.reset) return fail(Errc::io, "stream reset");
            if (st.send_closed) return fail(Errc::io, "write after shutdown");
            const auto k = std::min({static_cast<std::size_t>(st.send_window), data.size(), s.config.split_send_size});
            st.send_window -= static_cast<std::uint32_t>(k);
            s.enqueue(frame(Header::data(st.id, static_cast<std::uint32_t>(k)), data.first(k)));
            data = data.subspan(k);
        }
        return {};
    }

    Result<> shutdown() override {
        auto& s = *h->session;
        std::lock_guard lock(s.m);
        if (h->st->send_closed || h->st->reset) return {};
        h->st->send_closed = true;
        if (!s.ended) s.enqueue(frame(Header::data(h->st->id, 0, FIN)));
        s.forget_if_done(h->st);
        return {};
    }
};

struct YamuxRecv final : RecvHalf {
    std::shared_ptr<Handle> h;
    explicit YamuxRecv(std::shared_ptr<Handle> handle) : h(std::move(handle)) {}

    Result<std::size_t> read(std::span<std::uint8_t> buf) override {
        if (buf.empty()) return std::size_t{0};
        auto& s = *h->session;
        auto& st = *h->st;
        std::unique_lock lock(s.m);
        s.cv.wait(lock, [&] { return !st.buf.empty() || st.recv_closed || st.reset || s.ended; });
        if (st.buf.empty()) return st.reset ? fail(Errc::io, "stream reset") : Result<std::size_t>(0);
        const auto n = std::min(buf.size(), st.buf.size());
        std::copy_n(st.buf.begin(), n, buf.begin());
        st.buf.erase(st.buf.begin(), st.buf.begin() + static_cast<std::ptrdiff_t>(n));
        st.consumed += static_cast<std::uint32_t>(n);
        if (st.consumed >= DEFAULT_CREDIT / 2 && !st.recv_closed && !s.ended) {
            s.enqueue(frame(Header::window_update(st.id, st.consumed)));
            st.recv_window += std::exchange(st.consumed, 0);
        }
        return n;
    }
};

Stream make_stream(std::shared_ptr<Impl> s, std::shared_ptr<StreamState> st) {
    // In place: a temporary Handle's destructor would reset the stream.
    auto h = std::make_shared<Handle>(std::move(s), std::move(st));
    return Stream{std::make_unique<YamuxSend>(h), std::make_unique<YamuxRecv>(h)};
}

} // namespace

Mux::~Mux() { close("connection handles dropped"); }

std::shared_ptr<Mux> Mux::start(std::shared_ptr<Socket> socket, bool client) {
    auto impl = std::make_shared<Impl>(std::move(socket), client, Config{});
    std::thread([impl] { impl->reader(); }).detach();
    std::thread([impl] { impl->writer(); }).detach();
    return std::shared_ptr<Mux>(new Mux(std::move(impl)));
}

Result<Stream> Mux::open() {
    std::lock_guard lock(impl_->m);
    if (impl_->ended) return fail(Errc::io, "connection is closed");
    if (impl_->streams.size() >= impl_->config.max_num_streams)
        return fail(Errc::io, "maximum number of streams reached");
    if (impl_->next_id > UINT32_MAX - 2) return fail(Errc::io, "number of stream ids has been exhausted");
    const auto id = std::exchange(impl_->next_id, impl_->next_id + 2);
    auto st = std::make_shared<StreamState>(StreamState{.id = id, .send_window = DEFAULT_CREDIT});
    impl_->streams.emplace(id, st);
    impl_->enqueue(frame(Header::window_update(id, 0, SYN)));
    return make_stream(impl_, std::move(st));
}

Result<Stream> Mux::accept() {
    std::unique_lock lock(impl_->m);
    impl_->cv.wait(lock, [&] { return !impl_->inbound.empty() || impl_->ended; });
    if (impl_->inbound.empty()) return fail(Errc::io, impl_->reason);
    auto st = std::move(impl_->inbound.front());
    impl_->inbound.pop_front();
    lock.unlock();
    return make_stream(impl_, std::move(st));
}

void Mux::close(std::string reason) {
    std::lock_guard lock(impl_->m);
    impl_->terminate(GO_AWAY_NORMAL, std::move(reason));
}

std::string Mux::closed() {
    std::unique_lock lock(impl_->m);
    impl_->cv.wait(lock, [&] { return impl_->ended; });
    return impl_->reason;
}

} // namespace loa::p2p
