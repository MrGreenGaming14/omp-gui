// The iroh relay client: QUIC packets as relay datagrams over a libwebsockets connection (TLS for https URLs).

#include <blake3.h>
#include <libwebsockets.h>

#include <deque>
#include <format>

#include "loa/runtime/log.hpp"
#include "quic.hpp"

namespace loa::p2p::quic {
namespace {

using namespace std::chrono_literals;
using Frame = std::vector<std::uint8_t>; // `LWS_PRE` bytes of headroom, then the relay frame

// Relay frame types (iroh-relay `protos::{common,relay,handshake}`).
constexpr std::uint8_t SERVER_CHALLENGE = 0, CLIENT_AUTH = 1, SERVER_CONFIRMS_AUTH = 2, SERVER_DENIES_AUTH = 3,
                       CLIENT_TO_RELAY_DATAGRAM = 4, RELAY_TO_CLIENT_DATAGRAM = 6, RELAY_TO_CLIENT_DATAGRAM_BATCH = 7,
                       PING = 9, PONG = 10;
constexpr char DOMAIN_SEP_CHALLENGE[] = "iroh-relay handshake v1 challenge signature";
constexpr std::size_t MAX_QUEUE = 1024;
constexpr std::size_t MAX_MESSAGE = 1024 * 1024;

std::optional<std::uint64_t> read_varint(std::span<const std::uint8_t>& in) {
    if (in.empty()) return std::nullopt;
    const std::size_t len = std::size_t{1} << (in[0] >> 6);
    if (in.size() < len) return std::nullopt;
    std::uint64_t v = in[0] & 0x3f;
    for (std::size_t i = 1; i < len; ++i) v = v << 8 | in[i];
    in = in.subspan(len);
    return v;
}

// A frame of `type` with `parts` concatenated.
Frame frame(std::uint8_t type, std::initializer_list<std::span<const std::uint8_t>> parts) {
    Frame out(LWS_PRE);
    out.push_back(type);
    for (const auto part : parts) out.insert(out.end(), part.begin(), part.end());
    return out;
}

Frame client_auth(const trust::NodeIdentity& identity, std::span<const std::uint8_t> challenge) {
    blake3_hasher h;
    blake3_hasher_init_derive_key(&h, DOMAIN_SEP_CHALLENGE);
    blake3_hasher_update(&h, challenge.data(), challenge.size());
    Key derived;
    blake3_hasher_finalize(&h, derived.data(), derived.size());
    const auto signature = identity.sign(derived);
    const auto len = static_cast<std::uint8_t>(signature.size()); // postcard `serde_bytes` length
    return frame(CLIENT_AUTH, {identity.public_key().as_bytes(), {&len, 1}, signature});
}

int on_event(lws* wsi, lws_callback_reasons reason, void*, void* in, std::size_t len);
const lws_protocols PROTOCOLS[] = {{"relay", on_event, 0, 0, 0, nullptr, 0}, LWS_PROTOCOL_LIST_TERM};

class RelayClient final : public Relay {
  public:
    RelayClient(RelayUrl url, trust::NodeIdentity identity, OnDatagram on_datagram)
        : url_(std::move(url)), identity_(std::move(identity)), on_datagram_(std::move(on_datagram)) {
        static std::once_flag quiet;
        std::call_once(quiet, [] { lws_set_log_level(LLL_ERR, nullptr); });
        thread_ = std::thread([this] { run(); });
    }
    ~RelayClient() override { stop(); }

    void send(const Key& to, std::span<const std::uint8_t> packet) override {
        static constexpr std::uint8_t ECN_NOT_ECT = 0;
        std::scoped_lock lock(mutex_);
        if (queue_.size() >= MAX_QUEUE) return;
        queue_.push_back(frame(CLIENT_TO_RELAY_DATAGRAM, {to, {&ECN_NOT_ECT, 1}, packet}));
        if (context_) lws_cancel_service(context_);
    }

    void stop() override {
        {
            std::scoped_lock lock(mutex_);
            if (std::exchange(stopping_, true)) return;
            if (context_) lws_cancel_service(context_);
        }
        stopped_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    int on_event(lws* wsi, lws_callback_reasons reason, void* in, std::size_t len) {
        switch (reason) {
        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
        case LWS_CALLBACK_CLIENT_CLOSED:
            end(in && reason == LWS_CALLBACK_CLIENT_CONNECTION_ERROR ? std::string(static_cast<const char*>(in), len)
                                                                    : "the relay connection closed");
            return 0;
        case LWS_CALLBACK_CLIENT_RECEIVE:
            incoming_.append(static_cast<const char*>(in), len);
            if (incoming_.size() > MAX_MESSAGE) return end("oversized WebSocket message");
            if (!lws_is_final_fragment(wsi) || lws_remaining_packet_payload(wsi) > 0) return 0;
            return on_message(std::exchange(incoming_, {}));
        case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
            std::scoped_lock lock(mutex_);
            if (wsi_ && authed_ && !queue_.empty()) lws_callback_on_writable(wsi_);
            return 0;
        }
        case LWS_CALLBACK_CLIENT_WRITEABLE: {
            Frame out;
            {
                std::scoped_lock lock(mutex_);
                auto& from = !control_.empty() || !authed_ ? control_ : queue_;
                if (from.empty()) return 0;
                out = std::move(from.front());
                from.pop_front();
                if (!control_.empty() || (authed_ && !queue_.empty())) lws_callback_on_writable(wsi);
            }
            return lws_write(wsi, out.data() + LWS_PRE, out.size() - LWS_PRE, LWS_WRITE_BINARY) < 0 ? end("write failed") : 0;
        }
        default: return 0;
        }
    }

