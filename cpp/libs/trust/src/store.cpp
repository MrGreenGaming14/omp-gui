#include "loa/trust/store.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <format>
#include <mutex>

#include "chain.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/sqlite.hpp"

namespace loa::trust {

namespace json = loa::runtime::json;
namespace sqlite = loa::runtime::sqlite;
using detail::fail;
using detail::guard;
using detail::K;
using detail::must;

const std::string_view GrantStore::SCHEMA = R"(
CREATE TABLE IF NOT EXISTS grants_issued (id TEXT PRIMARY KEY, holder TEXT NOT NULL, spec TEXT NOT NULL, parent TEXT,
    created_ms INTEGER NOT NULL, revoked_ms INTEGER);
CREATE TABLE IF NOT EXISTS grants_received (id TEXT PRIMARY KEY, issuer TEXT NOT NULL, root TEXT NOT NULL, token BLOB NOT NULL,
    expires_ms INTEGER NOT NULL, reshare INTEGER NOT NULL, refused_ms INTEGER);
CREATE TABLE IF NOT EXISTS grants_revocations (id TEXT PRIMARY KEY, issuer TEXT NOT NULL, revoked_ms INTEGER NOT NULL);
)";

namespace {

constexpr std::string_view ISSUED = "SELECT id, holder, spec, parent, created_ms, revoked_ms FROM grants_issued";
constexpr std::string_view RECEIVED =
    "SELECT id, issuer, root, token, expires_ms, reshare, refused_ms FROM grants_received";

const json::Value& field(const json::Value& v, std::string_view name) {
    const auto* f = v.find(name);
    if (!f) fail(K::json, std::format("missing field `{}`", name));
    return *f;
}

// The field's value as `T`, or a `json` error naming `type`.
template <class T>
T typed(const json::Value& f, std::string_view name, std::string_view type) {
    std::optional<T> value;
    if constexpr (std::is_same_v<T, std::string>) {
        if (f.as_string()) value = *f.as_string();
    } else if constexpr (std::is_same_v<T, bool>) {
        if (f.as_bool()) value = *f.as_bool();
    } else if constexpr (std::is_same_v<T, std::uint64_t>) {
        value = f.as_u64();
    } else {
        value = f.as_i64();
    }
    if (!value) fail(K::json, std::format("`{}` is not {}", name, type));
    return *value;
}

std::string text(const json::Value& v, std::string_view name) { return typed<std::string>(field(v, name), name, "a string"); }

json::Value resource_to_json(const Resource& resource) {
    struct Visit {
        json::Object operator()(const resource::Session& r) const { return {{"kind", "session"}, {"id", r.id}}; }
        json::Object operator()(const resource::Prompt& r) const {
            return {{"kind", "prompt"}, {"session", r.session}, {"turn", r.turn.value}};
        }
        json::Object operator()(const resource::Project& r) const { return {{"kind", "project"}, {"id", r.id}}; }
        json::Object operator()(const resource::FutureSessions& r) const {
            return {{"kind", "future_sessions"}, {"after_ms", r.after_ms}};
        }
        json::Object operator()(const resource::Ssh& r) const { return {{"kind", "ssh"}, {"host", r.host}}; }
        json::Object operator()(const resource::Surface& r) const { return {{"kind", "surface"}, {"uri", r.uri}}; }
        json::Object operator()(const resource::Sandbox&) const { return {{"kind", "sandbox"}}; }
        json::Object operator()(const resource::Folder& r) const { return {{"kind", "folder"}, {"path", r.path}}; }
    };
    return std::visit(Visit{}, resource);
}

Resource resource_of(const json::Value& v) {
    if (!v.is_object()) fail(K::json, "resource is not an object");
    const auto kind = text(v, "kind");
    if (kind == "session") return resource::Session{text(v, "id")};
    if (kind == "prompt") {
        auto session = text(v, "session");
        return resource::Prompt{std::move(session), core::NodeId{typed<std::uint64_t>(field(v, "turn"), "turn", "a u64")}};
    }
    if (kind == "project") return resource::Project{text(v, "id")};
    if (kind == "future_sessions") return resource::FutureSessions{typed<std::int64_t>(field(v, "after_ms"), "after_ms", "an i64")};
    if (kind == "ssh") return resource::Ssh{text(v, "host")};
    if (kind == "surface") return resource::Surface{text(v, "uri")};
    if (kind == "sandbox") return resource::Sandbox{};
    if (kind == "folder") return resource::Folder{text(v, "path")};
    fail(K::json, std::format("unknown variant `{}`", kind));
}

Scope scope_of(const json::Value& value) {
    if (!value.is_object()) fail(K::json, "scope is not an object");
    auto resource = resource_of(field(value, "resource"));
    const auto* actions = field(value, "actions").as_array();
    if (!actions) fail(K::json, "`actions` is not an array");
    Scope scope{std::move(resource), {}};
    for (const auto& item : *actions) {
        const auto action = item.as_string() ? parse_action(*item.as_string()) : std::nullopt;
        if (!action) fail(K::json, "unknown action");
        scope.actions.insert(*action);
    }
    return scope;
}

json::Value scopes_to_json(const std::vector<Scope>& scopes) {
    json::Array out;
    for (const auto& scope : scopes) out.push_back(scope_to_json(scope));
    return out;
}

std::vector<Scope> scopes_of(const json::Value& v) {
    const auto* array = v.as_array();
    if (!array) fail(K::json, "`scopes` is not an array");
    std::vector<Scope> out;
    for (const auto& item : *array) out.push_back(scope_of(item));
    return out;
}

Definition definition_of(std::string_view source) {
    auto value = json::parse(source);
    if (!value) fail(K::json, value.error().message());
    if (!value->is_object()) fail(K::json, "definition is not an object");
    const auto kind = text(*value, "kind");
    const auto ttl_ms = typed<std::int64_t>(field(*value, "ttl_ms"), "ttl_ms", "an i64");
    const auto reshare = typed<bool>(field(*value, "reshare"), "reshare", "a bool");
    const auto* scopes = value->find("scopes");
    if (kind == "root") {
        auto list = scopes_of(field(*value, "scopes"));
        std::optional<std::int64_t> until_ms;
        if (const auto* until = value->find("until_ms"); until && !until->is_null())
            until_ms = typed<std::int64_t>(*until, "until_ms", "an i64");
        return GrantSpec{std::move(list), ttl_ms, reshare, until_ms};
    }
    if (kind == "reshare") {
        std::optional<std::vector<Scope>> list;
        if (scopes && !scopes->is_null()) list = scopes_of(*scopes);
        return Narrowing{std::move(list), ttl_ms, reshare};
    }
    fail(K::json, std::format("unknown variant `{}`", kind));
}

TrustError sql_error(sqlite3* db) { return TrustError(K::sql, sqlite3_errmsg(db)); }

using sqlite::Bind;
using sqlite::Row;

int execute(sqlite3* db, std::string_view sql, std::initializer_list<Bind> binds) {
    return must(sqlite::execute(db, sql, {binds.begin(), binds.size()}, sql_error));
}

template <class Parse>
auto rows(sqlite3* db, std::string_view sql, std::initializer_list<Bind> binds, Parse parse) {
    std::vector<decltype(parse(std::declval<const Row&>()))> out;
    must(sqlite::query(db, sql, {binds.begin(), binds.size()}, sql_error, [&](const Row& r) -> Result<void> {
        out.push_back(parse(r));
        return {};
    }));
    return out;
}

bool exists(sqlite3* db, std::string_view sql, std::string_view id) {
    auto found = rows(db, sql, {id}, [](const Row& r) { return r.integer(0) != 0; });
    return !found.empty() && found.front();
}

[[noreturn]] void conversion(int index, const TrustError& e) {
    fail(K::sql, std::format("conversion error from type Text at index: {}, {}", index, e.to_string()));
}

PublicKey row_key(const Row& r, int i) {
    auto key = PublicKey::from_hex(r.text(i));
    if (!key) conversion(i, key.error());
    return *key;
}

ReceivedGrant received_from_row(const Row& r) {
    return ReceivedGrant{GrantId{r.text(0)}, row_key(r, 1), row_key(r, 2), r.blob(3), r.integer(4), r.integer(5) != 0,
                         r.opt_integer(6)};
}

struct IssuedRow {
    GrantId id;
    PublicKey holder;
    Definition definition;
    std::optional<GrantId> parent;
    std::int64_t created_ms;
    std::optional<std::int64_t> revoked_ms;
};

IssuedRow issued_from_row(const Row& r) {
    auto holder = row_key(r, 1);
    auto definition = definition_from_json(r.text(2));
    if (!definition) conversion(2, definition.error());
    std::optional<GrantId> parent;
    if (auto p = r.opt_text(3)) parent = GrantId{std::move(*p)};
    return IssuedRow{GrantId{r.text(0)}, holder, std::move(*definition), std::move(parent), r.integer(4), r.opt_integer(5)};
}

void check_ttl(std::int64_t ttl_ms) {
    if (ttl_ms <= 0) fail(K::ttl, std::to_string(ttl_ms));
}

IssuedGrant mint_root(const NodeIdentity& issuer, const GrantId& id, const PublicKey& holder, const GrantSpec& spec,
                      std::int64_t now_ms) {
    for (const auto& scope : spec.scopes) must(scope.validate());
    auto expires_ms = detail::saturating_add(now_ms, spec.ttl_ms);
    if (spec.until_ms) {
        if (*spec.until_ms <= now_ms) fail(K::expired, id.value);
        expires_ms = std::min(expires_ms, *spec.until_ms);
    }
    return IssuedGrant{id, holder, detail::mint(issuer, id, holder, spec.scopes, expires_ms, spec.reshare), expires_ms};
}

// The issued grant `id`, live.
IssuedRow active(sqlite3* db, std::mutex& lock, const GrantId& id) {
    std::vector<IssuedRow> found;
    {
        std::scoped_lock guard(lock);
        found = rows(db, std::string(ISSUED) + " WHERE id = ?1", {std::string_view(id.value)}, issued_from_row);
    }
    if (found.empty()) fail(K::unknown_grant, id.value);
    if (found.back().revoked_ms) fail(K::revoked, id.value);
    return std::move(found.back());
}

} // namespace

