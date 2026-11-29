// The node facade: owns the parts, routes accepted connections through the protocol table.

#include <algorithm>
#include <format>
#include <ranges>

#include "loa/bus/bus.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/time.hpp"
#include "wire.hpp"

namespace loa::p2p {
using runtime::time::now_ms;

std::vector<std::string> local_protocols() { return {std::begin(wire::LOCAL), std::end(wire::LOCAL)}; }

std::optional<std::expected<NodeEvent, std::uint64_t>> NodeEvents::recv(std::chrono::milliseconds timeout) {
    std::unique_lock lock(queue_->mutex);
    if (!queue_->ready.wait_for(lock, timeout, [&] { return queue_->lagged != 0 || !queue_->events.empty(); }))
        return std::nullopt;
    if (queue_->lagged != 0) return std::unexpected(std::exchange(queue_->lagged, 0));
    auto event = std::move(queue_->events.front());
    queue_->events.pop_front();
    return event;
}

NodeConfig NodeConfig::make(std::filesystem::path data_dir, std::string name, std::string app_version) {
    return NodeConfig{.data_dir = std::move(data_dir), .bind = std::format("0.0.0.0:{}", DEFAULT_PORT),
                      .tailscale = runtime::exec::which("tailscale"), .name = std::move(name),
                      .app_version = std::move(app_version)};
}

void Parts::emit(NodeEvent event) {
    std::scoped_lock lock(mutex);
    std::erase_if(subscribers, [](const auto& weak) { return weak.expired(); });
    for (const auto& weak : subscribers) {
        auto queue = weak.lock();
        std::scoped_lock q(queue->mutex);
        if (queue->events.size() >= EVENT_CAPACITY) {
            queue->events.pop_front();
            ++queue->lagged;
        }
        queue->events.push_back(event);
        queue->ready.notify_all();
    }
}

// Presence/renewal and mDNS threads; stopped with the endpoint.
struct Parts::Tasks {
    std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    std::unique_ptr<Mdns> mdns;
    std::thread presence, discover;

