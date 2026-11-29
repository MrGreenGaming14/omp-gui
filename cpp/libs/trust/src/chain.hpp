#pragma once

// Token internals shared by `token.cpp` and the grant store.

#include <memory>
#include <optional>

#include "loa/biscuit_ffi/loa_biscuit.h"
#include "loa/runtime/json.hpp"
#include "loa/trust/token.hpp"

namespace loa::trust {

struct BiscuitFree {
    void operator()(LoaBscBiscuit* p) const noexcept { loa_bsc_biscuit_free(p); }
};

// A token whose signatures verified against its root and whose holder chain is intact.
struct Chain {
    std::unique_ptr<LoaBscBiscuit, BiscuitFree> biscuit;
    std::vector<Link> links; // never empty

    [[nodiscard]] const Link& last() const { return links.back(); }
    [[nodiscard]] std::int64_t expires_ms() const;
    // `permission_denied` for a bad signature, a broken chain or a forbidden re-share.
    [[nodiscard]] static Result<Chain> parse(std::span<const std::uint8_t> token, const PublicKey& root);
};

// An authority token from `issuer` with every scope's rights, expiring at `expires_ms`.
[[nodiscard]] Result<std::vector<std::uint8_t>> mint(const NodeIdentity& issuer, const GrantId& grant,
                                                     const PublicKey& holder, std::span<const Scope> scopes,
                                                     std::int64_t expires_ms, bool reshare);
// Appends a re-share block signed by `holder`, the chain's last holder; `scopes` narrows the rights.
[[nodiscard]] Result<std::vector<std::uint8_t>> attenuate(const Chain& parent, const NodeIdentity& holder,
                                                          const GrantId& grant, const PublicKey& new_holder,
                                                          std::optional<std::span<const Scope>> scopes,
                                                          std::int64_t expires_ms, bool reshare);

// Whether `key` decompresses to an ed25519 point.
[[nodiscard]] bool is_point(const PublicKey& key);

// The stored JSON of scopes: `[{"resource": {"kind": .., <fields>}, "actions": [..]}]`.
[[nodiscard]] runtime::json::Value scopes_json(std::span<const Scope> scopes);
[[nodiscard]] Result<std::vector<Scope>> scopes_of(const runtime::json::Value& value);

[[nodiscard]] inline std::int64_t saturating_add(std::int64_t a, std::int64_t b) {
    std::int64_t out;
    if (__builtin_add_overflow(a, b, &out)) return b > 0 ? INT64_MAX : INT64_MIN;
    return out;
}

} // namespace loa::trust
