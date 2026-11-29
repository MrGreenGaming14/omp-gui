#pragma once

// Token internals shared by the verifier and the grant store. Internals throw `TrustError`
// (or `biscuit_ffi::Error`); public calls `guard` them into a `Result`.

#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "loa/biscuit_ffi/biscuit.hpp"
#include "loa/trust/token.hpp"

namespace loa::trust::detail {

using K = TrustError::Kind;

[[noreturn]] inline void fail(K kind, std::string message = {}) { throw TrustError(kind, std::move(message)); }

template <class T>
T must(Result<T> r) {
    if (!r) throw std::move(r.error());
    return std::move(*r);
}
inline void must(Result<void> r) {
    if (!r) throw std::move(r.error());
}

template <class F>
auto guard(F&& f) -> Result<std::invoke_result_t<F>> {
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<F>>) {
            f();
            return {};
        } else {
            return f();
        }
    } catch (TrustError& e) {
        return std::unexpected(std::move(e));
    } catch (const biscuit_ffi::Error& e) {
        return std::unexpected(TrustError(K::biscuit, e.message));
    }
}

// A token parsed and its chain checked, without a holder proof yet.
struct Chain {
    biscuit_ffi::Biscuit biscuit;
    std::vector<Link> links;

    // `parse` never builds a chain without the authority link.
    [[nodiscard]] const Link& last() const { return links.back(); }
    [[nodiscard]] std::int64_t expires_ms() const;

    // Verifies the signatures against `root` and walks the holder chain.
    [[nodiscard]] static std::expected<Chain, Denied> parse(std::span<const std::uint8_t> token, const PublicKey& root);
};

[[nodiscard]] std::vector<std::uint8_t> mint(const NodeIdentity& issuer, const GrantId& grant, const PublicKey& holder,
                                             std::span<const Scope> scopes, std::int64_t expires_ms, bool reshare);

// Appends a re-share block signed by `holder`, the chain's current last holder.
[[nodiscard]] std::vector<std::uint8_t> attenuate(const Chain& parent, const NodeIdentity& holder, const GrantId& grant,
                                                  const PublicKey& new_holder, std::optional<std::span<const Scope>> scopes,
                                                  std::int64_t expires_ms, bool reshare);

[[nodiscard]] inline std::int64_t saturating_add(std::int64_t a, std::int64_t b) {
    std::int64_t out;
    if (__builtin_add_overflow(a, b, &out)) return b > 0 ? INT64_MAX : INT64_MIN;
    return out;
}

[[nodiscard]] inline std::int64_t saturating_sub(std::int64_t a, std::int64_t b) {
    std::int64_t out;
    if (__builtin_sub_overflow(a, b, &out)) return b < 0 ? INT64_MAX : INT64_MIN;
    return out;
}

} // namespace loa::trust::detail