  private:
    // Records why the connection ended; -1 closes it.
    int end(std::string why) {
        if (ended_.empty()) ended_ = std::move(why);
        open_ = false;
        return -1;
    }

    // Answers one relay frame: the auth handshake, pings and datagrams for this node.
    int on_message(const std::string& message) {
        std::span<const std::uint8_t> body(reinterpret_cast<const std::uint8_t*>(message.data()), message.size());
        const auto type = read_varint(body);
        const auto reply = [&](Frame f) {
            std::scoped_lock lock(mutex_);
            control_.push_back(std::move(f));
            lws_callback_on_writable(wsi_);
        };
        if (type == SERVER_CHALLENGE) {
            if (body.size() != 16) return end("bad server challenge");
            reply(client_auth(identity_, body));
        } else if (type == SERVER_CONFIRMS_AUTH) {
            runtime::log::debug("p2p", std::format("relay {}:{} connected", url_.host, url_.port));
            std::scoped_lock lock(mutex_);
            authed_ = true;
            lws_callback_on_writable(wsi_);
        } else if (type == SERVER_DENIES_AUTH) {
            const auto n = read_varint(body);
            const auto reason = n && *n <= body.size() ? std::string(reinterpret_cast<const char*>(body.data()), *n) : "";
            return end(std::format("the relay denied our authentication ({})", reason));
        } else if (type == PING) {
            if (body.size() != 8) return end("bad ping");
            reply(frame(PONG, {body}));
        } else if (type == RELAY_TO_CLIENT_DATAGRAM || type == RELAY_TO_CLIENT_DATAGRAM_BATCH) {
            const bool batch = type == RELAY_TO_CLIENT_DATAGRAM_BATCH;
            if (body.size() < 32 + (batch ? 3u : 1u)) return end("bad datagram frame");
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
                on_datagram_(from, Frame(body.begin(), body.begin() + static_cast<std::ptrdiff_t>(n)));
            }
        } // gone, health, status, restarting: nothing to do
        return 0;
    }

    // One connection, serviced until it ends or the client stops; whether it authenticated.
    bool connect_once() {
        lws_context_creation_info info{};
        info.port = CONTEXT_PORT_NO_LISTEN;
        info.protocols = PROTOCOLS;
        info.user = this;
        if (url_.tls) info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
        auto* context = lws_create_context(&info);
        if (!context) {
            end("no websocket context");
            return false;
        }
        const auto host = url_.host.find(':') == std::string::npos ? url_.host : "[" + url_.host + "]";
        const auto authority = host + ":" + url_.port;
        lws_client_connect_info ci{};
        ci.context = context;
        ci.address = url_.host.c_str();
        ci.port = std::stoi(url_.port);
        ci.path = url_.path.c_str();
        ci.host = authority.c_str();
        ci.origin = authority.c_str();
        ci.protocol = "iroh-relay-v2,iroh-relay-v1";
        ci.local_protocol_name = "relay";
        ci.ssl_connection = url_.tls ? LCCSCF_USE_SSL : 0;
        ci.pwsi = &wsi_;
        {
            std::scoped_lock lock(mutex_);
            context_ = context;
            open_ = !stopping_;
            authed_ = false;
            control_.clear();
        }
        ended_.clear();
        if (open_ && !lws_client_connect_via_info(&ci)) end("connection failed");
        while (open_ && !stopping()) lws_service(context, 0);
        {
            std::scoped_lock lock(mutex_);
            context_ = nullptr;
            wsi_ = nullptr;
        }
        lws_context_destroy(context);
        return authed_;
    }

    void run() {
        for (auto delay = 500ms; !stopping();) {
            if (connect_once()) delay = 500ms;
            std::unique_lock lock(mutex_);
            if (stopping_) return;
            runtime::log::debug("p2p", std::format("relay {}:{}: {}", url_.host, url_.port, ended_));
            if (stopped_.wait_for(lock, delay, [&] { return stopping_; })) return;
            delay = std::min(delay * 2, std::chrono::milliseconds(10s));
        }
    }

    bool stopping() {
        std::scoped_lock lock(mutex_);
        return stopping_;
    }

    RelayUrl url_;
    trust::NodeIdentity identity_;
    OnDatagram on_datagram_;
    std::mutex mutex_;
    std::condition_variable stopped_;
    bool stopping_ = false, authed_ = false;
    lws_context* context_ = nullptr;
    lws* wsi_ = nullptr;
    std::deque<Frame> control_, queue_; // handshake and pongs; datagrams, sent once authenticated
    // Service thread only.
    bool open_ = false;
    std::string ended_, incoming_;
    std::thread thread_;
};

int on_event(lws* wsi, lws_callback_reasons reason, void*, void* in, std::size_t len) {
    auto* client = static_cast<RelayClient*>(lws_context_user(lws_get_context(wsi)));
    return client ? client->on_event(wsi, reason, in, len) : 0;
}

} // namespace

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
    if (out.host.empty() || port.size() > 5 || !std::ranges::all_of(port, [](char c) { return c >= '0' && c <= '9'; }))
        return invalid();
    out.port = port.empty() ? (out.tls ? "443" : "80") : std::string(port);
    out.path = path.substr(0, path.rfind('/') + 1) + "relay";
    return out;
}

std::unique_ptr<Relay> Relay::start(RelayUrl url, trust::NodeIdentity identity, OnDatagram on_datagram) {
    return std::make_unique<RelayClient>(std::move(url), std::move(identity), std::move(on_datagram));
}

} // namespace loa::p2p::quic
