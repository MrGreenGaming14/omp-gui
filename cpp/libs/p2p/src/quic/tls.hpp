#pragma once

#include <gnutls/gnutls.h>
#include <ngtcp2/ngtcp2_crypto.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "loa/p2p/error.hpp"

namespace loa::p2p::quic {

using Key = std::array<std::uint8_t, 32>;

struct SessionRef {
    ngtcp2_crypto_conn_ref ref{};
    // The dialer's expectation: the server key must equal it byte for byte.
    std::optional<Key> expected;
    std::optional<Key> proved;
};

// The endpoint's raw-public-key credentials, shared by its sessions.
class TlsCredentials {
  public:
    static Result<TlsCredentials> make(const Key& seed, const Key& public_key);
    TlsCredentials(TlsCredentials&& other) noexcept;
    TlsCredentials& operator=(TlsCredentials&&) = delete;
    TlsCredentials(const TlsCredentials&) = delete;
    ~TlsCredentials();

    // A session configured for ngtcp2; `alpns` are the labels offered (a client offers one).
    Result<gnutls_session_t> session(bool server, const std::vector<std::string>& alpns, SessionRef* ref) const;

  private:
    explicit TlsCredentials(gnutls_certificate_credentials_t c) : creds_(c) {}
    gnutls_certificate_credentials_t creds_ = nullptr;
};

// The label the handshake selected, empty when none.
[[nodiscard]] std::string selected_alpn(gnutls_session_t session);

} // namespace loa::p2p::quic
