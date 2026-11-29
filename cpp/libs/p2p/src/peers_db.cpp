#include "loa/p2p/peers_db.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <format>

#include "loa/runtime/json.hpp"
#include "loa/runtime/sqlite.hpp"
#include "loa/runtime/time.hpp"

namespace loa::p2p {

namespace json = loa::runtime::json;

const std::string_view PeerDirectory::SCHEMA =
    "CREATE TABLE IF NOT EXISTS net_peers (key TEXT PRIMARY KEY NOT NULL, name TEXT, addresses TEXT NOT NULL DEFAULT "
    "'[]',\n             discovery_source TEXT NOT NULL, online INTEGER NOT NULL DEFAULT 0, last_seen_ms INTEGER, "
    "app_version TEXT);";

namespace {

namespace sql = loa::runtime::sqlite;

constexpr std::string_view COLUMNS =
    "SELECT key, name, addresses, discovery_source, online, last_seen_ms, app_version FROM net_peers";
constexpr std::string_view SOURCES[] = {"manual", "mdns", "tailscale"};

NodeError db_error(sqlite3* db) { return NodeError(NodeError::Kind::io, "sqlite: " + sql::errmsg(db)); }

std::optional<PeerInfo> row(const sql::Row& r) {
    if (r.is_null(0) || r.is_null(2) || r.is_null(3)) return std::nullopt;
    auto key = trust::PublicKey::parse(r.text(0));
    auto source = parse_discovery_source(r.text(3));
    auto parsed = json::parse(r.text(2));
    if (!key || !source || !parsed || !parsed->as_array()) return std::nullopt;
    PeerInfo peer{.key = *key, .name = r.opt_text(1), .source = *source, .online = r.integer(4) != 0,
                  .last_seen_ms = r.opt_integer(5), .app_version = r.opt_text(6)};
    for (const auto& address : *parsed->as_array()) {
        const auto* text = address.as_string();
        if (!text) return std::nullopt;
        peer.addresses.push_back(*text);
    }
    return peer;
}

} // namespace

std::string_view to_string(DiscoverySource source) noexcept { return SOURCES[static_cast<std::size_t>(source)]; }

std::optional<DiscoverySource> parse_discovery_source(std::string_view text) noexcept {
    const auto it = std::ranges::find(SOURCES, text);
    if (it == std::end(SOURCES)) return std::nullopt;
    return static_cast<DiscoverySource>(it - std::begin(SOURCES));
}

std::string short_key(const NodeId& key) { return key.to_string().substr(0, 10); }

std::string addresses_json(std::span<const SocketAddr> addresses) {
    json::Array array;
    for (const auto& address : addresses) array.emplace_back(address);
    return json::dump(json::Value(std::move(array)));
}

Result<std::unique_ptr<PeerDirectory>> PeerDirectory::open(const std::filesystem::path& path) {
    sqlite3* db = nullptr;
    if (sqlite3_open(path.string().c_str(), &db) != SQLITE_OK) {
        auto error = db_error(db);
        sqlite3_close(db);
        return std::unexpected(error);
    }
    sqlite3_busy_timeout(db, 5000);
    if (sqlite3_exec(db, std::string(SCHEMA).c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
        auto error = db_error(db);
        sqlite3_close(db);
        return std::unexpected(error);
    }
    return std::unique_ptr<PeerDirectory>(new PeerDirectory(db));
}

PeerDirectory::~PeerDirectory() { sqlite3_close(db_); }

Result<> PeerDirectory::save(const NodeId& key, std::optional<std::string_view> name,
                             std::span<const SocketAddr> addresses, DiscoverySource source) {
    {
        std::scoped_lock lock(db_mutex_);
        const auto k = key.to_string(), json = addresses_json(addresses);
        const sql::Bind binds[] = {k, name ? sql::Bind(*name) : sql::Bind(nullptr), json, to_string(source)};
        if (!sql::execute(db_,
                          "INSERT INTO net_peers (key, name, addresses, discovery_source) VALUES (?1, ?2, ?3, ?4)\n"
                          "             ON CONFLICT(key) DO UPDATE SET name = COALESCE(excluded.name, net_peers.name),\n"
                          "               addresses = CASE WHEN excluded.addresses = '[]' THEN net_peers.addresses ELSE "
                          "excluded.addresses END,\n"
                          "               discovery_source = excluded.discovery_source",
                          binds, db_error))
            return std::unexpected(db_error(db_));
    }
    std::scoped_lock lock(seen_mutex_);
    seen_.nearby.erase(key);
    return {};
}

Result<> PeerDirectory::save_nearby(const NodeId& key) {
    std::optional<NearbyPeer> nearby;
    {
        std::scoped_lock lock(seen_mutex_);
        if (auto it = seen_.nearby.find(key); it != seen_.nearby.end()) nearby = it->second;
    }
    if (!nearby) return fail(NodeError::Kind::unknown_peer, "unknown peer " + key.to_string());
    DiscoverySource source = DiscoverySource::manual;
    switch (nearby->source) {
    case NearbySource::mdns: source = DiscoverySource::mdns; break;
    case NearbySource::tailscale: source = DiscoverySource::tailscale; break;
    case NearbySource::incoming: source = DiscoverySource::manual; break;
    }
    std::optional<std::string_view> name;
    if (nearby->name) name = *nearby->name;
    if (auto saved = save(key, name, nearby->addresses, source); !saved) return saved;
    if (nearby->app_version) {
        const SqlValue values[] = {*nearby->app_version};
        (void)update(key, "app_version = ?2", values);
    }
    return {};
}

std::optional<PeerInfo> PeerDirectory::lookup(const NodeId& key) const {
    std::scoped_lock lock(db_mutex_);
    const auto k = key.to_string();
    const sql::Bind binds[] = {k};
    std::optional<PeerInfo> out;
    (void)sql::query(db_, std::string(COLUMNS) + " WHERE key = ?1", binds, db_error, [&](const sql::Row& r) {
        if (!out) out = row(r);
        return std::expected<void, NodeError>();
    });
    return out;
}

std::vector<PeerInfo> PeerDirectory::list() const {
    std::vector<PeerInfo> peers;
    {
        std::scoped_lock lock(db_mutex_);
        (void)sql::query(db_, std::string(COLUMNS) + " ORDER BY key", {}, db_error, [&](const sql::Row& r) {
            if (auto peer = row(r)) peers.push_back(std::move(*peer));
            return std::expected<void, NodeError>();
        });
    }
    std::scoped_lock lock(seen_mutex_);
    for (auto& peer : peers) {
        if (auto it = seen_.transports.find(peer.key); it != seen_.transports.end() && peer.online)
            peer.transport = it->second;
        if (auto it = seen_.protocols.find(peer.key); it != seen_.protocols.end()) {
            peer.protocols = it->second;
            peer.shared_protocol = std::ranges::find(peer.protocols, wire::SESSION) != peer.protocols.end();
        }
    }
    return peers;
}

std::vector<NodeId> PeerDirectory::keys() const {
    std::vector<NodeId> out;
    for (auto& peer : list()) out.push_back(peer.key);
    return out;
}

std::vector<NearbyPeer> PeerDirectory::nearby() const {
    std::vector<NearbyPeer> out;
    {
        std::scoped_lock lock(seen_mutex_);
        for (const auto& [_, peer] : seen_.nearby) out.push_back(peer);
    }
    std::ranges::sort(out, [](const NearbyPeer& a, const NearbyPeer& b) {
        if (a.seen_ms != b.seen_ms) return a.seen_ms > b.seen_ms;
        return a.key < b.key;
    });
    return out;
}

bool PeerDirectory::update(const NodeId& key, std::string_view set, std::span<const SqlValue> values) {
    std::scoped_lock lock(db_mutex_);
    const auto k = key.to_string();
    std::vector<sql::Bind> binds{k};
    binds.insert(binds.end(), values.begin(), values.end());
    auto changed = sql::execute(db_, std::format("UPDATE net_peers SET {} WHERE key = ?1", set), binds, db_error);
    return changed && *changed != 0;
}

bool PeerDirectory::rename(const NodeId& key, std::string_view name) {
    const SqlValue values[] = {name};
    return update(key, "name = ?2", values);
}

bool PeerDirectory::remove(const NodeId& key) {
    {
        std::scoped_lock lock(seen_mutex_);
        seen_.transports.erase(key);
    }
    std::scoped_lock lock(db_mutex_);
    const auto k = key.to_string();
    const sql::Bind binds[] = {k};
    auto changed = sql::execute(db_, "DELETE FROM net_peers WHERE key = ?1", binds, db_error);
    return changed && *changed != 0;
}

void PeerDirectory::clear_transports() {
    std::scoped_lock lock(seen_mutex_);
    seen_.transports.clear();
}

void PeerDirectory::offline(const NodeId& key) {
    (void)update(key, "online = 0", {});
    std::scoped_lock lock(seen_mutex_);
    seen_.transports.erase(key);
}

std::string PeerDirectory::name(const NodeId& key) const {
    if (auto saved = lookup(key); saved && saved->name && !saved->name->empty()) return *saved->name;
    {
        std::scoped_lock lock(seen_mutex_);
        if (auto it = seen_.nearby.find(key); it != seen_.nearby.end() && it->second.name) return *it->second.name;
    }
    return short_key(key);
}

std::vector<SocketAddr> PeerDirectory::hints(const NodeId& key) const {
    std::vector<SocketAddr> saved;
    if (auto peer = lookup(key)) saved = std::move(peer->addresses);
    std::vector<SocketAddr> nearby;
    {
        std::scoped_lock lock(seen_mutex_);
        if (auto it = seen_.nearby.find(key); it != seen_.nearby.end()) nearby = it->second.addresses;
    }
    return merge_addresses(nearby, std::move(saved), false);
}

void PeerDirectory::found(NearbyPeer peer) {
    if (auto saved = lookup(peer.key)) {
        auto addresses = merge_addresses(saved->addresses, std::move(peer.addresses), peer.source == NearbySource::mdns);
        const auto json = addresses_json(addresses);
        const SqlValue values[] = {json};
        (void)update(peer.key, "addresses = ?2", values);
        return;
    }
    std::scoped_lock lock(seen_mutex_);
    if (auto it = seen_.nearby.find(peer.key); it != seen_.nearby.end()) it->second.merge(std::move(peer));
    else seen_.nearby.emplace(peer.key, std::move(peer));
}

void PeerDirectory::observe(const NodeId& peer, const wire::Hello& hello, TransportKind kind) {
    std::vector<std::string> labels;
    for (const auto& p : hello.protocols) labels.push_back(std::format("{}/{}", p.name, p.version));
    const SqlValue values[] = {hello.app_version, runtime::time::now_ms(), hello.name};
    const bool known = update(peer,
                              "app_version = ?2, online = 1, last_seen_ms = ?3, name = CASE WHEN name IS NULL OR name "
                              "= '' THEN NULLIF(?4, '') ELSE name END",
                              values);
    {
        std::scoped_lock lock(seen_mutex_);
        seen_.transports[peer] = kind;
        seen_.protocols[peer] = labels;
    }
    if (!known) {
        auto sighting = NearbyPeer::make(peer, NearbySource::incoming,
                                         hello.name.empty() ? std::nullopt : std::optional(hello.name), {});
        sighting.app_version = hello.app_version;
        sighting.protocols = std::move(labels);
        found(std::move(sighting));
    }
}

} // namespace loa::p2p