json::Value scope_to_json(const Scope& scope) {
    json::Array actions;
    for (const auto action : scope.actions) actions.emplace_back(as_str(action));
    return json::Object{{"resource", resource_to_json(scope.resource)}, {"actions", std::move(actions)}};
}

Result<Scope> scope_from_json(const json::Value& value) {
    return guard([&] { return scope_of(value); });
}

std::string definition_to_json(const Definition& definition) {
    if (const auto* spec = std::get_if<GrantSpec>(&definition)) {
        return json::dump(json::Object{{"kind", "root"},
                                       {"scopes", scopes_to_json(spec->scopes)},
                                       {"ttl_ms", spec->ttl_ms},
                                       {"reshare", spec->reshare},
                                       {"until_ms", spec->until_ms ? json::Value(*spec->until_ms) : json::Value()}});
    }
    const auto& n = std::get<Narrowing>(definition);
    return json::dump(json::Object{{"kind", "reshare"},
                                   {"scopes", n.scopes ? scopes_to_json(*n.scopes) : json::Value()},
                                   {"ttl_ms", n.ttl_ms},
                                   {"reshare", n.reshare}});
}

Result<Definition> definition_from_json(std::string_view text) {
    return guard([&] { return definition_of(text); });
}

struct GrantStore::Impl {
    mutable std::mutex lock;
    sqlite3* db = nullptr;
    ~Impl() { sqlite3_close(db); }
};