    void stop() {
        {
            std::scoped_lock lock(mutex);
            stopping = true;
        }
        wake.notify_all();
        if (mdns) mdns->stop();
        for (auto* thread : {&presence, &discover}) {
            if (!thread->joinable()) continue;
            if (thread->get_id() == std::this_thread::get_id()) thread->detach();
            else thread->join();
        }
    }
};

namespace {

template <class T>
void sort_unique(std::vector<T>& items) {
    std::ranges::sort(items);
    items.erase(std::unique(items.begin(), items.end()), items.end());
}

std::string_view trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    return first == std::string_view::npos ? std::string_view() : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

} // namespace

Result<std::shared_ptr<Node>> Node::open(NodeConfig config, const trust::NodeIdentity& identity, trust::KeySource key_source,
                                         std::shared_ptr<LocalSessions> sessions) {
    auto grants = trust::Store::open(config.data_dir / "grants.sqlite", identity);
    if (!grants) return std::unexpected(grants.error());
    return open_with_grants(std::move(config), std::move(key_source), std::move(sessions), std::move(*grants));
}

Result<std::shared_ptr<Node>> Node::open_with_grants(NodeConfig config, trust::KeySource key_source,
                                                     std::shared_ptr<LocalSessions> sessions,
                                                     std::shared_ptr<trust::Store> grants) {
    auto peers = Peers::open(config.data_dir / "peers.sqlite");
    if (!peers) return std::unexpected(peers.error());
    Availability tailscale{Availability::State::off, "tailscale is not installed"};
    if (config.tailscale) tailscale = {Availability::State::active, config.tailscale->string() + " found; scan to look for nodes"};
    else if (runtime::exec::which("tailscale")) tailscale.detail = "turned off";
    const Availability mdns{Availability::State::off, config.mdns ? "starts with the endpoint" : "turned off"};
    auto parts = std::make_shared<Parts>();
    parts->status = {grants->key(), config.name, config.app_version, std::move(key_source), endpoint::Stopped{}, mdns, tailscale};
    parts->config = std::move(config);
    parts->access = std::make_shared<GrantAccess>(grants);
    parts->grants = std::move(grants);
    parts->peers = std::move(*peers);
    parts->sessions = std::move(sessions);
    return std::shared_ptr<Node>(new Node(std::move(parts)));
}

Node::~Node() { stop(); }

const NodeConfig& Node::config() const noexcept { return parts_->config; }

const NodeId& Node::key() const noexcept { return parts_->key(); }

NodeStatus Node::status() const {
    std::scoped_lock lock(parts_->mutex);
    return parts_->status;
}

bus::Authorize Node::authorizer() const {
    return [access = parts_->access](const bus::SessionId& session, const bus::NodeKey& requester, const core::Draft& draft, const core::Dom& dom) {
        return access->authorize(session, requester, draft, dom);
    };
}

const std::shared_ptr<trust::Store>& Node::grant_store() const noexcept { return parts_->grants; }

NodeEvents Node::events() {
    auto queue = std::make_shared<NodeEvents::Queue>();
    std::scoped_lock lock(parts_->mutex);
    parts_->subscribers.push_back(queue);
    return NodeEvents(std::move(queue));
}

namespace {

// Serves every stream of an accepted connection with its protocol row, each on its own thread.
void route(const std::weak_ptr<Parts>& weak, const std::vector<Protocol>& table, const Connection& conn) {
    const auto alpn = conn->alpn();
    const auto row = std::ranges::find(table, alpn, &Protocol::label);
    if (row == table.end()) return conn->close(CLOSE_NO_HANDLER, "no handler");
    while (auto stream = conn->accept_stream()) {
        auto parts = weak.lock();
        if (!parts) return;
        std::thread([parts, serve = row->serve, conn, stream = std::move(*stream)]() mutable {
            if (auto done = serve(*parts, conn, std::move(stream)); !done)
                runtime::log::debug("p2p", "peer " + conn->remote().to_string() + " stream ended: " + done.error().msg);
        }).detach();
    }
}

void set_status(Parts& parts, const std::function<void(NodeStatus&)>& change) {
    {
        std::scoped_lock lock(parts.mutex);
        change(parts.status);
    }
    parts.changed();
}

} // namespace

Result<> Node::start() {
    auto& p = *parts_;
    std::scoped_lock lifecycle(p.lifecycle);
    std::vector<AddedProtocol> added;
    {
        std::scoped_lock lock(p.mutex);
        if (p.net) return {};
        added = p.added;
    }
    set_status(p, [](NodeStatus& s) { s.endpoint = endpoint::Starting{}; });
    const auto table = protocols(added);
    std::vector<std::string> alpns;
    for (const auto& row : table) alpns.push_back(row.label);
    std::ranges::sort(alpns);
    auto net = Net::start(p.grants->identity().secret_bytes(), p.config.bind, p.config.relay, alpns,
                          [weak = std::weak_ptr(parts_), table](Connection conn) { route(weak, table, conn); });
    if (!net) {
        set_status(p, [&](NodeStatus& s) { s.endpoint = endpoint::Failed{net.error().to_string()}; });
        return std::unexpected(net.error());
    }
    std::shared_ptr<Net> shared = std::move(*net);
    auto udp = shared->udp_addrs();
    auto tcp = shared->tcp_addr();
    auto tasks = std::make_shared<Parts::Tasks>();
    std::weak_ptr<Node> self = shared_from_this();
    tasks->presence = std::thread([self, raw = tasks.get(), every = p.config.presence_interval] {
        while (auto node = self.lock()) {
            node->refresh_presence();
            node->renew_due();
            node.reset();
            std::unique_lock lock(raw->mutex);
            if (raw->wake.wait_for(lock, every, [&] { return raw->stopping; })) return;
        }
    });
    Availability mdns{Availability::State::off, "turned off"};
    if (p.config.mdns) {
        auto started = Mdns::start(p.key(), udp.empty() ? 0 : port_of(udp.front()), port_of(tcp), p.config.name);
        if (started) {
            mdns = {Availability::State::active, "announcing and browsing on the LAN"};
            tasks->mdns = std::move(*started);
            tasks->discover = std::thread([weak = std::weak_ptr(parts_), discoverer = tasks->mdns.get()] {
                while (auto found = discoverer->next()) {
                    auto parts = weak.lock();
                    if (!parts) return;
                    parts->peers->found(std::move(*found));
                    parts->changed();
                }
            });
        } else {
            mdns = {Availability::State::failed, started.error().msg};
        }
    }
    {
        std::scoped_lock lock(p.mutex);
        p.net = std::move(shared);
        p.tasks = std::move(tasks);
    }
    set_status(p, [&](NodeStatus& s) {
        s.endpoint = endpoint::Listening{std::move(udp), std::move(tcp)};
        s.mdns = std::move(mdns);
    });
    return {};
}

void Node::stop() {
    auto& p = *parts_;
    std::scoped_lock lifecycle(p.lifecycle);
    std::shared_ptr<Parts::Tasks> tasks;
    std::shared_ptr<Net> net;
    {
        std::scoped_lock lock(p.mutex);
        tasks = std::exchange(p.tasks, nullptr);
        net = std::exchange(p.net, nullptr);
    }
    if (!net) return;
    if (tasks) tasks->stop();
    net->close();
    p.peers->clear_transports();
    set_status(p, [](NodeStatus& s) {
        s.endpoint = endpoint::Stopped{};
        if (s.mdns.state == Availability::State::active) s.mdns = {Availability::State::off, "stopped with the endpoint"};
    });
}

Result<NodeId> Node::parse_key(std::string_view text) {
    text = trim(text);
    auto key = trust::PublicKey::parse(text.starts_with("ed25519/") ? text.substr(8) : text);
    if (!key) return fail(Errc::invalid_argument, std::format("not a node key: \"{}\"", text));
    return *key;
}

Result<> Node::add_peer(std::string_view key_text, std::optional<std::string_view> address) {
    auto key = parse_key(key_text);
    if (!key) return std::unexpected(key.error());
    if (*key == parts_->key()) return fail(Errc::invalid_argument, "not a node key: \"this node's own key\"");
    const auto where = trim(address.value_or(""));
    auto addresses = where.empty() ? Result<std::vector<SocketAddr>>(parts_->peers->hints(*key)) : resolve(where);
    if (!addresses) return std::unexpected(addresses.error());
    std::optional<std::string> name;
    for (auto& nearby : parts_->peers->nearby())
        if (nearby.key == *key) name = nearby.name;
    if (auto saved = parts_->peers->save(*key, name, *addresses, DiscoverySource::manual); !saved) return saved;
    parts_->changed();
    probe(*key);
    return {};
}

Result<> Node::add_nearby(std::string_view key_text) {
    auto key = parse_key(key_text);
    if (!key) return std::unexpected(key.error());
    if (auto saved = parts_->peers->save_nearby(*key); !saved) return saved;
    parts_->changed();
    probe(*key);
    return {};
}

Result<> Node::rename_peer(std::string_view key_text, std::string_view name) {
    auto key = parse_key(key_text);
    if (!key) return std::unexpected(key.error());
    if (!parts_->peers->rename(*key, trim(name))) return fail(Errc::not_found, "unknown peer " + key->to_string());
    parts_->changed();
    return {};
}

Result<> Node::remove_peer(std::string_view key_text) {
    auto key = parse_key(key_text);
    if (!key) return std::unexpected(key.error());
    {
        std::scoped_lock lock(parts_->mutex);
        parts_->remote.erase(*key);
    }
    if (!parts_->peers->remove(*key)) return fail(Errc::not_found, "unknown peer " + key->to_string());
    parts_->changed();
    return {};
}

std::vector<PeerInfo> Node::peers() const { return parts_->peers->list(); }

std::vector<NearbyPeer> Node::nearby() const { return parts_->peers->nearby(); }

std::string Node::peer_name(const NodeId& key) const { return parts_->peers->name(key); }

void Node::refresh_presence() {
    std::vector<std::thread> probes;
    for (const auto& peer : parts_->peers->list())
        probes.emplace_back([self = shared_from_this(), key = peer.key] { self->probe(key); });
    for (auto& t : probes) t.join();
}

void Node::probe(const NodeId& peer) {
    auto& p = *parts_;
    if (auto answered = control_call(p, peer, ControlKind::presence); !answered) {
        runtime::log::debug("p2p", std::format("peer {} unreachable: {}", peer.to_string(), answered.error().msg));
        p.peers->offline(peer);
        return p.changed();
    }
    std::vector<trust::IssuedRecord> waiting; // grants issued while the holder was unreachable
    {
        std::scoped_lock lock(p.mutex);
        for (auto& record : p.grants->issued().value_or(std::vector<trust::IssuedRecord>{}))
            if (record.holder == peer && p.undelivered.contains(record.id)) waiting.push_back(std::move(record));
    }
    for (const auto& record : waiting) {
        auto fresh = record.revoked_ms ? Result<trust::IssuedGrant>(fail(Errc::closed, "revoked"))
                                       : p.grants->renew(record.id, peer, now_ms());
        auto sent = fresh ? control_call(p, peer, ControlKind::deliver, std::move(fresh->token)) : Result<Bytes>(std::unexpected(fresh.error()));
        if (sent || !fresh) {
            std::scoped_lock lock(p.mutex);
            p.undelivered.erase(record.id);
        }
    }
    const auto held = p.grants->received_all().value_or(std::vector<trust::ReceivedGrant>{});
    if (std::ranges::any_of(held, [&](const auto& g) { return g.root == peer && !g.refused_ms; })) {
        (void)list_remote(peer.to_string());
        return;
    }
    bool removed = false;
    {
        std::scoped_lock lock(p.mutex);
        removed = p.remote.erase(peer) != 0;
    }
    if (removed) p.changed();
}

Result<std::size_t> Node::scan_tailscale() {
    auto& p = *parts_;
    if (!p.config.tailscale) return fail(Errc::unsupported, "tailscale is not installed");
    auto port = port_of(p.config.bind);
    if (port == 0) {
        const auto current = status().endpoint;
        const auto* listening = std::get_if<endpoint::Listening>(&current);
        if (!listening) return fail(Errc::closed, "the peer endpoint is not running");
        port = port_of(listening->tcp);
    }
    auto found = scan_tailnet(*p.config.tailscale, port, prober(parts_));
    if (!found) {
        set_status(p, [&](NodeStatus& s) { s.tailscale = {Availability::State::failed, found.error().msg}; });
        return std::unexpected(found.error());
    }
    std::size_t count = 0;
    for (auto& peer : *found | std::views::reverse) {
        if (peer.key == p.key()) continue;
        p.peers->found(std::move(peer));
        ++count;
    }
    set_status(p, [&](NodeStatus& s) {
        s.tailscale = {Availability::State::active, std::format("last scan found {} node{}", count, count == 1 ? "" : "s")};
    });
    return count;
}

namespace {

// Sends `token` to its holder now, or remembers it for the holder's next answer.
void deliver(Parts& parts, const NodeId& holder, const trust::GrantId& id, Bytes token) {
    auto delivered = control_call(parts, holder, ControlKind::deliver, std::move(token));
    if (!delivered)
        runtime::log::debug("p2p", "grant delivery to " + holder.to_string() + " deferred: " + delivered.error().msg);
    std::scoped_lock lock(parts.mutex);
    if (delivered) parts.undelivered.erase(id);
    else parts.undelivered.insert(id);
}

} // namespace

Result<trust::GrantId> Node::issue_grant(std::string_view holder_text, std::vector<trust::Scope> scopes,
                                         std::optional<std::int64_t> until_ms, bool reshare) {
    auto holder = parse_key(holder_text);
    if (!holder) return std::unexpected(holder.error());
    const auto now = now_ms();
    const auto ttl_ms = until_ms ? std::min(*until_ms - now, trust::DEFAULT_TTL_MS) : trust::DEFAULT_TTL_MS;
    auto issued = parts_->grants->issue(*holder, {std::move(scopes), ttl_ms, reshare, until_ms}, now);
    if (!issued) return std::unexpected(issued.error());
    parts_->changed();
    deliver(*parts_, *holder, issued->id, std::move(issued->token));
    return issued->id;
}

Result<> Node::renew_grant(const trust::GrantId& id, std::optional<std::int64_t> until_ms) {
    auto issued = parts_->grants->extend(id, until_ms, now_ms());
    if (!issued) return std::unexpected(issued.error());
    parts_->changed();
    deliver(*parts_, issued->holder, id, std::move(issued->token));
    return {};
}

Result<> Node::revoke_grant(const trust::GrantId& id) {
    auto& p = *parts_;
    if (auto revoked = p.grants->revoke(id, now_ms()); !revoked) return revoked;
    {
        std::scoped_lock lock(p.mutex);
        p.undelivered.erase(id);
    }
    p.changed();
    auto issued = p.grants->issued();
    if (!issued) return std::unexpected(issued.error());
    const auto record = std::ranges::find(*issued, id, &trust::IssuedRecord::id);
    if (record == issued->end()) return {};
    if (auto told = control_call(p, record->holder, ControlKind::revoke, Bytes(id.value.begin(), id.value.end())); !told)
        runtime::log::debug("p2p", "revocation notice not delivered; the grant ends at its next renewal: " + told.error().msg);
    return {};
}

std::vector<trust::RenewOutcome> Node::renew_due() {
    auto outcomes = parts_->grants->renew_due(
        [parts = parts_](const trust::PublicKey& issuer, const trust::GrantId& grant) {
            return control_call(*parts, issuer, ControlKind::renew, Bytes(grant.value.begin(), grant.value.end()));
        },
        now_ms(), parts_->config.renew_margin_ms);
    if (!outcomes || outcomes->empty()) return {};
    parts_->changed();
    return std::move(*outcomes);
}

std::vector<GrantInfo> Node::grant_infos() const {
    std::vector<GrantInfo> out;
    for (auto& r : parts_->grants->issued().value_or(std::vector<trust::IssuedRecord>{}))
        out.push_back({.id = std::move(r.id), .peer = r.holder, .direction = GrantDirection::given,
                       .scopes = r.scopes.value_or(std::vector<trust::Scope>{}), .until_ms = r.until_ms,
                       .reshare = r.reshare, .ended = r.revoked_ms.has_value()});
    const auto margin = parts_->config.renew_margin_ms;
    for (auto& r : parts_->grants->received_all().value_or(std::vector<trust::ReceivedGrant>{}))
        out.push_back({.id = r.id, .peer = r.issuer, .direction = GrantDirection::received,
                       .scopes = r.scopes().value_or(std::vector<trust::Scope>{}), .expires_ms = r.expires_ms,
                       .renews_at_ms = r.refused_ms ? std::nullopt : std::optional(r.expires_ms - margin),
                       .reshare = r.reshare, .ended = r.refused_ms.has_value()});
    return out;
}

void Node::set_resources(std::vector<std::pair<trust::Resource, std::string>> resources) {
    {
        std::scoped_lock lock(parts_->mutex);
        parts_->resources = std::move(resources);
    }
    parts_->changed();
}

std::vector<std::pair<trust::Resource, std::string>> Node::resources() const {
    namespace r = trust::resource;
    const auto sessions = parts_->sessions->sessions();
    std::vector<std::string> projects, folders;
    for (const auto& session : sessions)
        if (session.facts.project) projects.push_back(*session.facts.project);
    sort_unique(projects);
    std::vector<std::pair<trust::Resource, std::string>> out{{r::FutureSessions{0}, "Every future session"}};
    for (auto& id : projects) out.emplace_back(r::Project{id}, "Project " + id);
    for (const auto& session : sessions) {
        const auto label = session.label();
        out.emplace_back(r::Session{session.facts.id}, label);
        for (std::size_t i = 0; i < session.turns.size(); ++i)
            out.emplace_back(r::Prompt{session.facts.id, session.turns[i].id},
                             std::format("{} › prompt {}: {}", label, i + 1, session.turns[i].preview));
    }
    for (const auto& record : parts_->grants->issued().value_or(std::vector<trust::IssuedRecord>{}))
        for (const auto& scope : record.revoked_ms ? std::vector<trust::Scope>{} : record.scopes.value_or(std::vector<trust::Scope>{}))
            if (const auto* folder = std::get_if<r::Folder>(&scope.resource)) folders.push_back(folder->path);
    sort_unique(folders);
    std::scoped_lock lock(parts_->mutex);
    if (std::ranges::any_of(parts_->added, [](const AddedProtocol& a) { return std::holds_alternative<r::Sandbox>(a.required.first); }))
        out.emplace_back(r::Sandbox{}, std::string(SANDBOX_LABEL));
    for (auto& path : folders) out.emplace_back(r::Folder{path}, "Folder " + path);
    out.insert(out.end(), parts_->resources.begin(), parts_->resources.end());
    return out;
}

void Node::add(AddedProtocol protocol) {
    std::scoped_lock lock(parts_->mutex);
    std::erase_if(parts_->added, [&](const AddedProtocol& known) { return known.label() == protocol.label(); });
    parts_->added.push_back(std::move(protocol));
}

Result<Stream> Node::open_stream(const NodeId& peer, std::string_view name, std::uint32_t version) {
    return open_added(*parts_, peer, std::format("{}/{}", name, version));
}

std::vector<NodeId> Node::granting_peers(const std::pair<trust::Resource, trust::Action>& required) const {
    const auto now = now_ms();
    std::vector<NodeId> granting, out;
    for (const auto& grant : grant_infos())
        if (grant.live_received(now) && std::ranges::any_of(grant.scopes, [&](const trust::Scope& s) {
                return s.resource == required.first && s.actions.contains(required.second);
            }))
            granting.push_back(grant.peer);
    for (const auto& peer : peers())
        if (peer.online && std::ranges::find(granting, peer.key) != granting.end()) out.push_back(peer.key);
    return out;
}

std::vector<SharedFolder> Node::shared_folders() const {
    const auto now = now_ms();
    std::vector<SharedFolder> out;
    for (const auto& grant : grant_infos()) {
        if (!grant.live_received(now)) continue;
        for (const auto& scope : grant.scopes) {
            const auto* folder = std::get_if<trust::resource::Folder>(&scope.resource);
            if (!folder) continue;
            const bool can_write = scope.actions.contains(trust::Action::write);
            auto it = std::ranges::find_if(out, [&](const SharedFolder& f) { return f.peer == grant.peer && f.path == folder->path; });
            if (it != out.end()) it->can_write |= can_write;
            else out.push_back({grant.peer, folder->path, can_write});
        }
    }
    std::ranges::sort(out, {}, [](const SharedFolder& f) { return std::pair{f.peer.to_string(), f.path}; });
    return out;
}

Result<std::vector<FolderEntry>> Node::list_folder(std::string_view peer, std::string_view folder, std::string_view path) {
    auto key = parse_key(peer);
    if (!key) return std::unexpected(key.error());
    return folder_list(*parts_, *key, folder, path);
}

Result<Bytes> Node::read_folder_file(std::string_view peer, std::string_view folder, std::string_view path) {
    auto key = parse_key(peer);
    if (!key) return std::unexpected(key.error());
    return folder_read(*parts_, *key, folder, path);
}

Result<> Node::write_folder_file(std::string_view peer, std::string_view folder, std::string_view path,
                                 std::span<const std::uint8_t> bytes) {
    auto key = parse_key(peer);
    if (!key) return std::unexpected(key.error());
    return folder_write(*parts_, *key, folder, path, bytes);
}

Result<std::vector<RemoteSession>> Node::list_remote(std::string_view peer) {
    auto key = parse_key(peer);
    if (!key) return std::unexpected(key.error());
    auto sessions = session_list(*parts_, *key);
    if (!sessions) return sessions;
    {
        std::scoped_lock lock(parts_->mutex);
        parts_->remote[*key] = *sessions;
    }
    parts_->changed();
    return sessions;
}

std::vector<RemoteSession> Node::remote_sessions() const {
    std::vector<RemoteSession> out;
    {
        std::scoped_lock lock(parts_->mutex);
        for (const auto& [_, sessions] : parts_->remote) out.insert(out.end(), sessions.begin(), sessions.end());
    }
    std::ranges::sort(out, [](const RemoteSession& a, const RemoteSession& b) {
        return a.created_ms != b.created_ms ? a.created_ms > b.created_ms : a.id < b.id;
    });
    return out;
}

Result<std::unique_ptr<RemoteView>> Node::open_remote(std::string_view peer, std::string_view session) {
    auto key = parse_key(peer);
    if (!key) return std::unexpected(key.error());
    return session_open(*parts_, *key, session);
}

Result<> Node::prompt_remote(std::string_view peer, std::string_view session, std::string_view text) {
    auto key = parse_key(peer);
    if (!key) return std::unexpected(key.error());
    return session_prompt(*parts_, *key, session, text);
}

Result<std::string> Node::fork_remote(std::string_view peer, std::string_view session) {
    if (!parts_->config.sessions) return fail(Errc::unsupported, "this node has no session store to fork into");
    auto view = open_remote(peer, session);
    if (!view) return std::unexpected(view.error());
    if (!(*view)->can(trust::Action::fork)) return fail(Errc::rejected, "the grant does not allow forking this session");
    auto new_id = std::format("{}-fork-{}", session, now_ms());
    if (auto forked = fork_into_store(*parts_, (*view)->patches(), new_id); !forked) return std::unexpected(forked.error());
    return new_id;
}

} // namespace loa::p2p
