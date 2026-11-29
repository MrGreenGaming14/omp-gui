#include <gnutls/crypto.h>
#include <ngtcp2/ngtcp2_crypto_gnutls.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>

#include "loa/p2p/tcp.hpp"
#include "quic/internal.hpp"

namespace loa::p2p::quic {
namespace {

constexpr std::uint64_t STREAM_WINDOW = 1'250'000;
constexpr std::uint64_t CONN_WINDOW = 16 * 1024 * 1024;
constexpr std::uint64_t MAX_BUFFERED = 1024 * 1024;
constexpr std::size_t CREDIT_BATCH = 64 * 1024;
constexpr std::size_t CHUNK = 64 * 1024;
constexpr std::size_t MAX_VECS = 16;
constexpr std::size_t MAX_PACKET = 1500;
constexpr std::size_t MAX_BATCH = 64;

constexpr auto& SPKI_PREFIX = ED25519_SPKI_PREFIX;
constexpr std::array<std::uint8_t, 16> PKCS8_PREFIX{0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06,
                                                    0x03, 0x2b, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20};
constexpr char PRIORITY[] =
    "%DISABLE_TLS13_COMPAT_MODE:NORMAL:-VERS-ALL:+VERS-TLS1.3:-CIPHER-ALL:+AES-128-GCM:+AES-256-GCM:"
    "+CHACHA20-POLY1305:-GROUP-ALL:+GROUP-X25519:+GROUP-SECP256R1:+GROUP-SECP384R1:"
    "-SIGN-ALL:+SIGN-EDDSA-ED25519:-CTYPE-ALL:+CTYPE-CLI-RAWPK:+CTYPE-SRV-RAWPK";

std::unexpected<NodeError> tls_error(std::string_view what, int rv) {
    return fail(NodeError::Kind::net, std::format("TLS {}: {}", what, gnutls_strerror(rv)));
}

int verify_peer(gnutls_session_t s) {
    auto* ref = static_cast<SessionRef*>(gnutls_session_get_ptr(s));
    if (gnutls_certificate_type_get2(s, GNUTLS_CTYPE_PEERS) != GNUTLS_CRT_RAWPK) return -1;
    unsigned n = 0;
    const gnutls_datum_t* certs = gnutls_certificate_get_peers(s, &n);
    if (n != 1 || certs[0].size != SPKI_PREFIX.size() + 32 ||
        std::memcmp(certs[0].data, SPKI_PREFIX.data(), SPKI_PREFIX.size()) != 0)
        return -1;
    Key key;
    std::memcpy(key.data(), certs[0].data + SPKI_PREFIX.size(), key.size());
    ref->proved = key;
    return ref->expected && *ref->expected != key ? -1 : 0;
}

Conn& self(void* user_data) { return *static_cast<Conn*>(user_data); }

StreamState* stream_of(Conn& c, std::int64_t id) {
    auto it = c.streams.find(id);
    return it == c.streams.end() ? nullptr : it->second.get();
}

void log_printf(void*, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

ngtcp2_cid random_cid(std::size_t len) {
    ngtcp2_cid cid{};
    cid.datalen = len;
    gnutls_rnd(GNUTLS_RND_RANDOM, cid.data, len);
    return cid;
}

std::string peer_reason(ngtcp2_conn* conn) {
    const ngtcp2_ccerr* e = ngtcp2_conn_get_ccerr(conn);
    const std::string reason(reinterpret_cast<const char*>(e->reason), e->reasonlen);
    if (e->type == NGTCP2_CCERR_TYPE_APPLICATION)
        return "closed by peer: " + (reason.empty() ? std::to_string(e->error_code)
                                                    : std::format("{} (code {})", reason, e->error_code));
    if (e->error_code >= 0x100 && e->error_code < 0x200)
        return std::format("aborted by peer: the cryptographic handshake failed: TLS alert {}", e->error_code - 0x100);
    return std::format("aborted by peer: transport error {:#x}{}", e->error_code, reason.empty() ? "" : ": " + reason);
}

ngtcp2_callbacks make_callbacks(bool server) {
    ngtcp2_callbacks cb{};
    if (server) {
        cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    } else {
        cb.client_initial = ngtcp2_crypto_client_initial_cb;
        cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
    }
    cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    cb.encrypt = ngtcp2_crypto_encrypt_cb;
    cb.decrypt = ngtcp2_crypto_decrypt_cb;
    cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    cb.update_key = ngtcp2_crypto_update_key_cb;
    cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    cb.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
    cb.rand = [](std::uint8_t* dest, std::size_t len, const ngtcp2_rand_ctx*) { gnutls_rnd(GNUTLS_RND_RANDOM, dest, len); };
    cb.get_new_connection_id2 = [](ngtcp2_conn*, ngtcp2_cid* cid, ngtcp2_stateless_reset_token* token, std::size_t len, void* ud) {
        if (gnutls_rnd(GNUTLS_RND_RANDOM, cid->data, len) != 0) return int{NGTCP2_ERR_CALLBACK_FAILURE};
        cid->datalen = len;
        gnutls_rnd(GNUTLS_RND_RANDOM, token->data, sizeof token->data);
        self(ud).engine.add_cid(*cid, self(ud).shared_from_this());
        return 0;
    };
    cb.remove_connection_id = [](ngtcp2_conn*, const ngtcp2_cid* cid, void* ud) {
        self(ud).engine.remove_cid(*cid);
        return 0;
    };
    cb.handshake_completed = [](ngtcp2_conn*, void* ud) {
        auto& c = self(ud);
        gnutls_datum_t proto{};
        if (gnutls_alpn_get_selected_protocol(c.tls, &proto) == 0)
            c.selected_alpn.assign(reinterpret_cast<const char*>(proto.data), proto.size);
        c.state = Conn::State::established;
        c.cv.notify_all();
        return 0;
    };
    cb.stream_open = [](ngtcp2_conn*, std::int64_t id, void* ud) {
        if (!ngtcp2_is_bidi_stream(id)) return 0; // uni streams are drained and ignored
        auto& c = self(ud);
        auto s = std::make_shared<StreamState>(StreamState{.id = id});
        c.streams[id] = s;
        c.incoming.push_back(std::move(s));
        c.cv.notify_all();
        return 0;
    };
    cb.recv_stream_data = [](ngtcp2_conn* conn, std::uint32_t flags, std::int64_t id, std::uint64_t, const std::uint8_t* data,
                             std::size_t len, void* ud, void*) {
        auto& c = self(ud);
        auto* s = stream_of(c, id);
        if (!s || s->rx_stopped) {
            ngtcp2_conn_extend_max_stream_offset(conn, id, len);
            ngtcp2_conn_extend_max_offset(conn, len);
            return 0;
        }
        const bool fin = flags & NGTCP2_STREAM_DATA_FLAG_FIN;
        const bool wake = s->rx_read == s->rx.size() || fin;
        s->rx.append(reinterpret_cast<const char*>(data), len);
        s->rx_fin = s->rx_fin || fin;
        if (wake) c.cv.notify_all();
        return 0;
    };
    cb.acked_stream_data_offset = [](ngtcp2_conn*, std::int64_t id, std::uint64_t offset, std::uint64_t len, void* ud, void*) {
        auto& c = self(ud);
        auto* s = stream_of(c, id);
        if (!s) return 0;
        const bool full = s->tx_end - s->tx_acked > MAX_BUFFERED;
        while (!s->tx.empty() && s->tx_acked + s->tx.front().size() <= offset + len) {
            s->tx_acked += s->tx.front().size();
            s->tx.pop_front();
        }
        if (full && s->tx_end - s->tx_acked <= MAX_BUFFERED) c.cv.notify_all();
        return 0;
    };
    cb.stream_close2 = [](ngtcp2_conn*, std::uint32_t, std::int64_t id, std::uint64_t rx_code, std::uint64_t, void* ud, void*) {
        auto& c = self(ud);
        if (auto* s = stream_of(c, id)) {
            s->closed = true;
            if (!s->rx_fin && !s->rx_reset) s->rx_reset = rx_code;
            c.streams.erase(id);
        }
        c.cv.notify_all();
        return 0;
    };
    cb.stream_reset = [](ngtcp2_conn*, std::int64_t id, std::uint64_t, std::uint64_t code, void* ud, void*) {
        if (auto* s = stream_of(self(ud), id)) s->rx_reset = code;
        self(ud).cv.notify_all();
        return 0;
    };
    cb.recv_stop_sending = [](ngtcp2_conn*, std::int64_t id, std::uint64_t code, void* ud, void*) {
        if (auto* s = stream_of(self(ud), id)) s->tx_stopped = code;
        self(ud).cv.notify_all();
        return 0;
    };
    cb.extend_max_local_streams_bidi = [](ngtcp2_conn*, std::uint64_t, void* ud) {
        self(ud).cv.notify_all();
        return 0;
    };
    return cb;
}

} // namespace

ngtcp2_tstamp now_ts() {
    return static_cast<ngtcp2_tstamp>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

Result<Credentials> make_credentials(const Key& seed, const Key& public_key) {
    std::vector<std::uint8_t> spki(SPKI_PREFIX.begin(), SPKI_PREFIX.end());
    spki.insert(spki.end(), public_key.begin(), public_key.end());
    std::vector<std::uint8_t> pkcs8(PKCS8_PREFIX.begin(), PKCS8_PREFIX.end());
    pkcs8.insert(pkcs8.end(), seed.begin(), seed.end());
    gnutls_datum_t spki_d{spki.data(), static_cast<unsigned>(spki.size())};
    gnutls_datum_t key_d{pkcs8.data(), static_cast<unsigned>(pkcs8.size())};
    gnutls_certificate_credentials_t raw = nullptr;
    if (int rv = gnutls_certificate_allocate_credentials(&raw); rv < 0) return tls_error("credentials", rv);
    Credentials creds(raw);
    const int rv = gnutls_certificate_set_rawpk_key_mem(raw, &spki_d, &key_d, GNUTLS_X509_FMT_DER, nullptr, 0, nullptr, 0, 0);
    std::fill(pkcs8.begin(), pkcs8.end(), 0);
    if (rv < 0) return tls_error("raw public key", rv);
    gnutls_certificate_set_verify_function(raw, verify_peer);
    return creds;
}

Conn::Conn(Engine& e, std::weak_ptr<Engine> weak, bool is_server, Address l, Address r)
    : engine(e), server(is_server), local(l), remote(r), weak_(std::move(weak)), timer_(std::in_place, e.io) {
    ref.ref.get_conn = [](ngtcp2_crypto_conn_ref* r) { return static_cast<Conn*>(r->user_data)->conn; };
    ref.ref.user_data = this;
}

Conn::~Conn() {
    if (conn) ngtcp2_conn_del(conn);
    if (tls) gnutls_deinit(tls);
}

Result<> Conn::init(const std::vector<std::string>& alpns, const ngtcp2_cid& dcid, const ngtcp2_cid& scid, std::uint32_t version,
                    const ngtcp2_pkt_hd* hd) {
    gnutls_session_t s = nullptr;
    if (int rv = gnutls_init(&s, (server ? GNUTLS_SERVER : GNUTLS_CLIENT) | GNUTLS_ENABLE_RAWPK | GNUTLS_NO_END_OF_EARLY_DATA); rv < 0)
        return tls_error("init", rv);
    tls = s;
    if ((server ? ngtcp2_crypto_gnutls_configure_server_session(tls) : ngtcp2_crypto_gnutls_configure_client_session(tls)) != 0)
        return tls_error("QUIC session", GNUTLS_E_INTERNAL_ERROR);
    if (int rv = gnutls_priority_set_direct(tls, PRIORITY, nullptr); rv < 0) return tls_error("priority", rv);
    if (int rv = gnutls_credentials_set(tls, GNUTLS_CRD_CERTIFICATE, engine.creds.get()); rv < 0) return tls_error("credentials", rv);
    if (server) gnutls_certificate_server_set_request(tls, GNUTLS_CERT_REQUIRE);
    std::vector<gnutls_datum_t> protocols;
    for (const auto& a : alpns)
        protocols.push_back({reinterpret_cast<unsigned char*>(const_cast<char*>(a.data())), static_cast<unsigned>(a.size())});
    if (!protocols.empty())
        if (int rv = gnutls_alpn_set_protocols(tls, protocols.data(), static_cast<unsigned>(protocols.size()), GNUTLS_ALPN_MANDATORY);
            rv < 0)
            return tls_error("ALPN", rv);
    gnutls_session_set_ptr(tls, &ref);
    if (hd) engine.add_cid(hd->dcid, shared_from_this());

    const auto& options = engine.config.options;
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = now_ts();
    settings.no_pmtud = 1;
    if (std::getenv("LOA_QUIC_LOG")) settings.log_printf = log_printf;
    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    params.initial_max_streams_bidi = params.initial_max_streams_uni = 100;
    params.initial_max_stream_data_bidi_local = params.initial_max_stream_data_bidi_remote = STREAM_WINDOW;
    params.initial_max_stream_data_uni = STREAM_WINDOW;
    params.initial_max_data = CONN_WINDOW;
    params.max_idle_timeout = static_cast<ngtcp2_duration>(options.idle_timeout.count()) * NGTCP2_MILLISECONDS;
    if (hd) {
        params.original_dcid = hd->dcid;
        params.original_dcid_present = 1;
        gnutls_rnd(GNUTLS_RND_RANDOM, params.stateless_reset_token, sizeof params.stateless_reset_token);
        params.stateless_reset_token_present = 1;
    }
    const auto callbacks = make_callbacks(server);
    ngtcp2_path path{local.addr(), remote.addr(), nullptr};
    const int rv = server ? ngtcp2_conn_server_new(&conn, &dcid, &scid, &path, version, &callbacks, &settings, &params, nullptr, this)
                          : ngtcp2_conn_client_new(&conn, &dcid, &scid, &path, version, &callbacks, &settings, &params, nullptr, this);
    if (rv != 0) return fail(NodeError::Kind::net, std::format("QUIC: {}", ngtcp2_strerror(rv)));
    ngtcp2_conn_set_tls_native_handle(conn, tls);
    if (options.keep_alive.count() > 0)
        ngtcp2_conn_set_keep_alive_timeout(conn, static_cast<ngtcp2_duration>(options.keep_alive.count()) * NGTCP2_MILLISECONDS);
    engine.add_cid(scid, shared_from_this());
    return {};
}

Result<> Conn::init_client(const Key& expected, const std::string& alpn) {
    ref.expected = expected;
    return init({alpn}, random_cid(16), random_cid(SCID_LEN), NGTCP2_PROTO_VER_V1, nullptr);
}

Result<> Conn::init_server(const ngtcp2_pkt_hd& hd, const std::vector<std::string>& alpns) {
    return init(alpns, hd.scid, random_cid(SCID_LEN), hd.version, &hd);
}

void Conn::on_packet(const Address& from_local, const Address& from_remote, std::span<const std::uint8_t> data) {
    std::unique_lock lock(mutex);
    if (!live()) return;
    Address l = from_local, r = from_remote;
    ngtcp2_path path{l.addr(), r.addr(), nullptr};
    ngtcp2_pkt_info info{};
    if (const int rv = ngtcp2_conn_read_pkt(conn, &path, &info, data.data(), data.size(), now_ts()); rv != 0)
        read_failed_locked(rv);
}

void Conn::settle() {
    std::unique_lock lock(mutex);
    flush_locked();
    report(lock);
}

void Conn::read_failed_locked(int rv) {
    if (rv == NGTCP2_ERR_DRAINING) return terminate_locked(peer_reason(conn));
    if (rv == NGTCP2_ERR_CLOSING) return;
    if (rv == NGTCP2_ERR_DROP_CONN) return terminate_locked("connection dropped");
    if (rv != NGTCP2_ERR_CRYPTO) return abort_locked(rv);
    const auto alert = ngtcp2_conn_get_tls_alert2(conn);
    ngtcp2_ccerr error;
    ngtcp2_ccerr_default(&error);
    ngtcp2_ccerr_set_tls_alert(&error, alert, nullptr, 0);
    send_close_locked(error);
    if (ref.expected && ref.proved && *ref.expected != *ref.proved)
        terminate_locked("the peer proved a different node key");
    else
        terminate_locked(std::format("the cryptographic handshake failed: TLS alert {}", alert));
}

void Conn::abort_locked(int rv) {
    ngtcp2_ccerr error;
    ngtcp2_ccerr_default(&error);
    ngtcp2_ccerr_set_liberr(&error, rv, nullptr, 0);
    send_close_locked(error);
    terminate_locked(std::format("QUIC error: {}", ngtcp2_strerror(rv)));
}

void Conn::on_timer() {
    std::unique_lock lock(mutex);
    if (!live()) return;
    const int rv = ngtcp2_conn_handle_expiry(conn, now_ts());
    if (rv == NGTCP2_ERR_IDLE_CLOSE || rv == NGTCP2_ERR_HANDSHAKE_TIMEOUT)
        terminate_locked("timed out");
    else if (rv != 0)
        abort_locked(rv);
    else
        flush_locked();
    report(lock);
}

void Conn::close_now(std::uint64_t code, std::string_view reason) {
    std::unique_lock lock(mutex);
    if (!live()) return;
    ngtcp2_ccerr error;
    ngtcp2_ccerr_default(&error);
    ngtcp2_ccerr_set_application_error(&error, code, reinterpret_cast<const std::uint8_t*>(reason.data()), reason.size());
    send_close_locked(error);
    terminate_locked("closed");
    report(lock);
}

void Conn::release() {
    std::scoped_lock lock(mutex);
    if (state != State::closed) {
        state = State::closed;
        if (close_reason.empty()) close_reason = "closed";
    }
    timer_.reset();
    if (conn) ngtcp2_conn_del(std::exchange(conn, nullptr));
    if (tls) gnutls_deinit(std::exchange(tls, nullptr));
    cv.notify_all();
}

void Conn::send_close_locked(const ngtcp2_ccerr& error) {
    std::array<std::uint8_t, MAX_PACKET> buf;
    ngtcp2_path_storage ps;
    ngtcp2_path_storage_zero(&ps);
    ngtcp2_pkt_info info{};
    const auto n = ngtcp2_conn_write_connection_close(conn, &ps.path, &info, buf.data(), buf.size(), &error, now_ts());
    if (n > 0) engine.send_packet(Address::of(ps.path.remote), {buf.data(), static_cast<std::size_t>(n)});
}

void Conn::terminate_locked(std::string reason) {
    if (state == State::closed) return;
    state = State::closed;
    close_reason = std::move(reason);
    if (timer_) timer_->cancel();
    cv.notify_all();
    engine.post([self = shared_from_this()] { self->engine.retire(self); });
}

void Conn::report(std::unique_lock<std::mutex>& lock) {
    if (reported || state == State::handshaking) return;
    reported = true;
    const std::string error = state == State::established ? "" : close_reason;
    auto notify = on_handshake;
    lock.unlock();
    if (notify) notify(shared_from_this(), error);
}

namespace {

// The unsent part of `s.tx`; false when it needs more than `vec` holds.
bool gather(StreamState& s, std::array<ngtcp2_vec, MAX_VECS>& vec, std::size_t& count) {
    count = 0;
    std::uint64_t offset = s.tx_acked;
    for (auto& chunk : s.tx) {
        const std::uint64_t end = offset + chunk.size();
        if (end > s.tx_sent) {
            if (count == vec.size()) return false;
            const auto skip = static_cast<std::size_t>(std::max(s.tx_sent, offset) - offset);
            vec[count++] = {chunk.data() + skip, chunk.size() - skip};
        }
        offset = end;
    }
    return true;
}

bool pending(const StreamState& s) { return !s.tx_stopped && (s.tx_sent < s.tx_end || (s.fin_wanted && !s.fin_sent)); }

// Packets for one destination, sent as a GSO batch of equal segments.
class TxBatch {
  public:
    TxBatch(Engine& engine, std::size_t max_packets) : engine_(engine), max_(max_packets) {}
    ~TxBatch() { send(); }

    std::uint8_t* room() { return buffer().data() + used_; }
    void commit(const Address& to, std::size_t n) {
        auto& buf = buffer();
        if (used_ > 0 && (n > segment_ || to.len != to_.len || std::memcmp(&to.storage, &to_.storage, to.len) != 0)) {
            std::array<std::uint8_t, MAX_PACKET> packet;
            std::memcpy(packet.data(), buf.data() + used_, n);
            send();
            std::memcpy(buf.data(), packet.data(), n);
        }
        if (used_ == 0) {
            to_ = to;
            segment_ = n;
            count_ = 0;
        }
        used_ += n;
        if (++count_ >= max_ || n < segment_) send();
    }
    void send() {
        if (used_ > 0) engine_.send_batch(to_, {buffer().data(), used_}, segment_);
        used_ = 0;
    }

  private:
    static std::vector<std::uint8_t>& buffer() {
        thread_local std::vector<std::uint8_t> buf(MAX_PACKET * MAX_BATCH);
        return buf;
    }

    Engine& engine_;
    std::size_t max_;
    Address to_;
    std::size_t used_ = 0, segment_ = 0, count_ = 0;
};

} // namespace

void Conn::flush_locked() {
    if (!live()) return;
    std::vector<std::int64_t> ready;
    for (const auto& [id, s] : streams)
        if (pending(*s)) ready.push_back(id);
    const std::size_t max = std::min(MAX_PACKET, ngtcp2_conn_get_path_max_tx_udp_payload_size(conn));
    TxBatch batch(engine, std::clamp<std::size_t>(ngtcp2_conn_get_send_quantum2(conn) / max, 1, MAX_BATCH));
    const auto ts = now_ts();
    std::size_t next = 0;
    for (;;) {
        std::shared_ptr<StreamState> hold;
        for (; next < ready.size() && !hold; ++next)
            if (auto it = streams.find(ready[next]); it != streams.end() && pending(*it->second)) hold = it->second;
        if (hold) --next; // stay on it until it drains or blocks
        StreamState* s = hold.get();
        std::array<ngtcp2_vec, MAX_VECS> vec{};
        std::size_t count = 0;
        std::uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
        if (s && gather(*s, vec, count) && s->fin_wanted) flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
        ngtcp2_path_storage ps;
        ngtcp2_path_storage_zero(&ps);
        ngtcp2_pkt_info info{};
        ngtcp2_ssize accepted = -1;
        const auto n = ngtcp2_conn_writev_stream(conn, &ps.path, &info, batch.room(), max, &accepted, flags, s ? s->id : -1,
                                                 vec.data(), count, ts);
        if (s && accepted >= 0) {
            s->tx_sent += static_cast<std::uint64_t>(accepted);
            if ((flags & NGTCP2_WRITE_STREAM_FLAG_FIN) && s->tx_sent == s->tx_end) s->fin_sent = true;
        }
        if (n == NGTCP2_ERR_WRITE_MORE) continue;
        if (n == NGTCP2_ERR_STREAM_DATA_BLOCKED || n == NGTCP2_ERR_STREAM_SHUT_WR || n == NGTCP2_ERR_STREAM_NOT_FOUND) {
            if (s && n != NGTCP2_ERR_STREAM_DATA_BLOCKED) s->tx_stopped = s->tx_stopped.value_or(0);
            ++next;
            continue;
        }
        if (n < 0) {
            batch.send();
            return abort_locked(static_cast<int>(n));
        }
        if (n == 0) break;
        batch.commit(Address::of(ps.path.remote), static_cast<std::size_t>(n));
    }
    ngtcp2_conn_update_pkt_tx_time(conn, ts);
    arm_timer_locked();
}

void Conn::arm_timer_locked() {
    if (!timer_) return;
    const auto expiry = ngtcp2_conn_get_expiry2(conn);
    if (expiry == UINT64_MAX) return (void)timer_->cancel();
    const auto now = now_ts();
    timer_->expires_after(std::chrono::nanoseconds(expiry > now ? expiry - now : 0));
    timer_->async_wait([weak = weak_from_this()](const std::error_code& ec) {
        if (auto c = weak.lock(); c && !ec) c->on_timer();
    });
}

void Conn::request_flush_locked() {
    if (flush_queued_) return;
    auto engine_ref = weak_.lock();
    if (!engine_ref) return;
    flush_queued_ = true;
    engine_ref->post([weak = weak_from_this()] {
        auto c = weak.lock();
        if (!c) return;
        std::unique_lock lock(c->mutex);
        c->flush_queued_ = false;
        c->flush_locked();
        c->report(lock);
    });
}

std::unexpected<NodeError> Conn::lost_locked() const {
    return fail(NodeError::Kind::net, "connection lost: " + (close_reason.empty() ? std::string("closed") : close_reason));
}

Result<std::shared_ptr<StreamState>> Conn::open_bi() {
    std::unique_lock lock(mutex);
    for (;;) {
        if (!conn || state != State::established) return lost_locked();
        std::int64_t id = -1;
        const int rv = ngtcp2_conn_open_bidi_stream(conn, &id, nullptr);
        if (rv == 0) return streams[id] = std::make_shared<StreamState>(StreamState{.id = id});
        if (rv != NGTCP2_ERR_STREAM_ID_BLOCKED) return fail(NodeError::Kind::net, ngtcp2_strerror(rv));
        cv.wait(lock);
    }
}

Result<std::shared_ptr<StreamState>> Conn::accept_bi() {
    std::unique_lock lock(mutex);
    cv.wait(lock, [&] { return !incoming.empty() || !live(); });
    if (incoming.empty()) return lost_locked();
    auto s = std::move(incoming.front());
    incoming.pop_front();
    return s;
}

Result<> Conn::write(StreamState& s, std::span<const std::uint8_t> data) {
    std::unique_lock lock(mutex);
    auto stopped = [&] { return fail(NodeError::Kind::io, std::format("stream stopped by peer: error {}", *s.tx_stopped)); };
    if (!live()) return lost_locked();
    if (s.tx_stopped) return stopped();
    if (s.fin_wanted || s.closed) return fail(NodeError::Kind::io, "stream already finished");
    for (std::size_t n = 0; !data.empty(); data = data.subspan(n)) {
        n = std::min(CHUNK, data.size());
        s.tx.emplace_back(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(n));
        s.tx_end += n;
    }
    request_flush_locked();
    cv.wait(lock, [&] { return !live() || s.tx_stopped || s.closed || s.tx_end - s.tx_acked <= MAX_BUFFERED; });
    if (s.tx_stopped) return stopped();
    if (!live()) return lost_locked();
    return {};
}

Result<> Conn::finish(StreamState& s) {
    std::unique_lock lock(mutex);
    if (s.fin_wanted) return {};
    if (!live()) return lost_locked();
    if (s.tx_stopped) return fail(NodeError::Kind::io, std::format("stream stopped by peer: error {}", *s.tx_stopped));
    s.fin_wanted = true;
    request_flush_locked();
    return {};
}

Result<std::size_t> Conn::read(StreamState& s, std::span<std::uint8_t> buf) {
    std::unique_lock lock(mutex);
    cv.wait(lock, [&] { return s.rx_read < s.rx.size() || s.rx_fin || s.rx_reset || !live(); });
    if (s.rx_read < s.rx.size()) {
        const auto n = std::min(buf.size(), s.rx.size() - s.rx_read);
        std::memcpy(buf.data(), s.rx.data() + s.rx_read, n);
        s.rx_read += n;
        if (s.rx_read == s.rx.size() || s.rx_read > CHUNK) s.rx.erase(0, std::exchange(s.rx_read, 0));
        if (live()) {
            if (streams.contains(s.id)) ngtcp2_conn_extend_max_stream_offset(conn, s.id, n);
            ngtcp2_conn_extend_max_offset(conn, n);
            credit_ += n;
            if (credit_ >= CREDIT_BATCH || s.rx.empty()) {
                credit_ = 0;
                request_flush_locked();
            }
        }
        return n;
    }
    if (s.rx_fin) return 0;
    if (s.rx_reset) return fail(NodeError::Kind::io, std::format("stream reset by peer: error {}", *s.rx_reset));
    return lost_locked();
}

void Conn::drop_recv(StreamState& s) {
    std::unique_lock lock(mutex);
    if (s.rx_fin || s.rx_reset || s.closed || !live()) return;
    const auto unread = s.rx.size() - s.rx_read;
    s.rx_stopped = true;
    s.rx.clear();
    s.rx_read = 0;
    ngtcp2_conn_shutdown_stream_read(conn, 0, s.id, 0);
    ngtcp2_conn_extend_max_offset(conn, unread);
    request_flush_locked();
}

void Conn::close(std::uint32_t code, std::string_view reason) {
    if (auto engine_ref = weak_.lock())
        engine_ref->post([self = shared_from_this(), code, why = std::string(reason)] { self->close_now(code, why); });
}

std::string Conn::closed() {
    std::unique_lock lock(mutex);
    cv.wait(lock, [&] { return state == State::closed; });
    return close_reason;
}

Key Conn::remote_key() {
    std::scoped_lock lock(mutex);
    return ref.proved.value_or(Key{});
}

std::string Conn::alpn() {
    std::scoped_lock lock(mutex);
    return selected_alpn;
}

bool Conn::via_relay() {
    std::scoped_lock lock(mutex);
    return remote.relay_index().has_value();
}

} // namespace loa::p2p::quic
