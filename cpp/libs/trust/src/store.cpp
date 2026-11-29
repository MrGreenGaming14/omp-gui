#include "loa/trust/store.hpp"

#include <algorithm>
#include <format>

#include "chain.hpp"
#include "loa/runtime/json.hpp"

namespace loa::trust {
namespace json = loa::runtime::json;
using runtime::Row;

namespace {

constexpr std::string_view SCHEMA[] = {R"(
CREATE TABLE IF NOT EXISTS grants_issued (id TEXT PRIMARY KEY, holder TEXT NOT NULL, spec TEXT NOT NULL, parent TEXT,
    created_ms INTEGER NOT NULL, revoked_ms INTEGER);
CREATE TABLE IF NOT EXISTS grants_received (id TEXT PRIMARY KEY, issuer TEXT NOT NULL, root TEXT NOT NULL, token BLOB NOT NULL,
    expires_ms INTEGER NOT NULL, reshare INTEGER NOT NULL, refused_ms INTEGER);
CREATE TABLE IF NOT EXISTS grants_revocations (id TEXT PRIMARY KEY, issuer TEXT NOT NULL, revoked_ms INTEGER NOT NULL);
)"};

constexpr std::string_view ISSUED = "SELECT id, holder, spec, parent, created_ms, revoked_ms FROM grants_issued";
constexpr std::string_view RECEIVED = "SELECT id, issuer, root, token, expires_ms, reshare, refused_ms FROM grants_received";

// ---- the `grants_issued.spec` JSON; parsing throws `Error` ----

[[noreturn]] void bad(std::string what) { throw Error(Errc::corrupt, "grant definition: " + what); }

// A stored definition, from the record's grant fields.
std::string definition_json(const IssuedRecord& r) {
    json::Object out{{"kind", r.parent ? "reshare" : "root"},
                     {"scopes", r.scopes ? scopes_json(*r.scopes) : json::Value()},
                     {"ttl_ms", r.ttl_ms},
                     {"reshare", r.reshare}};
    if (!r.parent) out.emplace_back("until_ms", r.until_ms ? json::Value(*r.until_ms) : json::Value());
    return json::dump(out);
}

PublicKey key_of(const std::string& hex) {
    auto key = PublicKey::from_hex(hex);
    if (!key) bad("stored key " + hex + " is not hex");
    return *key;
}

IssuedRecord issued_of(const Row& r) {
    IssuedRecord record{GrantId{r.text(0)}, key_of(r.text(1))};
    auto value = json::parse(r.text(2));
    if (!value || !value->is_object()) bad("not an object for " + record.id.value);
    const auto *kind = value->find("kind"), *ttl = value->find("ttl_ms"), *reshare = value->find("reshare"), *until = value->find("until_ms");
    if (!kind || !ttl || !ttl->as_i64() || !reshare || !reshare->as_bool()) bad("malformed for " + record.id.value);
    if (const auto* scopes = value->find("scopes"); scopes && !scopes->is_null()) {
        auto parsed = scopes_of(*scopes);
        if (!parsed) throw parsed.error();
        record.scopes = std::move(*parsed);
    }
    record.ttl_ms = *ttl->as_i64();
    record.reshare = *reshare->as_bool();
    if (until && until->as_i64()) record.until_ms = *until->as_i64();
    if (auto p = r.opt_text(3)) record.parent = GrantId{std::move(*p)};
    record.created_ms = r.integer(4);
    record.revoked_ms = r.opt_integer(5);
    const bool root = kind->as_string() && *kind->as_string() == "root";
    if (root == record.parent.has_value() || (root && !record.scopes)) bad("inconsistent for " + record.id.value);
    return record;
}

ReceivedGrant received_of(const Row& r) {
    return ReceivedGrant{GrantId{r.text(0)}, key_of(r.text(1)), key_of(r.text(2)), r.blob(3), r.integer(4),
                         r.integer(5) != 0, r.opt_integer(6)};
}

// Runs `f`, turning a thrown `Error` back into a result.
template <class F>
auto guard(F&& f) -> Result<typename std::invoke_result_t<F>::value_type> {
    try {
        return f();
    } catch (const Error& e) {
        return std::unexpected(e);
    }
}

template <class T, class Parse>
Result<std::vector<T>> rows(runtime::Db& db, std::string_view sql, std::initializer_list<runtime::Value> binds, Parse parse) {
    std::vector<T> out;
    auto ok = guard([&]() -> Result<> {
        return db.query(sql, binds, [&](const Row& r) { out.push_back(parse(r)); });
    });
    if (!ok) return std::unexpected(ok.error());
    return out;
}

std::unexpected<Error> denied(std::string what, const GrantId& id) {
    return fail(Errc::permission_denied, std::format("grant {} {}", id.value, what));
}

} // namespace

Result<std::unique_ptr<Store>> Store::open(const std::filesystem::path& path, NodeIdentity identity) {
    auto db = runtime::Db::open(path);
    if (!db) return std::unexpected(db.error());
    if (auto ok = db->migrate(SCHEMA); !ok) return std::unexpected(ok.error());
    return std::unique_ptr<Store>(new Store(std::move(*db), std::move(identity)));
}

Result<IssuedGrant> Store::issue(const PublicKey& holder, GrantSpec spec, std::int64_t now_ms) {
    if (spec.scopes.empty()) return fail(Errc::invalid_argument, "a grant needs at least one scope");
    if (spec.ttl_ms <= 0) return fail(Errc::invalid_argument, std::format("token lifetime {} is not positive", spec.ttl_ms));
    for (const auto& scope : spec.scopes)
        if (auto ok = scope.validate(); !ok) return std::unexpected(ok.error());
    const IssuedRecord record{GrantId::random(), holder, spec.scopes, spec.ttl_ms, spec.reshare, spec.until_ms};
    if (spec.until_ms && *spec.until_ms <= now_ms) return denied("has ended", record.id);
    const auto expires_ms = std::min(saturating_add(now_ms, spec.ttl_ms), spec.until_ms.value_or(INT64_MAX));
    auto token = mint(identity_, record.id, holder, spec.scopes, expires_ms, spec.reshare);
    if (!token) return std::unexpected(token.error());
    const auto holder_hex = holder.to_string(), definition = definition_json(record);
    std::scoped_lock lock(mutex_);
    auto ok = db_.exec("INSERT INTO grants_issued (id, holder, spec, parent, created_ms) VALUES (?1, ?2, ?3, NULL, ?4)",
                       {record.id.value, holder_hex, definition, now_ms});
    if (!ok) return std::unexpected(ok.error());
    return IssuedGrant{record.id, holder, std::move(*token), expires_ms};
}

Result<IssuedGrant> Store::renew(const GrantId& id, const PublicKey& requester, std::int64_t now_ms) {
    std::scoped_lock lock(mutex_);
    auto found = rows<IssuedRecord>(db_, std::string(ISSUED) + " WHERE id = ?1", {id.value}, issued_of);
    if (!found) return std::unexpected(found.error());
    if (found->empty()) return fail(Errc::not_found, "grant " + id.value + " is unknown");
    const auto& r = found->front();
    if (r.revoked_ms) return denied("is revoked", id);
    if (r.holder != requester) return denied("is not held by the requester", id);
    if (r.parent) return reshare_token(*r.parent, id, r.holder, Narrowing{r.scopes, r.ttl_ms, r.reshare}, now_ms);
    if (r.until_ms && *r.until_ms <= now_ms) return denied("has ended", id);
    const auto expires_ms = std::min(saturating_add(now_ms, r.ttl_ms), r.until_ms.value_or(INT64_MAX));
    auto token = mint(identity_, id, r.holder, *r.scopes, expires_ms, r.reshare);
    if (!token) return std::unexpected(token.error());
    return IssuedGrant{id, r.holder, std::move(*token), expires_ms};
}

Result<IssuedGrant> Store::extend(const GrantId& id, std::optional<std::int64_t> until_ms, std::int64_t now_ms) {
    std::scoped_lock lock(mutex_);
    auto found = rows<IssuedRecord>(db_, std::string(ISSUED) + " WHERE id = ?1", {id.value}, issued_of);
    if (!found) return std::unexpected(found.error());
    if (found->empty()) return fail(Errc::not_found, "grant " + id.value + " is unknown");
    auto r = found->front();
    if (r.revoked_ms) return denied("is revoked", id);
    if (r.parent) return fail(Errc::invalid_argument, "only root grants can be extended, " + id.value + " is a re-share");
    r.until_ms = until_ms;
    const auto definition = definition_json(r);
    if (auto ok = db_.exec("UPDATE grants_issued SET spec = ?2 WHERE id = ?1", {id.value, definition}); !ok)
        return std::unexpected(ok.error());
    return renew(id, r.holder, now_ms);
}

Result<IssuedGrant> Store::reshare(const GrantId& parent, const PublicKey& new_holder, Narrowing narrowing,
                                   std::int64_t now_ms) {
    if (narrowing.ttl_ms <= 0)
        return fail(Errc::invalid_argument, std::format("token lifetime {} is not positive", narrowing.ttl_ms));
    if (narrowing.scopes && narrowing.scopes->empty()) return fail(Errc::invalid_argument, "a grant needs at least one scope");
    for (const auto& scope : narrowing.scopes.value_or(std::vector<Scope>{}))
        if (auto ok = scope.validate(); !ok) return std::unexpected(ok.error());
    std::scoped_lock lock(mutex_);
    auto issued = reshare_token(parent, GrantId::random(), new_holder, narrowing, now_ms);
    if (!issued) return issued;
    const IssuedRecord record{issued->id, new_holder, narrowing.scopes, narrowing.ttl_ms, narrowing.reshare, std::nullopt, parent};
    const auto holder_hex = new_holder.to_string(), definition = definition_json(record);
    auto ok = db_.exec("INSERT INTO grants_issued (id, holder, spec, parent, created_ms) VALUES (?1, ?2, ?3, ?4, ?5)",
                       {issued->id.value, holder_hex, definition, parent.value, now_ms});
    if (!ok) return std::unexpected(ok.error());
    return issued;
}

Result<IssuedGrant> Store::reshare_token(const GrantId& parent, GrantId id, const PublicKey& new_holder,
                                         const Narrowing& narrowing, std::int64_t now_ms) const {
    auto found = received(parent);
    if (!found) return std::unexpected(found.error());
    if (!*found) return fail(Errc::not_found, "grant " + parent.value + " is unknown");
    const auto& held = **found;
    if (!held.reshare) return denied("may not be re-shared", parent);
    if (held.expires_ms <= now_ms) return denied("has no current token to re-share from", parent);
    auto chain = Chain::parse(held.token, held.root);
    if (!chain) return fail(Errc::corrupt, "held grant " + parent.value + ": " + chain.error().msg);
    if (chain->last().holder != key()) return denied("is not held by this node", parent);
    const auto expires_ms = std::min(saturating_add(now_ms, narrowing.ttl_ms), chain->expires_ms());
    std::optional<std::span<const Scope>> scopes;
    if (narrowing.scopes) scopes = std::span<const Scope>(*narrowing.scopes);
    auto token = attenuate(*chain, identity_, id, new_holder, scopes, expires_ms, narrowing.reshare);
    if (!token) return std::unexpected(token.error());
    return IssuedGrant{std::move(id), new_holder, std::move(*token), expires_ms};
}

Result<> Store::revoke(const GrantId& id, std::int64_t now_ms) {
    std::scoped_lock lock(mutex_);
    auto changed = db_.exec("UPDATE grants_issued SET revoked_ms = ?2 WHERE id = ?1 AND revoked_ms IS NULL", {id.value, now_ms});
    if (!changed) return std::unexpected(changed.error());
    if (*changed > 0) return record_revocation(id, key(), now_ms);
    bool known = false;
    auto ok = db_.query("SELECT 1 FROM grants_issued WHERE id = ?1", {id.value}, [&](const Row&) { known = true; });
    if (!ok) return ok;
    if (!known) return fail(Errc::not_found, "grant " + id.value + " is unknown");
    return {};
}

Result<std::vector<IssuedRecord>> Store::issued() const {
    std::scoped_lock lock(mutex_);
    return rows<IssuedRecord>(db_, std::string(ISSUED) + " ORDER BY created_ms, id", {}, issued_of);
}

Result<> Store::record_revocation(const GrantId& id, const PublicKey& issuer, std::int64_t revoked_ms) {
    const auto hex = issuer.to_string();
    std::scoped_lock lock(mutex_);
    auto ok = db_.exec("INSERT OR IGNORE INTO grants_revocations (id, issuer, revoked_ms) VALUES (?1, ?2, ?3)",
                       {id.value, hex, revoked_ms});
    if (!ok) return std::unexpected(ok.error());
    return {};
}

bool Store::is_revoked(const GrantId& grant) const {
    std::scoped_lock lock(mutex_);
    bool revoked = false;
    auto ok = db_.query("SELECT 1 FROM grants_revocations WHERE id = ?1", {grant.value}, [&](const Row&) { revoked = true; });
    return revoked || !ok;
}

Result<VerifiedGrant> Store::verify(std::span<const std::uint8_t> token, const Proof& proof, const PublicKey& requester,
                                    const Challenge& challenge, std::int64_t now_ms) const {
    auto chain = Chain::parse(token, key());
    if (!chain) return std::unexpected(chain.error());
    const auto holder = chain->last().holder;
    if (holder != requester)
        return fail(Errc::permission_denied,
                    std::format("the token was issued to {}, not to {}", holder.to_string(), requester.to_string()));
    if (!proof_valid(requester, challenge, token, proof))
        return fail(Errc::permission_denied, "the holder's proof doesn't match the challenge");
    for (const auto& link : chain->links)
        if (is_revoked(link.grant)) return denied("is revoked", link.grant);
    VerifiedGrant grant(std::make_shared<const Chain>(std::move(*chain)));
    if (now_ms >= grant.expires_ms()) return fail(Errc::permission_denied, std::format("the token expired at {}", grant.expires_ms()));
    return grant;
}

Result<ReceivedGrant> Store::receive(const PublicKey& root, std::span<const std::uint8_t> token, const GrantId* renewal_of) {
    auto chain = Chain::parse(token, root);
    if (!chain) return fail(Errc::rejected, "malformed grant token: " + chain.error().msg);
    const auto& last = chain->last();
    if (last.holder != key()) return denied("is not held by this node", last.grant);
    std::scoped_lock lock(mutex_);
    if (renewal_of) {
        if (*renewal_of != last.grant) return fail(Errc::rejected, "renewal returned a different grant");
        auto old = received(*renewal_of);
        if (!old) return std::unexpected(old.error());
        if (!*old) return fail(Errc::not_found, "grant " + renewal_of->value + " is unknown");
        if (chain->expires_ms() <= (*old)->expires_ms || last.issuer != (*old)->issuer)
            return fail(Errc::rejected, "renewal did not extend the original grant");
    }
    ReceivedGrant grant{last.grant, last.issuer, root, {token.begin(), token.end()}, chain->expires_ms(), last.reshare, {}};
    const auto issuer = grant.issuer.to_string(), root_hex = root.to_string();
    auto ok = db_.exec(
        "INSERT INTO grants_received (id, issuer, root, token, expires_ms, reshare, refused_ms) VALUES (?1, ?2, ?3, ?4, ?5, ?6, NULL)"
        " ON CONFLICT(id) DO UPDATE SET token = excluded.token, expires_ms = excluded.expires_ms, reshare = excluded.reshare,"
        " refused_ms = NULL WHERE excluded.issuer = grants_received.issuer AND excluded.root = grants_received.root",
        {grant.id.value, issuer, root_hex, std::span<const std::uint8_t>(grant.token), grant.expires_ms,
         std::int64_t{grant.reshare}});
    if (!ok) return std::unexpected(ok.error());
    return grant;
}

Result<> Store::mark_refused(const GrantId& id, std::int64_t now_ms) {
    std::scoped_lock lock(mutex_);
    auto ok = db_.exec("UPDATE grants_received SET refused_ms = ?2 WHERE id = ?1", {id.value, now_ms});
    if (!ok) return std::unexpected(ok.error());
    return {};
}

Result<std::optional<ReceivedGrant>> Store::received(const GrantId& id) const {
    std::scoped_lock lock(mutex_);
    auto found = rows<ReceivedGrant>(db_, std::string(RECEIVED) + " WHERE id = ?1", {id.value}, received_of);
    if (!found) return std::unexpected(found.error());
    if (found->empty()) return std::optional<ReceivedGrant>();
    return std::optional(std::move(found->front()));
}

Result<std::vector<ReceivedGrant>> Store::received_all() const {
    std::scoped_lock lock(mutex_);
    return rows<ReceivedGrant>(db_, std::string(RECEIVED) + " ORDER BY expires_ms, id", {}, received_of);
}

std::optional<std::int64_t> Store::next_renewal(std::int64_t margin_ms) const {
    auto all = received_all();
    std::optional<std::int64_t> next;
    for (const auto& grant : all.value_or(std::vector<ReceivedGrant>{}))
        if (!grant.refused_ms) next = std::min(next.value_or(INT64_MAX), saturating_add(grant.expires_ms, -margin_ms));
    return next;
}

Result<std::vector<RenewOutcome>> Store::renew_due(const FetchRenewal& fetch, std::int64_t now_ms, std::int64_t margin_ms) {
    auto all = received_all();
    if (!all) return std::unexpected(all.error());
    std::vector<RenewOutcome> outcomes;
    for (const auto& grant : *all) {
        if (grant.refused_ms || saturating_add(grant.expires_ms, -margin_ms) > now_ms) continue;
        auto token = fetch(grant.issuer, grant.id);
        if (token) {
            auto fresh = receive(grant.root, *token, &grant.id);
            if (fresh) outcomes.push_back({grant.id, RenewOutcome::Kind::renewed, fresh->expires_ms, {}});
            else outcomes.push_back({grant.id, RenewOutcome::Kind::failed, 0, fresh.error().msg});
        } else if (token.error().code == Errc::rejected) {
            if (auto marked = mark_refused(grant.id, now_ms); !marked) return std::unexpected(marked.error());
            outcomes.push_back({grant.id, RenewOutcome::Kind::refused, 0, token.error().msg});
        } else {
            outcomes.push_back({grant.id, RenewOutcome::Kind::failed, 0, token.error().msg});
        }
    }
    return outcomes;
}

} // namespace loa::trust
