// QUIC spike: an iroh-1.5-compatible direct-path peer on ngtcp2 + GnuTLS (RFC 7250 raw public keys).
//
//   quic-spike-cpp listen <port> <seed-hex>                              accept one connection, echo one bi-stream
//   quic-spike-cpp dial <port> <seed-hex> <peer-id-hex> <ip:port> <msg>  dial, send msg (FIN), print echo
//
// Env: SSLKEYLOGFILE (GnuTLS writes it natively), NGTCP2_LOG=1 (ngtcp2 debug log), QLOG=<file>.
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_gnutls.h>

#include <gnutls/crypto.h>
#include <gnutls/gnutls.h>

#include <openssl/evp.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace {

constexpr char kAlpn[] = "omp/control/1";
// DER prefixes for ed25519 keys: SubjectPublicKeyInfo (RFC 8410) and PKCS#8 OneAsymmetricKey.
constexpr std::array<uint8_t, 12> kSpkiPrefix{0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
constexpr std::array<uint8_t, 16> kPkcs8Prefix{0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06,
                                               0x03, 0x2b, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20};
// Same cipher/group set rustls+ring offers; RPK only, both directions; TLS 1.3 only.
constexpr char kPriority[] =
    "%DISABLE_TLS13_COMPAT_MODE:NORMAL:-VERS-ALL:+VERS-TLS1.3:-CIPHER-ALL:+AES-128-GCM:+AES-256-GCM:"
    "+CHACHA20-POLY1305:-GROUP-ALL:+GROUP-X25519:+GROUP-SECP256R1:+GROUP-SECP384R1:"
    "-SIGN-ALL:+SIGN-EDDSA-ED25519:-CTYPE-ALL:+CTYPE-CLI-RAWPK:+CTYPE-SRV-RAWPK";

[[noreturn]] void die(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(stderr, fmt, ap);
  va_end(ap);
  std::fputc('\n', stderr);
  std::exit(1);
}

uint64_t now_ns() {
  timespec tp{};
  clock_gettime(CLOCK_MONOTONIC, &tp);
  return uint64_t(tp.tv_sec) * NGTCP2_SECONDS + uint64_t(tp.tv_nsec);
}

std::vector<uint8_t> unhex(const std::string& s) {
  std::vector<uint8_t> out;
  for (size_t i = 0; i + 1 < s.size(); i += 2) out.push_back(uint8_t(std::stoul(s.substr(i, 2), nullptr, 16)));
  return out;
}

std::string hex(const uint8_t* p, size_t n) {
  std::string s;
  char b[3];
  for (size_t i = 0; i < n; ++i) {
    std::snprintf(b, sizeof b, "%02x", p[i]);
    s += b;
  }
  return s;
}

sockaddr_in parse_addr(const std::string& s) {
  auto colon = s.rfind(':');
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(uint16_t(std::stoi(s.substr(colon + 1))));
  if (inet_pton(AF_INET, s.substr(0, colon).c_str(), &a.sin_addr) != 1) die("bad address %s", s.c_str());
  return a;
}

// iroh `SecretKey::from_bytes(seed)` is ed25519-dalek `SigningKey::from_bytes`: the RFC 8032 seed.
std::array<uint8_t, 32> public_from_seed(const std::array<uint8_t, 32>& seed) {
  EVP_PKEY* k = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
  std::array<uint8_t, 32> pub{};
  size_t len = pub.size();
  if (!k || EVP_PKEY_get_raw_public_key(k, pub.data(), &len) != 1) die("ed25519 derive failed");
  EVP_PKEY_free(k);
  return pub;
}

struct Peer {
  ngtcp2_crypto_conn_ref ref{};
  bool server = false;
  int fd = -1;
  sockaddr_in local{}, remote{};
  gnutls_certificate_credentials_t cred{};
  gnutls_session_t tls{};
  ngtcp2_conn* conn = nullptr;
  std::array<uint8_t, 32> expected_peer{};  // client: dialled node id
  bool expect_peer = false;
  std::array<uint8_t, 32> peer_id{};

  int64_t stream = -1;
  std::string out;  // pending stream payload
  size_t out_off = 0;
  bool out_fin = false;
  std::string in;
  bool in_fin = false;
  bool done = false;
  FILE* qlog = nullptr;
};

ngtcp2_conn* get_conn(ngtcp2_crypto_conn_ref* ref) { return static_cast<Peer*>(ref->user_data)->conn; }

// Raw-public-key check: exactly one ed25519 SPKI; for the dialler it must be the dialled node id.
int verify_peer(gnutls_session_t s) {
  auto* p = static_cast<Peer*>(static_cast<ngtcp2_crypto_conn_ref*>(gnutls_session_get_ptr(s))->user_data);
  if (gnutls_certificate_type_get2(s, GNUTLS_CTYPE_PEERS) != GNUTLS_CRT_RAWPK) {
    std::fprintf(stderr, "peer did not send a raw public key\n");
    return -1;
  }
  unsigned n = 0;
  const gnutls_datum_t* certs = gnutls_certificate_get_peers(s, &n);
  if (n != 1 || certs[0].size != 44 || std::memcmp(certs[0].data, kSpkiPrefix.data(), 12) != 0) {
    std::fprintf(stderr, "peer key is not a single ed25519 SPKI\n");
    return -1;
  }
  std::memcpy(p->peer_id.data(), certs[0].data + 12, 32);
  if (p->expect_peer && p->peer_id != p->expected_peer) {
    std::fprintf(stderr, "peer id mismatch: got %s\n", hex(p->peer_id.data(), 32).c_str());
    return -1;
  }
  return 0;
}

void setup_tls(Peer& p, const std::array<uint8_t, 32>& seed, const std::array<uint8_t, 32>& pub) {
  std::vector<uint8_t> spki(kSpkiPrefix.begin(), kSpkiPrefix.end());
  spki.insert(spki.end(), pub.begin(), pub.end());
  std::vector<uint8_t> pkcs8(kPkcs8Prefix.begin(), kPkcs8Prefix.end());
  pkcs8.insert(pkcs8.end(), seed.begin(), seed.end());
  gnutls_datum_t spki_d{spki.data(), unsigned(spki.size())}, key_d{pkcs8.data(), unsigned(pkcs8.size())};

  int rv = gnutls_certificate_allocate_credentials(&p.cred);
  if (rv == 0) rv = gnutls_certificate_set_rawpk_key_mem(p.cred, &spki_d, &key_d, GNUTLS_X509_FMT_DER, nullptr, 0, nullptr, 0, 0);
  if (rv < 0) die("rawpk credentials: %s", gnutls_strerror(rv));
  gnutls_certificate_set_verify_function(p.cred, verify_peer);

  unsigned flags = (p.server ? GNUTLS_SERVER : GNUTLS_CLIENT) | GNUTLS_ENABLE_RAWPK | GNUTLS_NO_END_OF_EARLY_DATA;
  if ((rv = gnutls_init(&p.tls, flags)) != 0) die("gnutls_init: %s", gnutls_strerror(rv));
  rv = p.server ? ngtcp2_crypto_gnutls_configure_server_session(p.tls) : ngtcp2_crypto_gnutls_configure_client_session(p.tls);
  if (rv != 0) die("ngtcp2_crypto_gnutls_configure_*_session failed");
  const char* err = nullptr;
  if ((rv = gnutls_priority_set_direct(p.tls, kPriority, &err)) != 0) die("priority at '%s': %s", err, gnutls_strerror(rv));
  if ((rv = gnutls_credentials_set(p.tls, GNUTLS_CRD_CERTIFICATE, p.cred)) != 0) die("credentials_set: %s", gnutls_strerror(rv));
  if (p.server) gnutls_certificate_server_set_request(p.tls, GNUTLS_CERT_REQUIRE);
  gnutls_datum_t alpn{(unsigned char*)kAlpn, unsigned(sizeof kAlpn - 1)};
  gnutls_alpn_set_protocols(p.tls, &alpn, 1, GNUTLS_ALPN_MANDATORY);
  // No SNI: iroh >= 1.0.4 clients don't send one and servers ignore it (iroh tls.rs:91-94).
  p.ref.get_conn = get_conn;
  p.ref.user_data = &p;
  gnutls_session_set_ptr(p.tls, &p.ref);
}

void rand_cb(uint8_t* dest, size_t len, const ngtcp2_rand_ctx*) { gnutls_rnd(GNUTLS_RND_RANDOM, dest, len); }

int new_cid_cb(ngtcp2_conn*, ngtcp2_cid* cid, ngtcp2_stateless_reset_token* token, size_t cidlen, void*) {
  gnutls_rnd(GNUTLS_RND_RANDOM, cid->data, cidlen);
  cid->datalen = cidlen;
  gnutls_rnd(GNUTLS_RND_RANDOM, token->data, sizeof token->data);
  return 0;
}

int handshake_completed(ngtcp2_conn* conn, void* ud) {
  auto* p = static_cast<Peer*>(ud);
  gnutls_datum_t proto{};
  gnutls_alpn_get_selected_protocol(p->tls, &proto);
  std::printf("handshake ok: peer=%s alpn=%.*s\n", hex(p->peer_id.data(), 32).c_str(), int(proto.size), proto.data);
  std::fflush(stdout);
  if (!p->server) {
    if (int rv = ngtcp2_conn_open_bidi_stream(conn, &p->stream, nullptr); rv != 0) die("open_bidi: %s", ngtcp2_strerror(rv));
    p->out_fin = true;
  }
  return 0;
}

int recv_stream_data(ngtcp2_conn* conn, uint32_t flags, int64_t id, uint64_t, const uint8_t* data, size_t len, void* ud,
                     void*) {
  auto* p = static_cast<Peer*>(ud);
  p->stream = id;
  p->in.append(reinterpret_cast<const char*>(data), len);
  ngtcp2_conn_extend_max_stream_offset(conn, id, len);
  ngtcp2_conn_extend_max_offset(conn, len);
  if (flags & NGTCP2_STREAM_DATA_FLAG_FIN) {
    p->in_fin = true;
    if (p->server) {
      std::printf("recv \"%s\"\n", p->in.c_str());
      p->out = p->in;
      p->out_fin = true;
    } else {
      std::printf("echo \"%s\"\n", p->in.c_str());
      p->done = true;
    }
    std::fflush(stdout);
  }
  return 0;
}

void qlog_write(void* ud, uint32_t, const void* data, size_t len) {
  auto* p = static_cast<Peer*>(ud);
  if (p->qlog) std::fwrite(data, 1, len, p->qlog);
}

void log_printf(void*, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(stderr, fmt, ap);
  va_end(ap);
  std::fputc('\n', stderr);
}

ngtcp2_callbacks callbacks(bool server) {
  ngtcp2_callbacks cb{};
  if (server)
    cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
  else {
    cb.client_initial = ngtcp2_crypto_client_initial_cb;
    cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
  }
  cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
  cb.encrypt = ngtcp2_crypto_encrypt_cb;
  cb.decrypt = ngtcp2_crypto_decrypt_cb;
  cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
  cb.rand = rand_cb;
  cb.update_key = ngtcp2_crypto_update_key_cb;
  cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
  cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
  cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
  cb.get_new_connection_id2 = new_cid_cb;
  cb.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
  cb.handshake_completed = handshake_completed;
  cb.recv_stream_data = recv_stream_data;
  return cb;
}

void settings_params(Peer& p, ngtcp2_settings& s, ngtcp2_transport_params& tp) {
  ngtcp2_settings_default(&s);
  s.initial_ts = now_ns();
  if (std::getenv("NGTCP2_LOG")) s.log_printf = log_printf;
  if (const char* q = std::getenv("QLOG")) {
    p.qlog = std::fopen(q, "w");
    s.qlog_write = qlog_write;
  }
  ngtcp2_transport_params_default(&tp);
  tp.initial_max_streams_bidi = 100;
  tp.initial_max_streams_uni = 100;
  tp.initial_max_stream_data_bidi_local = 256 * 1024;
  tp.initial_max_stream_data_bidi_remote = 256 * 1024;
  tp.initial_max_stream_data_uni = 256 * 1024;
  tp.initial_max_data = 1024 * 1024;
  tp.max_idle_timeout = 30 * NGTCP2_SECONDS;
}

ngtcp2_path make_path(Peer& p) {
  return ngtcp2_path{{reinterpret_cast<sockaddr*>(&p.local), sizeof p.local},
                     {reinterpret_cast<sockaddr*>(&p.remote), sizeof p.remote},
                     nullptr};
}

void send_buf(Peer& p, const uint8_t* buf, size_t n) {
  if (sendto(p.fd, buf, n, 0, reinterpret_cast<sockaddr*>(&p.remote), sizeof p.remote) < 0)
    std::fprintf(stderr, "sendto: %s\n", std::strerror(errno));
}

void report_close(Peer& p, const char* why) {
  const ngtcp2_ccerr* e = ngtcp2_conn_get_ccerr(p.conn);
  std::printf("%s: type=%d error_code=0x%llx frame=0x%llx reason=\"%.*s\" tls_alert=%u\n", why, int(e->type),
              (unsigned long long)e->error_code, (unsigned long long)e->frame_type, int(e->reasonlen), e->reason,
              unsigned(ngtcp2_conn_get_tls_alert2(p.conn)));
  std::fflush(stdout);
}

void close_conn(Peer& p, ngtcp2_ccerr& err) {
  uint8_t buf[1500];
  ngtcp2_path_storage ps;
  ngtcp2_path_storage_zero(&ps);
  ngtcp2_pkt_info pi{};
  auto n = ngtcp2_conn_write_connection_close(p.conn, &ps.path, &pi, buf, sizeof buf, &err, now_ns());
  if (n > 0) send_buf(p, buf, size_t(n));
}

bool flush(Peer& p) {
  uint8_t buf[1452];
  ngtcp2_path_storage ps;
  ngtcp2_path_storage_zero(&ps);
  ngtcp2_pkt_info pi{};
  for (;;) {
    ngtcp2_vec v{};
    size_t vcnt = 0;
    int64_t sid = -1;
    uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
    if (p.stream >= 0 && p.out_fin && p.out_off <= p.out.size()) {
      sid = p.stream;
      v.base = reinterpret_cast<uint8_t*>(p.out.data()) + p.out_off;
      v.len = p.out.size() - p.out_off;
      vcnt = 1;
      flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
    }
    ngtcp2_ssize wlen = -1;
    auto n = ngtcp2_conn_writev_stream(p.conn, &ps.path, &pi, buf, sizeof buf, &wlen, flags, sid, &v, vcnt, now_ns());
    if (wlen >= 0 && sid >= 0) {
      p.out_off += size_t(wlen);
      if (p.out_off == p.out.size()) p.out_off = p.out.size() + 1;  // FIN sent
    }
    if (n == NGTCP2_ERR_WRITE_MORE) continue;
    if (n < 0) {
      std::fprintf(stderr, "writev_stream: %s\n", ngtcp2_strerror(int(n)));
      return false;
    }
    if (n == 0) return true;
    send_buf(p, buf, size_t(n));
  }
}

int run(Peer& p) {
  std::vector<uint8_t> buf(65536);
  for (;;) {
    if (!flush(p)) return 1;
    if (p.done) {
      ngtcp2_ccerr err;
      ngtcp2_ccerr_default(&err);
      ngtcp2_ccerr_set_application_error(&err, 0, reinterpret_cast<const uint8_t*>("done"), 4);
      close_conn(p, err);
      return 0;
    }
    auto expiry = ngtcp2_conn_get_expiry2(p.conn), now = now_ns();
    int timeout_ms = expiry <= now ? 0 : int(std::min<uint64_t>((expiry - now) / NGTCP2_MILLISECONDS + 1, 1000));
    pollfd pfd{p.fd, POLLIN, 0};
    if (poll(&pfd, 1, timeout_ms) > 0) {
      sockaddr_in from{};
      socklen_t fl = sizeof from;
      auto n = recvfrom(p.fd, buf.data(), buf.size(), 0, reinterpret_cast<sockaddr*>(&from), &fl);
      if (n <= 0) continue;
      p.remote = from;
      ngtcp2_path path = make_path(p);
      ngtcp2_pkt_info pi{};
      int rv = ngtcp2_conn_read_pkt(p.conn, &path, &pi, buf.data(), size_t(n), now_ns());
      if (rv == NGTCP2_ERR_DRAINING || rv == NGTCP2_ERR_CLOSING) {
        report_close(p, "peer closed");
        return p.in_fin ? 0 : 1;
      }
      if (rv != 0) {
        std::printf("read_pkt: %s\n", ngtcp2_strerror(rv));
        report_close(p, "local error");
        ngtcp2_ccerr err;
        ngtcp2_ccerr_default(&err);
        if (rv == NGTCP2_ERR_CRYPTO)
          ngtcp2_ccerr_set_tls_alert(&err, ngtcp2_conn_get_tls_alert2(p.conn), nullptr, 0);
        else
          ngtcp2_ccerr_set_liberr(&err, rv, nullptr, 0);
        close_conn(p, err);
        return 1;
      }
    }
    if (ngtcp2_conn_get_expiry2(p.conn) <= now_ns()) {
      int rv = ngtcp2_conn_handle_expiry(p.conn, now_ns());
      if (rv != 0) {
        std::printf("expiry: %s\n", ngtcp2_strerror(rv));
        return 1;
      }
    }
  }
}

int bind_udp(Peer& p, uint16_t port) {
  p.fd = socket(AF_INET, SOCK_DGRAM, 0);
  p.local.sin_family = AF_INET;
  p.local.sin_port = htons(port);
  inet_pton(AF_INET, "127.0.0.1", &p.local.sin_addr);
  if (bind(p.fd, reinterpret_cast<sockaddr*>(&p.local), sizeof p.local) != 0) die("bind: %s", std::strerror(errno));
  socklen_t l = sizeof p.local;
  getsockname(p.fd, reinterpret_cast<sockaddr*>(&p.local), &l);
  return p.fd;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) die("usage: listen <port> <seed> | dial <port> <seed> <peer-id> <ip:port> <msg>");
  std::string mode = argv[1];
  auto sv = unhex(argv[3]);
  if (sv.size() != 32) die("seed must be 32 bytes hex");
  std::array<uint8_t, 32> seed{};
  std::memcpy(seed.data(), sv.data(), 32);
  auto pub = public_from_seed(seed);
  std::printf("node %s\n", hex(pub.data(), 32).c_str());
  std::fflush(stdout);

  Peer p;
  p.server = mode == "listen";
  bind_udp(p, uint16_t(std::stoi(argv[2])));
  setup_tls(p, seed, pub);
  ngtcp2_settings s;
  ngtcp2_transport_params tp;
  settings_params(p, s, tp);
  auto cb = callbacks(p.server);

  if (!p.server) {
    if (argc < 7) die("dial needs <peer-id> <ip:port> <msg>");
    auto id = unhex(argv[4]);
    if (id.size() != 32) die("peer id must be 32 bytes hex");
    std::memcpy(p.expected_peer.data(), id.data(), 32);
    p.expect_peer = true;
    p.remote = parse_addr(argv[5]);
    p.out = argv[6];
    ngtcp2_cid dcid{}, scid{};
    dcid.datalen = 16;
    gnutls_rnd(GNUTLS_RND_RANDOM, dcid.data, dcid.datalen);
    scid.datalen = 8;
    gnutls_rnd(GNUTLS_RND_RANDOM, scid.data, scid.datalen);
    ngtcp2_path path = make_path(p);
    int rv = ngtcp2_conn_client_new(&p.conn, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1, &cb, &s, &tp, nullptr, &p);
    if (rv != 0) die("client_new: %s", ngtcp2_strerror(rv));
    ngtcp2_conn_set_tls_native_handle(p.conn, p.tls);
    return run(p);
  }

  // Server: wait for the first Initial, then create the connection from its header.
  std::vector<uint8_t> buf(65536);
  for (;;) {
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    auto n = recvfrom(p.fd, buf.data(), buf.size(), 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (n <= 0) continue;
    ngtcp2_pkt_hd hd{};
    if (ngtcp2_accept(&hd, buf.data(), size_t(n)) != 0) continue;
    p.remote = from;
    ngtcp2_cid scid{};
    scid.datalen = 8;
    gnutls_rnd(GNUTLS_RND_RANDOM, scid.data, scid.datalen);
    tp.original_dcid = hd.dcid;
    tp.original_dcid_present = 1;
    gnutls_rnd(GNUTLS_RND_RANDOM, tp.stateless_reset_token, sizeof tp.stateless_reset_token);
    tp.stateless_reset_token_present = 1;
    ngtcp2_path path = make_path(p);
    int rv = ngtcp2_conn_server_new(&p.conn, &hd.scid, &scid, &path, hd.version, &cb, &s, &tp, nullptr, &p);
    if (rv != 0) die("server_new: %s", ngtcp2_strerror(rv));
    ngtcp2_conn_set_tls_native_handle(p.conn, p.tls);
    ngtcp2_pkt_info pi{};
    rv = ngtcp2_conn_read_pkt(p.conn, &path, &pi, buf.data(), size_t(n), now_ns());
    if (rv != 0) die("first read_pkt: %s", ngtcp2_strerror(rv));
    break;
  }
  return run(p);
}
