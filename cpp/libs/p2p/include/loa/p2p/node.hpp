#pragma once

// The peer-to-peer node: pairing, peers, grants, remote sessions and folders, app-added protocols.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/core/dom.hpp"
#include "loa/trust/store.hpp"

namespace loa::bus {
class Authorize;
class SessionWriter;
class Bus;
class Store;
} // namespace loa::bus

namespace loa::p2p {

using loa::Result;
using NodeId = trust::PublicKey;                 // the ed25519 node key is the network address
using SocketAddr = std::string;                  // `1.2.3.4:5` or `[::1]:5`
using Bytes = std::vector<std::uint8_t>;

inline constexpr std::uint16_t DEFAULT_PORT = 31415;               // UDP and TCP
inline constexpr std::string_view SANDBOX_LABEL = "Sandbox on this node";  // how pickers name `resource::Sandbox`
inline constexpr std::chrono::milliseconds CALL_TIMEOUT{5000};    // one dial or control request
inline constexpr std::chrono::milliseconds QUIC_TIMEOUT{400};     // before TCP is tried
inline constexpr std::size_t EVENT_CAPACITY = 256;                // unread events per subscriber before it lags
inline constexpr std::uint64_t MAX_FOLDER_FILE = 16 * 1024 * 1024; // largest file read or written remotely
inline constexpr std::size_t PREVIEW_CHARS = 60;                  // prompt preview in grant pickers

enum class TransportKind { quic, relay, tcp };

// The writing half of a stream; `shutdown` ends the peer's reads.
class SendHalf {
  public:
    virtual ~SendHalf() = default;
    virtual Result<> write_all(std::span<const std::uint8_t> data) = 0;
    virtual Result<> shutdown() = 0;
};

class RecvHalf {
  public:
    virtual ~RecvHalf() = default;
    // Up to `buf.size()` bytes; 0 only at a clean end of stream.
    virtual Result<std::size_t> read(std::span<std::uint8_t> buf) = 0;
    // Exactly `buf.size()` bytes; an early end is an `io` error.
    Result<> read_exact(std::span<std::uint8_t> buf);
};

// One ordered, reliable bidirectional stream (QUIC stream, yamux stream or in-process pipe).
struct Stream {
    std::unique_ptr<SendHalf> send;
    std::unique_ptr<RecvHalf> recv;
};
// Two connected in-process streams.
[[nodiscard]] std::pair<Stream, Stream> duplex(std::size_t capacity);

// Only explicitly configured relays may carry peer traffic. Empty = off.
struct RelayConfig {
    std::string self_hosted;
    static RelayConfig off() { return {}; }
    static RelayConfig self_hosted_at(std::string url) { return {std::move(url)}; }
    friend bool operator==(const RelayConfig&, const RelayConfig&) = default;
};

// Whether an optional discovery source works here (`off`: turned off or not installed).
struct Availability {
    enum class State { off, active, failed };
    State state = State::off;
    std::string detail;
    friend bool operator==(const Availability&, const Availability&) = default;
};

enum class NearbySource { mdns, tailscale, incoming };
// A node seen but not saved as a peer.
struct NearbyPeer {
    NodeId key;
    std::optional<std::string> name;
    std::vector<SocketAddr> addresses;
    NearbySource source = NearbySource::mdns;
    std::int64_t seen_ms = 0;
    std::optional<std::string> app_version;
    std::vector<std::string> protocols; // labels it announced when it connected or answered a probe
    friend bool operator==(const NearbyPeer&, const NearbyPeer&) = default;
};

enum class DiscoverySource { manual, mdns, tailscale };
// A saved peer with what this node last observed about it.
struct PeerInfo {
    NodeId key;
    std::optional<std::string> name;
    std::vector<SocketAddr> addresses;
    DiscoverySource source = DiscoverySource::manual;
    bool online = false;
    std::optional<std::int64_t> last_seen_ms;
    std::optional<std::string> app_version;
    std::optional<TransportKind> transport; // of the last connection, while online
    std::optional<bool> shared_protocol;    // announced `omp/session/1`; none until seen
    std::vector<std::string> protocols;     // labels of its last hello
    friend bool operator==(const PeerInfo&, const PeerInfo&) = default;
};
// A key's first 5 bytes as lowercase hex, the default display name.
[[nodiscard]] std::string short_key(const NodeId& key);
// The protocol labels this node announces in its hello.
[[nodiscard]] std::vector<std::string> local_protocols();

// One prompt (`<turn>`) of a local session.
struct LocalTurn {
    core::NodeId id;
    std::string preview; // the start of the user's message
    friend bool operator==(const LocalTurn&, const LocalTurn&) = default;
};
// A session this node owns, as grants and peers see it.
struct LocalSession {
    trust::SessionFacts facts;
    std::string title;
    std::string harness;
    std::uint64_t last_seq = 0;
    std::vector<LocalTurn> turns;

