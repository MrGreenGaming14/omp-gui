#include "quic/tls.hpp"

#include <ngtcp2/ngtcp2_crypto_gnutls.h>

#include <cstring>
#include <format>
#include <utility>

namespace loa::p2p::quic {
namespace {

// DER prefixes for ed25519 keys: SubjectPublicKeyInfo (RFC 8410) and PKCS#8 OneAsymmetricKey.
constexpr std::array<std::uint8_t, 12> SPKI_PREFIX{0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
constexpr std::array<std::uint8_t, 16> PKCS8_PREFIX{0x30, 0x2e, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06,
                                                    0x03, 0x2b, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20};
// The cipher and group set rustls+ring offers; raw public keys only, both ways; TLS 1.3 only.
constexpr char PRIORITY[] =
    "%DISABLE_TLS13_COMPAT_MODE:NORMAL:-VERS-ALL:+VERS-TLS1.3:-CIPHER-ALL:+AES-128-GCM:+AES-256-GCM:"
    "+CHACHA20-POLY1305:-GROUP-ALL:+GROUP-X25519:+GROUP-SECP256R1:+GROUP-SECP384R1:"
    "-SIGN-ALL:+SIGN-EDDSA-ED25519:-CTYPE-ALL:+CTYPE-CLI-RAWPK:+CTYPE-SRV-RAWPK";

std::unexpected<NodeError> tls_error(std::string_view what, int rv) {
    return fail(NodeError::Kind::net, std::format("TLS {}: {}", what, gnutls_strerror(rv)));
}

// Exactly one ed25519 SPKI; a dialer also requires the dialed key (iroh `verifier.rs:41-72`,
// `:192-208`). Possession is proven by the TLS 1.3 CertificateVerify.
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
    if (ref->expected && *ref->expected != key) return -1;
    return 0;
}

} // namespace

Result<TlsCredentials> TlsCredentials::make(const Key& seed, const Key& public_key) {
    std::vector<std::uint8_t> spki(SPKI_PREFIX.begin(), SPKI_PREFIX.end());
    spki.insert(spki.end(), public_key.begin(), public_key.end());
    std::vector<std::uint8_t> pkcs8(PKCS8_PREFIX.begin(), PKCS8_PREFIX.end());
    pkcs8.insert(pkcs8.end(), seed.begin(), seed.end());
    gnutls_datum_t spki_d{spki.data(), static_cast<unsigned>(spki.size())};
    gnutls_datum_t key_d{pkcs8.data(), static_cast<unsigned>(pkcs8.size())};
    gnutls_certificate_credentials_t creds = nullptr;
    if (int rv = gnutls_certificate_allocate_credentials(&creds); rv < 0) return tls_error("credentials", rv);
    TlsCredentials out(creds);
    const int rv = gnutls_certificate_set_rawpk_key_mem(creds, &spki_d, &key_d, GNUTLS_X509_FMT_DER, nullptr, 0, nullptr, 0, 0);
    std::fill(pkcs8.begin(), pkcs8.end(), 0);
    if (rv < 0) return tls_error("raw public key", rv);
    gnutls_certificate_set_verify_function(creds, verify_peer);
    return out;
}

TlsCredentials::TlsCredentials(TlsCredentials&& other) noexcept : creds_(std::exchange(other.creds_, nullptr)) {}

TlsCredentials::~TlsCredentials() {
    if (creds_) gnutls_certificate_free_credentials(creds_);
}

Result<gnutls_session_t> TlsCredentials::session(bool server, const std::vector<std::string>& alpns, SessionRef* ref) const {
    gnutls_session_t s = nullptr;
    const unsigned flags = (server ? GNUTLS_SERVER : GNUTLS_CLIENT) | GNUTLS_ENABLE_RAWPK | GNUTLS_NO_END_OF_EARLY_DATA;
    if (int rv = gnutls_init(&s, flags); rv < 0) return tls_error("init", rv);
    auto failed = [&](std::string_view what, int rv) {
        gnutls_deinit(s);
        return tls_error(what, rv);
    };
    if ((server ? ngtcp2_crypto_gnutls_configure_server_session(s) : ngtcp2_crypto_gnutls_configure_client_session(s)) != 0)
        return failed("QUIC session", GNUTLS_E_INTERNAL_ERROR);
    if (int rv = gnutls_priority_set_direct(s, PRIORITY, nullptr); rv < 0) return failed("priority", rv);
    if (int rv = gnutls_credentials_set(s, GNUTLS_CRD_CERTIFICATE, creds_); rv < 0) return failed("credentials", rv);
    if (server) gnutls_certificate_server_set_request(s, GNUTLS_CERT_REQUIRE);
    std::vector<gnutls_datum_t> protocols;
    for (const auto& a : alpns)
        protocols.push_back({reinterpret_cast<unsigned char*>(const_cast<char*>(a.data())), static_cast<unsigned>(a.size())});
    if (!protocols.empty())
        if (int rv = gnutls_alpn_set_protocols(s, protocols.data(), static_cast<unsigned>(protocols.size()), GNUTLS_ALPN_MANDATORY);
            rv < 0)
            return failed("ALPN", rv);
    // No SNI: iroh >= 1.0.4 clients send none and servers ignore it (iroh `tls.rs:91-94`).
    gnutls_session_set_ptr(s, ref);
    return s;
}

std::string selected_alpn(gnutls_session_t session) {
    gnutls_datum_t proto{};
    if (gnutls_alpn_get_selected_protocol(session, &proto) != 0) return {};
    return {reinterpret_cast<const char*>(proto.data), proto.size};
}

} // namespace loa::p2p::quic