GrantStore::GrantStore(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
GrantStore::GrantStore(GrantStore&&) noexcept = default;
GrantStore& GrantStore::operator=(GrantStore&&) noexcept = default;
GrantStore::~GrantStore() = default;

sqlite3* GrantStore::connection() const noexcept { return impl_->db; }

Result<GrantStore> GrantStore::open(const std::filesystem::path& path) {
    auto impl = std::make_unique<Impl>();
    const auto rc = sqlite3_open(path.string().c_str(), &impl->db);
    if (rc != SQLITE_OK) return std::unexpected(TrustError(K::sql, impl->db ? sqlite3_errmsg(impl->db) : sqlite3_errstr(rc)));
    if (sqlite3_exec(impl->db, std::string(SCHEMA).c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
        return std::unexpected(sql_error(impl->db));
    return GrantStore(std::move(impl));
}

Result<IssuedGrant> GrantStore::insert_issued(const IssuedGrant& issued, const Definition& definition,
                                              const GrantId* parent, std::int64_t now_ms) const {
    return guard([&] {
        const auto holder = issued.holder.to_string();
        const auto spec = definition_to_json(definition);
        std::scoped_lock lock(impl_->lock);
        execute(impl_->db, "INSERT INTO grants_issued (id, holder, spec, parent, created_ms) VALUES (?1, ?2, ?3, ?4, ?5)",
                {std::string_view(issued.id.value), std::string_view(holder), std::string_view(spec),
                 parent ? Bind(std::string_view(parent->value)) : Bind(nullptr), now_ms});
        return issued;
    });
}

Result<IssuedGrant> GrantStore::issue(const NodeIdentity& issuer, const PublicKey& holder, GrantSpec spec,
                                      std::int64_t now_ms) const {
    auto issued = guard([&] {
        if (spec.scopes.empty()) fail(K::no_scopes);
        check_ttl(spec.ttl_ms);
        return mint_root(issuer, GrantId::random(), holder, spec, now_ms);
    });
    if (!issued) return issued;
    return insert_issued(*issued, Definition{std::move(spec)}, nullptr, now_ms);
}

Result<IssuedGrant> GrantStore::renew(const NodeIdentity& issuer, const GrantId& id, const PublicKey& requester,
                                      std::int64_t now_ms) const {
    return guard([&] {
        auto row = active(impl_->db, impl_->lock, id);
        if (row.holder != requester) fail(K::not_holder, id.value);
        if (const auto* spec = std::get_if<GrantSpec>(&row.definition); spec && !row.parent)
            return mint_root(issuer, id, row.holder, *spec, now_ms);
        if (const auto* narrowing = std::get_if<Narrowing>(&row.definition); narrowing && row.parent)
            return attenuate_from(issuer, *row.parent, id, row.holder, *narrowing, now_ms);
        fail(K::malformed, std::format("grant {} has a parent only when it is a re-share", id.value));
    });
}

Result<IssuedGrant> GrantStore::extend(const NodeIdentity& issuer, const GrantId& id,
                                       std::optional<std::int64_t> until_ms, std::int64_t now_ms) const {
    return guard([&] {
        auto row = active(impl_->db, impl_->lock, id);
        auto* spec = std::get_if<GrantSpec>(&row.definition);
        if (!spec || row.parent)
            fail(K::malformed, std::format("only root grants can be extended, {} is a re-share", id.value));
        spec->until_ms = until_ms;
        auto issued = mint_root(issuer, id, row.holder, *spec, now_ms);
        const auto text = definition_to_json(row.definition);
        std::scoped_lock lock(impl_->lock);
        execute(impl_->db, "UPDATE grants_issued SET spec = ?2 WHERE id = ?1", {std::string_view(id.value), std::string_view(text)});
        return issued;
    });
}

Result<IssuedGrant> GrantStore::reshare(const NodeIdentity& holder, const GrantId& parent, const PublicKey& new_holder,
                                        Narrowing narrowing, std::int64_t now_ms) const {
    auto issued = guard([&] {
        check_ttl(narrowing.ttl_ms);
        if (narrowing.scopes) {
            if (narrowing.scopes->empty()) fail(K::no_scopes);
            for (const auto& scope : *narrowing.scopes) must(scope.validate());
        }
        return attenuate_from(holder, parent, GrantId::random(), new_holder, narrowing, now_ms);
    });
    if (!issued) return issued;
    return insert_issued(*issued, Definition{std::move(narrowing)}, &parent, now_ms);
}

IssuedGrant GrantStore::attenuate_from(const NodeIdentity& holder, const GrantId& parent, GrantId id,
                                       const PublicKey& new_holder, const Narrowing& narrowing, std::int64_t now_ms) const {
    const auto found = must(received(parent));
    if (!found) fail(K::unknown_grant, parent.value);
    if (!found->reshare) fail(K::reshare_forbidden, parent.value);
    if (found->expires_ms <= now_ms) fail(K::parent_expired, parent.value);
    auto chain = detail::Chain::parse(found->token, found->root);
    if (!chain) fail(K::malformed, chain.error().to_string());
    if (chain->last().holder != holder.public_key()) fail(K::not_holder, parent.value);
    const auto expires_ms = std::min(detail::saturating_add(now_ms, narrowing.ttl_ms), chain->expires_ms());
    std::optional<std::span<const Scope>> scopes;
    if (narrowing.scopes) scopes = std::span<const Scope>(*narrowing.scopes);
    auto token = detail::attenuate(*chain, holder, id, new_holder, scopes, expires_ms, narrowing.reshare);
    return IssuedGrant{std::move(id), new_holder, std::move(token), expires_ms};
}

Result<void> GrantStore::revoke(const PublicKey& issuer, const GrantId& id, std::int64_t now_ms) const {
    auto changed = guard([&] {
        std::scoped_lock lock(impl_->lock);
        return execute(impl_->db, "UPDATE grants_issued SET revoked_ms = ?2 WHERE id = ?1 AND revoked_ms IS NULL",
                       {std::string_view(id.value), now_ms});
    });
    if (!changed) return std::unexpected(changed.error());
    if (*changed > 0) return record_revocation(id, issuer, now_ms);
    return guard([&] {
        std::scoped_lock lock(impl_->lock);
        if (!exists(impl_->db, "SELECT EXISTS(SELECT 1 FROM grants_issued WHERE id = ?1)", id.value))
            fail(K::unknown_grant, id.value);
    });
}

Result<void> GrantStore::record_revocation(const GrantId& id, const PublicKey& issuer, std::int64_t revoked_ms) const {
    return guard([&] {
        const auto key = issuer.to_string();
        std::scoped_lock lock(impl_->lock);
        execute(impl_->db, "INSERT OR IGNORE INTO grants_revocations (id, issuer, revoked_ms) VALUES (?1, ?2, ?3)",
                {std::string_view(id.value), std::string_view(key), revoked_ms});
    });
}

Result<std::vector<IssuedRecord>> GrantStore::issued() const {
    return guard([&] {
        std::scoped_lock lock(impl_->lock);
        return rows(impl_->db, std::string(ISSUED) + " ORDER BY created_ms, id", {}, [](const Row& r) {
            auto row = issued_from_row(r);
            IssuedRecord record{row.id, row.holder, std::nullopt, 0, false, std::nullopt, row.parent, row.created_ms, row.revoked_ms};
            if (auto* spec = std::get_if<GrantSpec>(&row.definition)) {
                record.scopes = std::move(spec->scopes);
                record.ttl_ms = spec->ttl_ms;
                record.reshare = spec->reshare;
                record.until_ms = spec->until_ms;
            } else {
                auto& n = std::get<Narrowing>(row.definition);
                record.scopes = std::move(n.scopes);
                record.ttl_ms = n.ttl_ms;
                record.reshare = n.reshare;
            }
            return record;
        });
    });
}

Result<ReceivedGrant> GrantStore::receive(const PublicKey& own, const PublicKey& root,
                                          std::span<const std::uint8_t> token) const {
    return guard([&] { return receive_checked(own, root, token, nullptr); });
}

Result<ReceivedGrant> GrantStore::receive_renewal(const PublicKey& own, const PublicKey& root, const GrantId& expected,
                                                  std::span<const std::uint8_t> token) const {
    return guard([&] { return receive_checked(own, root, token, &expected); });
}

ReceivedGrant GrantStore::receive_checked(const PublicKey& own, const PublicKey& root, std::span<const std::uint8_t> token,
                                          const GrantId* expected) const {
    auto chain = detail::Chain::parse(token, root);
    if (!chain) fail(K::malformed, chain.error().to_string());
    const auto& last = chain->last();
    if (last.holder != own) fail(K::not_holder, last.grant.value);
    if (expected) {
        if (*expected != last.grant) fail(K::malformed, "renewal returned a different grant");
        const auto old = must(received(*expected));
        if (!old) fail(K::unknown_grant, expected->value);
        if (chain->expires_ms() <= old->expires_ms || last.issuer != old->issuer)
            fail(K::malformed, "renewal did not extend the original grant");
    }
    ReceivedGrant grant{last.grant, last.issuer, root, std::vector<std::uint8_t>(token.begin(), token.end()),
                        chain->expires_ms(), last.reshare, std::nullopt};
    const auto issuer = grant.issuer.to_string();
    const auto root_hex = root.to_string();
    std::scoped_lock lock(impl_->lock);
    execute(impl_->db,
            "INSERT INTO grants_received (id, issuer, root, token, expires_ms, reshare, refused_ms) VALUES (?1, ?2, ?3, ?4, ?5, ?6, NULL)\n"
            "             ON CONFLICT(id) DO UPDATE SET token = excluded.token, expires_ms = excluded.expires_ms, reshare = excluded.reshare, refused_ms = NULL\n"
            "             WHERE excluded.issuer = grants_received.issuer AND excluded.root = grants_received.root",
            {std::string_view(grant.id.value), std::string_view(issuer), std::string_view(root_hex),
             std::span<const std::uint8_t>(grant.token), grant.expires_ms, std::int64_t{grant.reshare ? 1 : 0}});
    return grant;
}

Result<void> GrantStore::mark_refused(const GrantId& id, std::int64_t now_ms) const {
    return guard([&] {
        std::scoped_lock lock(impl_->lock);
        execute(impl_->db, "UPDATE grants_received SET refused_ms = ?2 WHERE id = ?1", {std::string_view(id.value), now_ms});
    });
}

Result<std::optional<ReceivedGrant>> GrantStore::received(const GrantId& id) const {
    return guard([&] {
        std::scoped_lock lock(impl_->lock);
        auto found = rows(impl_->db, std::string(RECEIVED) + " WHERE id = ?1", {std::string_view(id.value)}, received_from_row);
        return found.empty() ? std::optional<ReceivedGrant>() : std::optional<ReceivedGrant>(std::move(found.back()));
    });
}

Result<std::vector<ReceivedGrant>> GrantStore::received_all() const {
    return guard([&] {
        std::scoped_lock lock(impl_->lock);
        return rows(impl_->db, std::string(RECEIVED) + " ORDER BY expires_ms, id", {}, received_from_row);
    });
}

bool GrantStore::is_revoked(const GrantId& grant) const {
    return guard([&] {
               std::scoped_lock lock(impl_->lock);
               return exists(impl_->db, "SELECT EXISTS(SELECT 1 FROM grants_revocations WHERE id = ?1)", grant.value);
           })
        .value_or(true);
}

} // namespace loa::trust