    // None when the DOM has no root with an id and creation time.
    [[nodiscard]] static std::optional<LocalSession> from_dom(const core::Dom& dom);
    // The title, or the first prompt when the session has none yet.
    [[nodiscard]] std::string label() const;
    friend bool operator==(const LocalSession&, const LocalSession&) = default;
};
// This node's own sessions, which peers may view and drive (the app's library, or a bus).
class LocalSessions {
  public:
    virtual ~LocalSessions() = default;
    [[nodiscard]] virtual std::vector<LocalSession> sessions() const = 0;
    [[nodiscard]] virtual std::shared_ptr<bus::SessionWriter> writer(std::string_view id) const = 0;
};
// The sessions this node writes on a `bus::Bus`, newest first.
class BusSessions final : public LocalSessions {
  public:
    explicit BusSessions(std::shared_ptr<bus::Bus> bus) : bus_(std::move(bus)) {}
    [[nodiscard]] std::vector<LocalSession> sessions() const override;
    [[nodiscard]] std::shared_ptr<bus::SessionWriter> writer(std::string_view id) const override;

  private:
    std::shared_ptr<bus::Bus> bus_;
};

// A grant this node issued (`given`, `peer` = holder) or holds (`received`, `peer` = issuer).
enum class GrantDirection { given, received };
struct GrantInfo {
    trust::GrantId id;
    NodeId peer;
    GrantDirection direction = GrantDirection::given;
    std::vector<trust::Scope> scopes;
    std::optional<std::int64_t> until_ms;     // when a given grant ends
    std::optional<std::int64_t> expires_ms;   // a received grant's token expiry
    std::optional<std::int64_t> renews_at_ms; // and when it renews
    bool reshare = false;
    bool ended = false; // revoked here, or refused renewal by its issuer

    [[nodiscard]] bool live_received(std::int64_t now) const {
        return direction == GrantDirection::received && !ended && (!expires_ms || *expires_ms > now);
    }
    friend bool operator==(const GrantInfo&, const GrantInfo&) = default;
};

struct FolderEntry {
    std::string name;
    bool dir = false;
    std::uint64_t size = 0;
    friend bool operator==(const FolderEntry&, const FolderEntry&) = default;
};
// A folder of a peer this node's grants reach; `path` is absolute on the peer.
struct SharedFolder {
    NodeId peer;
    std::string path;
    bool can_write = false;
    friend bool operator==(const SharedFolder&, const SharedFolder&) = default;
};

// A session of a peer that this node's grants reach.
struct RemoteSession {
    NodeId peer;
    std::string id;
    std::string title; // empty unless the grant covers the whole session
    std::string harness;
    std::int64_t created_ms = 0;
    std::vector<trust::Action> actions;
    bool partial = false; // only some prompts are visible
    std::uint64_t last_seq = 0;
    friend bool operator==(const RemoteSession&, const RemoteSession&) = default;
};

// A drive request was applied as the owner's patch `source_seq`, or the owner moved past its base (`conflict`).
struct DriveOutcome {
    bool conflict = false;
    std::uint64_t seq = 0; // applied: the patch; conflict: the owner's current seq
    friend bool operator==(const DriveOutcome&, const DriveOutcome&) = default;
};

// A live, read-only mirror of a peer's session, following the owner until closed.
class RemoteView {
  public:
    struct Shared;
    RemoteView(NodeId peer, std::string session, std::vector<trust::Action> actions,
               std::shared_ptr<bus::SessionWriter> writer, std::shared_ptr<Shared> shared);
    RemoteView(const RemoteView&) = delete;
    RemoteView& operator=(const RemoteView&) = delete;
    ~RemoteView();

