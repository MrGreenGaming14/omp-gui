#pragma once

// One node's grants: those it issued, those it holds, revocations, verification and renewal.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "loa/runtime/db.hpp"
#include "loa/trust/token.hpp"

namespace loa::trust {

// What a new grant gives.
struct GrantSpec {
    std::vector<Scope> scopes;
    std::int64_t ttl_ms = 0;              // lifetime of each token; renewal hands out a new one
    bool reshare = false;                 // whether the holder may re-share a narrower grant
    std::optional<std::int64_t> until_ms; // when the grant ends; none renews until revoked
    friend bool operator==(const GrantSpec&, const GrantSpec&) = default;
};

// How a re-share narrows the grant it is cut from.
struct Narrowing {
    std::optional<std::vector<Scope>> scopes; // none keeps the parent's
    std::int64_t ttl_ms = 0;                  // capped by the parent token's expiry
    bool reshare = false;
    friend bool operator==(const Narrowing&, const Narrowing&) = default;
};

// A token minted for a holder.
struct IssuedGrant {
    GrantId id;
    PublicKey holder;
    std::vector<std::uint8_t> token;
    std::int64_t expires_ms = 0;
    friend bool operator==(const IssuedGrant&, const IssuedGrant&) = default;
};

// A grant this node holds.
struct ReceivedGrant {
    GrantId id;
    PublicKey issuer; // who renews it: the root, or the peer that re-shared it
    PublicKey root;   // the node whose resources it covers and that verifies it
    std::vector<std::uint8_t> token;
    std::int64_t expires_ms = 0;
    bool reshare = false;
    std::optional<std::int64_t> refused_ms; // when the issuer refused to renew it

    [[nodiscard]] Result<std::vector<Scope>> scopes() const { return token_scopes(token, root); }
    friend bool operator==(const ReceivedGrant&, const ReceivedGrant&) = default;
};

// A grant this node issued, as stored.
struct IssuedRecord {
    GrantId id;
    PublicKey holder;
    std::optional<std::vector<Scope>> scopes; // none for a re-share that keeps its parent's
    std::int64_t ttl_ms = 0;
    bool reshare = false;
    std::optional<std::int64_t> until_ms; // root grants only
    std::optional<GrantId> parent;        // the received grant a re-share was cut from
    std::int64_t created_ms = 0;
    std::optional<std::int64_t> revoked_ms;
    friend bool operator==(const IssuedRecord&, const IssuedRecord&) = default;
};

// What happened to one held grant in a renewal round.
struct RenewOutcome {
    enum class Kind { renewed, refused, failed }; // refused: final, not asked again; failed: retried next round
    GrantId grant;
    Kind kind = Kind::failed;
    std::int64_t expires_ms = 0; // renewed only
    std::string reason;
    friend bool operator==(const RenewOutcome&, const RenewOutcome&) = default;
};

// Asks `issuer` for a fresh token of `grant`; `Errc::rejected` means the issuer refused for good.
using FetchRenewal = std::function<Result<std::vector<std::uint8_t>>(const PublicKey& issuer, const GrantId& grant)>;

// Thread-safe: every call takes the store's lock. Issuer-side refusals are `permission_denied`
// (revoked, ended, not the holder, may not re-share) or `not_found` (unknown grant).
class Store {
  public:
    // ":memory:" for a private in-memory store.
    [[nodiscard]] static Result<std::unique_ptr<Store>> open(const std::filesystem::path& path, NodeIdentity identity);

    [[nodiscard]] const NodeIdentity& identity() const noexcept { return identity_; }
    [[nodiscard]] const PublicKey& key() const noexcept { return identity_.public_key(); }

    // ---- issuer side ----
    // Creates a grant for `holder` and mints its first token.
    [[nodiscard]] Result<IssuedGrant> issue(const PublicKey& holder, GrantSpec spec, std::int64_t now_ms);
    // A fresh token for an active grant this node issued, for its holder only.
    [[nodiscard]] Result<IssuedGrant> renew(const GrantId& id, const PublicKey& requester, std::int64_t now_ms);
    // Moves the end of a root grant and mints a fresh token.
    [[nodiscard]] Result<IssuedGrant> extend(const GrantId& id, std::optional<std::int64_t> until_ms, std::int64_t now_ms);
    // Cuts a narrower grant for `new_holder` from held grant `parent`.
    [[nodiscard]] Result<IssuedGrant> reshare(const GrantId& parent, const PublicKey& new_holder, Narrowing narrowing,
                                              std::int64_t now_ms);
    [[nodiscard]] Result<> revoke(const GrantId& id, std::int64_t now_ms);
    // Every grant this node issued, oldest first.
    [[nodiscard]] Result<std::vector<IssuedRecord>> issued() const;

    // ---- verifier side ----
    // Records a revocation notice, so re-shares of it are denied at once.
    [[nodiscard]] Result<> record_revocation(const GrantId& id, const PublicKey& issuer, std::int64_t revoked_ms);
    // A read failure counts as revoked: an unchecked token must not pass.
    [[nodiscard]] bool is_revoked(const GrantId& grant) const;
    // A token rooted at this node, presented by `requester` with its proof over `challenge`.
    [[nodiscard]] Result<VerifiedGrant> verify(std::span<const std::uint8_t> token, const Proof& proof,
                                               const PublicKey& requester, const Challenge& challenge,
                                               std::int64_t now_ms) const;

    // ---- holder side ----
    // Stores a token held by this node; with `renewal_of`, only a fresher token of that grant from the same issuer.
    [[nodiscard]] Result<ReceivedGrant> receive(const PublicKey& root, std::span<const std::uint8_t> token,
                                                const GrantId* renewal_of = nullptr);
    // Marks a held grant as refused by its issuer: renewal stops trying.
    [[nodiscard]] Result<> mark_refused(const GrantId& id, std::int64_t now_ms);
    [[nodiscard]] Result<std::optional<ReceivedGrant>> received(const GrantId& id) const;
    // Every held grant, soonest expiry first.
    [[nodiscard]] Result<std::vector<ReceivedGrant>> received_all() const;
    // When the next held grant falls within `margin_ms` of expiring; none when nothing renews.
    [[nodiscard]] std::optional<std::int64_t> next_renewal(std::int64_t margin_ms) const;
    // Renews every held grant due at `now_ms`.
    [[nodiscard]] Result<std::vector<RenewOutcome>> renew_due(const FetchRenewal& fetch, std::int64_t now_ms,
                                                              std::int64_t margin_ms);

  private:
    Store(runtime::Db db, NodeIdentity identity) : db_(std::move(db)), identity_(std::move(identity)) {}
    Result<IssuedGrant> reshare_token(const GrantId& parent, GrantId id, const PublicKey& new_holder,
                                      const Narrowing& narrowing, std::int64_t now_ms) const;

    mutable std::recursive_mutex mutex_;
    mutable runtime::Db db_;
    NodeIdentity identity_;
};

} // namespace loa::trust
