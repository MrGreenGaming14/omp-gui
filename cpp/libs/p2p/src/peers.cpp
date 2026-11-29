#include <algorithm>
#include <format>

#include "loa/runtime/json.hpp"
#include "loa/runtime/time.hpp"
#include "p2p.hpp"

namespace loa::p2p {
namespace json = runtime::json;
using runtime::Row;
using runtime::Value;

namespace {

constexpr std::string_view SCHEMA[] = {
    "CREATE TABLE IF NOT EXISTS net_peers (key TEXT PRIMARY KEY NOT NULL, name TEXT, addresses TEXT NOT NULL DEFAULT '[]',"
    " discovery_source TEXT NOT NULL, online INTEGER NOT NULL DEFAULT 0, last_seen_ms INTEGER, app_version TEXT);"};
constexpr std::string_view COLUMNS = "SELECT key, name, addresses, discovery_source, online, last_seen_ms, app_version FROM net_peers";
constexpr std::string_view SOURCES[] = {"manual", "mdns", "tailscale"};

std::optional<PeerInfo> peer_of(const Row& r) {
    auto key = NodeId::from_hex(r.text(0));
    const auto source = std::ranges::find(SOURCES, r.text(3));
    auto parsed = json::parse(r.text(2));
    if (!key || source == std::end(SOURCES) || !parsed || !parsed->as_array()) return std::nullopt;
    PeerInfo peer{.key = *key, .name = r.opt_text(1), .source = static_cast<DiscoverySource>(source - std::begin(SOURCES)),
                  .online = r.integer(4) != 0, .last_seen_ms = r.opt_integer(5), .app_version = r.opt_text(6)};
    for (const auto& address : *parsed->as_array())
        if (const auto* text = address.as_string()) peer.addresses.push_back(*text);
    return peer;
}

// `found` first, then the `old` ones it lacks unless `replace`; `old` when `found` is empty.
std::vector<SocketAddr> merge_addresses(std::span<const SocketAddr> old, std::vector<SocketAddr> found, bool replace) {
    if (found.empty()) return {old.begin(), old.end()};
    if (!replace)
        for (const auto& a : old)
            if (std::ranges::find(found, a) == found.end()) found.push_back(a);
    return found;
}

// Folds a later sighting in: mDNS replaces addresses, the others add to them.
void merge(NearbyPeer& into, NearbyPeer seen) {
    if (seen.source != NearbySource::incoming) into.source = seen.source;
    into.seen_ms = seen.seen_ms;
    if (seen.name) into.name = std::move(seen.name);
    if (seen.app_version) into.app_version = std::move(seen.app_version);
    if (!seen.protocols.empty()) into.protocols = std::move(seen.protocols);
    into.addresses = merge_addresses(into.addresses, std::move(seen.addresses), seen.source == NearbySource::mdns);
}

std::string addresses_json(std::span<const SocketAddr> addresses) {
    json::Array array(addresses.begin(), addresses.end());
    return json::dump(json::Value(std::move(array)));
}

} // namespace

std::string short_key(const NodeId& key) { return key.to_string().substr(0, 10); }

Result<std::unique_ptr<Peers>> Peers::open(const std::filesystem::path& path) {
    auto db = runtime::Db::open(path);
    if (!db) return std::unexpected(db.error());
    if (auto ok = db->migrate(SCHEMA); !ok) return std::unexpected(ok.error());
    return std::unique_ptr<Peers>(new Peers(std::move(*db)));
}

Result<> Peers::save(const NodeId& key, std::optional<std::string> name, std::span<const SocketAddr> addresses,
                     DiscoverySource source) {
    std::scoped_lock lock(mutex_);
    const auto k = key.to_string(), json = addresses_json(addresses);
    auto ok = db_.exec("INSERT INTO net_peers (key, name, addresses, discovery_source) VALUES (?1, ?2, ?3, ?4)"
                       " ON CONFLICT(key) DO UPDATE SET name = COALESCE(excluded.name, net_peers.name),"
                       " addresses = CASE WHEN excluded.addresses = '[]' THEN net_peers.addresses ELSE excluded.addresses END,"
                       " discovery_source = excluded.discovery_source",
                       {k, name ? Value(std::string_view(*name)) : Value(nullptr), json, SOURCES[static_cast<int>(source)]});
    if (!ok) return std::unexpected(ok.error());
    nearby_.erase(key);
    return {};
}

Result<> Peers::save_nearby(const NodeId& key) {
    std::optional<NearbyPeer> seen;
    {
        std::scoped_lock lock(mutex_);
        if (auto it = nearby_.find(key); it != nearby_.end()) seen = it->second;
    }
    if (!seen) return fail(Errc::not_found, "unknown peer " + key.to_string());
    const auto source = seen->source == NearbySource::mdns        ? DiscoverySource::mdns
                        : seen->source == NearbySource::tailscale ? DiscoverySource::tailscale
                                                                  : DiscoverySource::manual;
    if (auto saved = save(key, seen->name, seen->addresses, source); !saved) return saved;
    if (seen->app_version) {
        std::scoped_lock lock(mutex_);
        (void)db_.exec("UPDATE net_peers SET app_version = ?2 WHERE key = ?1", {key.to_string(), *seen->app_version});
    }
    return {};
}

std::optional<PeerInfo> Peers::lookup(const NodeId& key) const {
    std::optional<PeerInfo> out;
    (void)db_.query(std::string(COLUMNS) + " WHERE key = ?1", {key.to_string()}, [&](const Row& r) { out = peer_of(r); });
    return out;
}

std::vector<PeerInfo> Peers::list() const {
    std::scoped_lock lock(mutex_);
    std::vector<PeerInfo> peers;
    (void)db_.query(std::string(COLUMNS) + " ORDER BY key", {}, [&](const Row& r) {
        if (auto peer = peer_of(r)) peers.push_back(std::move(*peer));
    });
    for (auto& peer : peers) {
        if (auto it = transports_.find(peer.key); it != transports_.end() && peer.online) peer.transport = it->second;
        if (auto it = protocols_.find(peer.key); it != protocols_.end()) {
            peer.protocols = it->second;
            peer.shared_protocol = std::ranges::find(peer.protocols, "omp/session/1") != peer.protocols.end();
        }
    }
    return peers;
}

std::vector<NearbyPeer> Peers::nearby() const {
    std::scoped_lock lock(mutex_);
    std::vector<NearbyPeer> out;
    for (const auto& [_, peer] : nearby_) out.push_back(peer);
    std::ranges::sort(out, [](const NearbyPeer& a, const NearbyPeer& b) {
        return a.seen_ms != b.seen_ms ? a.seen_ms > b.seen_ms : a.key < b.key;
    });
    return out;
}

bool Peers::rename(const NodeId& key, std::string_view name) {
    std::scoped_lock lock(mutex_);
    auto changed = db_.exec("UPDATE net_peers SET name = ?2 WHERE key = ?1", {key.to_string(), name});
    return changed && *changed != 0;
}

bool Peers::remove(const NodeId& key) {
    std::scoped_lock lock(mutex_);
    transports_.erase(key);
    auto changed = db_.exec("DELETE FROM net_peers WHERE key = ?1", {key.to_string()});
    return changed && *changed != 0;
}

void Peers::offline(const NodeId& key) {
    std::scoped_lock lock(mutex_);
    (void)db_.exec("UPDATE net_peers SET online = 0 WHERE key = ?1", {key.to_string()});
    transports_.erase(key);
}

void Peers::clear_transports() {
    std::scoped_lock lock(mutex_);
    transports_.clear();
}

std::string Peers::name(const NodeId& key) const {
    std::scoped_lock lock(mutex_);
    if (auto saved = lookup(key); saved && saved->name && !saved->name->empty()) return *saved->name;
    if (auto it = nearby_.find(key); it != nearby_.end() && it->second.name) return *it->second.name;
    return short_key(key);
}

std::vector<SocketAddr> Peers::hints(const NodeId& key) const {
    std::scoped_lock lock(mutex_);
    std::vector<SocketAddr> saved, seen;
    if (auto peer = lookup(key)) saved = std::move(peer->addresses);
    if (auto it = nearby_.find(key); it != nearby_.end()) seen = it->second.addresses;
    return merge_addresses(seen, std::move(saved), false);
}

void Peers::found(NearbyPeer peer) {
    std::scoped_lock lock(mutex_);
    if (auto saved = lookup(peer.key)) {
        const auto json = addresses_json(
            merge_addresses(saved->addresses, std::move(peer.addresses), peer.source == NearbySource::mdns));
        (void)db_.exec("UPDATE net_peers SET addresses = ?2 WHERE key = ?1", {peer.key.to_string(), json});
        return;
    }
    if (auto it = nearby_.find(peer.key); it != nearby_.end()) merge(it->second, std::move(peer));
    else nearby_.emplace(peer.key, std::move(peer));
}

void Peers::observe(const NodeId& peer, const std::string& app_version, const std::string& name,
                    std::vector<std::string> labels, TransportKind kind) {
    std::unique_lock lock(mutex_);
    const auto now = runtime::time::now_ms();
    auto known = db_.exec("UPDATE net_peers SET app_version = ?2, online = 1, last_seen_ms = ?3,"
                          " name = CASE WHEN name IS NULL OR name = '' THEN NULLIF(?4, '') ELSE name END WHERE key = ?1",
                          {peer.to_string(), app_version, now, name});
    transports_[peer] = kind;
    protocols_[peer] = labels;
    lock.unlock();
    if (!known || *known == 0)
        found(NearbyPeer{peer, name.empty() ? std::nullopt : std::optional(name), {}, NearbySource::incoming, now,
                         app_version, std::move(labels)});
}

} // namespace loa::p2p