    [[nodiscard]] const NodeId& peer() const noexcept { return peer_; }
    [[nodiscard]] const std::string& session() const noexcept { return session_; }
    // The mirror: subscribe to it like any session. It takes no local commits.
    [[nodiscard]] const std::shared_ptr<bus::SessionWriter>& writer() const noexcept { return writer_; }
    // What the grants allow on the whole session.
    [[nodiscard]] const std::vector<trust::Action>& actions() const noexcept { return actions_; }
    [[nodiscard]] bool can(trust::Action action) const;
    // The owner's sequence this view has caught up with; the base of drive requests.
    [[nodiscard]] std::uint64_t source_seq() const;
    // Why the view stopped following the owner, once it has.
    [[nodiscard]] std::optional<std::string> ended() const;
    // The mirror's patches from 1, for forking.
    [[nodiscard]] std::vector<core::Patch> patches() const;
    // Asks the owner to apply `draft` (written against this view) on owner state `base_seq` (default: seen).
    Result<DriveOutcome> drive(core::Draft draft, std::optional<std::uint64_t> base_seq = std::nullopt);
    // Asks the owner's harness to run `text` in this session.
    Result<> prompt(std::string_view text);
    // Answers a waiting decision (its id in this view) on the owner, as this node (needs drive).
    Result<> answer(core::NodeId decision, std::vector<std::string> values, std::optional<std::string> reason);

  private:
    NodeId peer_;
    std::string session_;
    std::vector<trust::Action> actions_;
    std::shared_ptr<bus::SessionWriter> writer_;
    std::shared_ptr<Shared> shared_;
};

// A protocol the app serves to peers proving a grant for `required`; one `serve` call per stream.
struct AddedProtocol {
    std::string name;
    std::uint32_t version = 0;
    std::pair<trust::Resource, trust::Action> required;
    std::function<void(const NodeId& peer, Stream stream)> serve;
    // The exact protocol label, `<name>/<version>`.
    [[nodiscard]] std::string label() const { return name + "/" + std::to_string(version); }
};

// A peer asked this node's harness to run a prompt, or answered a waiting decision, in one of its sessions.
struct PromptRequested {
    NodeId peer;
    std::string session;
    std::string text;
    friend bool operator==(const PromptRequested&, const PromptRequested&) = default;
};
struct AnswerRequested {
    NodeId peer;
    std::string session;
    core::NodeId decision;
    std::vector<std::string> values;
    std::optional<std::string> reason;
    friend bool operator==(const AnswerRequested&, const AnswerRequested&) = default;
};
namespace node_event {
struct Changed { // peers, grants, status or remote sessions changed
    friend bool operator==(const Changed&, const Changed&) = default;
};
} // namespace node_event
using NodeEvent = std::variant<node_event::Changed, PromptRequested, AnswerRequested>;

// One subscriber of a node's events.
class NodeEvents {
  public:
    struct Queue {
        std::mutex mutex;
        std::condition_variable ready;
        std::deque<NodeEvent> events;
        std::uint64_t lagged = 0; // dropped since the last `recv` because the queue was full
    };
    explicit NodeEvents(std::shared_ptr<Queue> queue) : queue_(std::move(queue)) {}
    // The next event, or how many were skipped after falling behind; none on timeout.
    [[nodiscard]] std::optional<std::expected<NodeEvent, std::uint64_t>> recv(std::chrono::milliseconds timeout);
    [[nodiscard]] std::optional<std::expected<NodeEvent, std::uint64_t>> try_recv() { return recv(std::chrono::milliseconds(0)); }

  private:
    std::shared_ptr<Queue> queue_;
};

// Default directory of the node's stores inside the app data directory.
[[nodiscard]] inline std::filesystem::path data_dir(const std::filesystem::path& app_data) { return app_data / "node"; }

struct NodeConfig {
    std::filesystem::path data_dir; // `peers.sqlite` (and with `Node::open`, `grants.sqlite`)
    SocketAddr bind;                // UDP and TCP; port 0 picks free ports
    RelayConfig relay;
    bool mdns = true;
    std::optional<std::filesystem::path> tailscale; // the executable; none when not installed or off
    std::string name;                               // the name peers see
    std::string app_version;
    std::chrono::milliseconds presence_interval{30'000}; // peer probes and grant renewal
    std::int64_t renew_margin_ms = 3 * 60'000;           // held grants renew this long before they expire
    std::shared_ptr<const bus::Store> sessions;          // where forks of peers' sessions go; null disables forking

    // `0.0.0.0:DEFAULT_PORT`, relay off, mDNS on, `tailscale` from `PATH`, presence every 30 s, renewal 3 min early.
    [[nodiscard]] static NodeConfig make(std::filesystem::path data_dir, std::string name, std::string app_version);
};

namespace endpoint {
struct Stopped {
    friend bool operator==(const Stopped&, const Stopped&) = default;
};
struct Starting {
    friend bool operator==(const Starting&, const Starting&) = default;
};
struct Listening {
    std::vector<SocketAddr> udp;
    SocketAddr tcp;
    friend bool operator==(const Listening&, const Listening&) = default;
};
struct Failed {
    std::string error;
    friend bool operator==(const Failed&, const Failed&) = default;
};
} // namespace endpoint
using Endpoint = std::variant<endpoint::Stopped, endpoint::Starting, endpoint::Listening, endpoint::Failed>;

struct NodeStatus {
    NodeId key;
    std::string name;
    std::string app_version;
    trust::KeySource key_source;
    Endpoint endpoint;
    Availability mdns;
    Availability tailscale;
};

struct Parts; // the node's internals, shared with its background threads and protocol handlers

// The running node. Hold it in a `std::shared_ptr`.
class Node : public std::enable_shared_from_this<Node> {
  public:
    // Opens `grants.sqlite` and `peers.sqlite` under `config.data_dir`. Nothing touches the network until `start`.
    [[nodiscard]] static Result<std::shared_ptr<Node>> open(NodeConfig config, const trust::NodeIdentity& identity,
                                                            trust::KeySource key_source,
                                                            std::shared_ptr<LocalSessions> sessions);
    // `open` over the app's grant store (whose identity is the node's), shared with whatever else checks grants.
    [[nodiscard]] static Result<std::shared_ptr<Node>> open_with_grants(NodeConfig config, trust::KeySource key_source,
                                                                        std::shared_ptr<LocalSessions> sessions,
                                                                        std::shared_ptr<trust::Store> grants);
    ~Node();

    [[nodiscard]] const NodeConfig& config() const noexcept;
    [[nodiscard]] const NodeId& key() const noexcept;
    [[nodiscard]] NodeStatus status() const;
    // The `Authorize` every session writer this node owns must use: drive grants on the draft's target.
    [[nodiscard]] std::shared_ptr<bus::Authorize> authorizer() const;
    [[nodiscard]] const std::shared_ptr<trust::Store>& grant_store() const noexcept;
    [[nodiscard]] NodeEvents events();

    // Binds QUIC and TCP and starts discovery, presence and renewal; a running node does nothing.
    Result<> start();
    // Stops discovery and closes the endpoint.
    void stop();

    // 64 hex or 52 base32 characters, or the Biscuit form `ed25519/<hex>`.
    [[nodiscard]] static Result<NodeId> parse_key(std::string_view text);

    // Saves a peer, with an optional `host[:port]` to reach it, then probes it.
    Result<> add_peer(std::string_view key, std::optional<std::string_view> address = std::nullopt);
    // Saves a node found on the LAN, the tailnet or that connected here.
    Result<> add_nearby(std::string_view key);
    Result<> rename_peer(std::string_view key, std::string_view name);
    // Forgets a peer. Grants given to it stay until revoked.
    Result<> remove_peer(std::string_view key);
    [[nodiscard]] std::vector<PeerInfo> peers() const;
    [[nodiscard]] std::vector<NearbyPeer> nearby() const;
    // The user's name for a peer, its own, or the start of its key.
    [[nodiscard]] std::string peer_name(const NodeId& key) const;
    // Probes every saved peer, refreshing what each shares and delivering waiting grants.
    void refresh_presence();
    Result<std::size_t> scan_tailscale();

    Result<trust::GrantId> issue_grant(std::string_view holder, std::vector<trust::Scope> scopes,
                                       std::optional<std::int64_t> until_ms, bool reshare);
    // Moves the end of a grant this node issued and sends the holder a fresh token.
    Result<> renew_grant(const trust::GrantId& id, std::optional<std::int64_t> until_ms);
    // Revokes a grant this node issued and tells its holder.
    Result<> revoke_grant(const trust::GrantId& id);
    // Renews held grants that expire within the renewal margin.
    std::vector<trust::RenewOutcome> renew_due();
    // Grants this node issued, then grants it holds.
    [[nodiscard]] std::vector<GrantInfo> grant_infos() const;

    // Resources the app adds to grant pickers (SSH hosts, surfaces), and every pickable resource with its label.
    void set_resources(std::vector<std::pair<trust::Resource, std::string>> resources);
    [[nodiscard]] std::vector<std::pair<trust::Resource, std::string>> resources() const;

    // Serves `protocol` from the next `start`; replaces one with the same label.
    void add(AddedProtocol protocol);
    // A stream on `name/version` to `peer` past the grant handshake.
    Result<Stream> open_stream(const NodeId& peer, std::string_view name, std::uint32_t version);
    // Online peers whose live grants to this node cover `required`.
    [[nodiscard]] std::vector<NodeId> granting_peers(const std::pair<trust::Resource, trust::Action>& required) const;

    // Peers' folders this node's live grants reach.
    [[nodiscard]] std::vector<SharedFolder> shared_folders() const;
    Result<std::vector<FolderEntry>> list_folder(std::string_view peer, std::string_view folder, std::string_view path);
    Result<Bytes> read_folder_file(std::string_view peer, std::string_view folder, std::string_view path);
    Result<> write_folder_file(std::string_view peer, std::string_view folder, std::string_view path,
                               std::span<const std::uint8_t> bytes);

    // Sessions of `peer` this node's grants reach, asked over the network.
    Result<std::vector<RemoteSession>> list_remote(std::string_view peer);
    // Every peer session last listed, newest first.
    [[nodiscard]] std::vector<RemoteSession> remote_sessions() const;
    Result<std::unique_ptr<RemoteView>> open_remote(std::string_view peer, std::string_view session);
    Result<> prompt_remote(std::string_view peer, std::string_view session, std::string_view text);
    // Copies a peer's session, as far as the grant shows it, into a new session this node owns (needs fork).
    Result<std::string> fork_remote(std::string_view peer, std::string_view session);

  private:
    explicit Node(std::shared_ptr<Parts> parts) : parts_(std::move(parts)) {}
    void probe(const NodeId& peer);
    std::shared_ptr<Parts> parts_;
};

// Keeps app-added protocols across node restarts: the current node and every later one serve them.
template <class N>
class NodeSlot {
  public:
    [[nodiscard]] std::shared_ptr<N> get() const {
        std::scoped_lock lock(state_->mutex);
        return state_->node;
    }
    void set(std::shared_ptr<N> node) {
        std::scoped_lock lock(state_->mutex);
        if (node)
            for (const auto& added : state_->added) node->add(added);
        state_->node = std::move(node);
    }
    void add_protocol(AddedProtocol protocol) {
        std::scoped_lock lock(state_->mutex);
        if (state_->node) state_->node->add(protocol);
        std::erase_if(state_->added, [&](const AddedProtocol& a) { return a.label() == protocol.label(); });
        state_->added.push_back(std::move(protocol));
    }

  private:
    struct State {
        std::mutex mutex;
        std::shared_ptr<N> node;
        std::vector<AddedProtocol> added;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>(); // copies share one slot
};

} // namespace loa::p2p
