#pragma once

// The node's private parts: transports, peers, discovery, grant checks and the protocol handlers.

#include <set>
#include <thread>
#include <type_traits>

#include "loa/bus/writer.hpp"
#include "loa/p2p/node.hpp"
#include "loa/runtime/db.hpp"

namespace loa::p2p {

// ---- errors: internals throw `Error`; `guard` turns it back into a `Result` ----

[[noreturn]] inline void raise(Errc code, std::string message) { throw Error(code, std::move(message)); }
template <class T>
T must(Result<T> r) {
    if (!r) throw std::move(r.error());
    return std::move(*r);
}
inline void must(Result<> r) {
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
    } catch (Error& e) {
        return std::unexpected(std::move(e));
    }
}

// ---- transports (transport.cpp, quic.cpp, relay.cpp, mux.cpp) ----

// A connection to one peer on one protocol label.
class Conn {
  public:
    virtual ~Conn() = default;
    [[nodiscard]] virtual NodeId remote() const = 0; // proven during the handshake
    [[nodiscard]] virtual std::string alpn() const = 0;
    [[nodiscard]] virtual TransportKind kind() const = 0;
    virtual Result<Stream> open_stream() = 0;
    virtual Result<Stream> accept_stream() = 0;
    virtual void close(std::uint32_t code, std::string_view reason) = 0;
    virtual std::string closed() = 0; // blocks until either side closed; the reason
};
using Connection = std::shared_ptr<Conn>;

inline constexpr std::uint32_t CLOSE_WRONG_PEER = 0x403; // the dialed node proved a different key
inline constexpr std::uint32_t CLOSE_NO_HANDLER = 0x404; // no handler serves the negotiated label

// Accepted connections, on their own thread.
using Accept = std::function<void(Connection)>;

class Quic;
class Tcp;
// One UDP endpoint (QUIC, through the relay when configured) and one TCP+TLS listener, keyed by the node seed.
class Net {
  public:
    [[nodiscard]] static Result<std::unique_ptr<Net>> start(const std::array<std::uint8_t, 32>& seed, const SocketAddr& bind,
                                                            const RelayConfig& relay, std::vector<std::string> alpns,
                                                            Accept accept);
    ~Net();
    // QUIC for `QUIC_TIMEOUT`, then TCP, on `hints`; the handshake must prove `peer`.
    Result<Connection> dial(const NodeId& peer, std::span<const SocketAddr> hints, std::string_view alpn) const;
    // TCP to whatever node answers at `addr`, for probing addresses learned without a key.
    Result<Connection> dial_any(const SocketAddr& addr, std::string_view alpn) const;
    [[nodiscard]] std::vector<SocketAddr> udp_addrs() const;
    [[nodiscard]] SocketAddr tcp_addr() const;
    void close();

  private:
    Net(std::shared_ptr<Quic> quic, std::shared_ptr<Tcp> tcp) : quic_(std::move(quic)), tcp_(std::move(tcp)) {}
    std::shared_ptr<Quic> quic_;
    std::shared_ptr<Tcp> tcp_;
};
[[nodiscard]] Result<> check_alpn(const NodeId& peer, std::string_view asked, std::string_view got);

// A byte pipe yamux runs over (a TLS socket).
class Socket {
  public:
    virtual ~Socket() = default;
    virtual Result<std::size_t> read(std::span<std::uint8_t> buf) = 0; // 0 at end of stream
    virtual Result<> write_all(std::span<const std::uint8_t> data) = 0;
    virtual void shutdown() = 0; // ends both directions and wakes a blocked `read`
};
// One yamux session over `socket`: client streams odd, server even.
class Mux {
  public:
    struct Impl;
    static std::shared_ptr<Mux> start(std::shared_ptr<Socket> socket, bool client);
    ~Mux();
    Result<Stream> open();
    Result<Stream> accept();      // fails once the connection ended
    void close(std::string reason); // go-away, then shut the socket
    std::string closed();

  private:
    explicit Mux(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
    std::shared_ptr<Impl> impl_;
};

// ---- discovery (discovery.cpp) ----

// `found` first, then the `old` ones it lacks unless `replace`; `old` when `found` is empty.
[[nodiscard]] std::vector<SocketAddr> merge_addresses(std::span<const SocketAddr> old, std::vector<SocketAddr> found,
                                                      bool replace);
// Folds a later sighting in: mDNS replaces addresses, the others add to them.
void merge(NearbyPeer& into, NearbyPeer seen);
// `host[:port]` (port defaults to `DEFAULT_PORT`) resolved to distinct `ip:port` texts.
[[nodiscard]] Result<std::vector<SocketAddr>> resolve(std::string_view address, std::uint16_t default_port = DEFAULT_PORT);
[[nodiscard]] std::uint16_t port_of(std::string_view addr);

// One DNS-SD service instance of `_loa._udp.local.`.
inline constexpr std::string_view MDNS_SERVICE_TYPE = "_loa._udp.local.";
struct ServiceRecord {
    std::string ty_domain, fullname, hostname;
    std::uint16_t port = 0;
    std::vector<std::pair<std::string, std::string>> txt;
    std::vector<std::string> addresses; // resolved IPs
};
// A resolved announcement as a nearby node; none when incomplete.
[[nodiscard]] std::optional<NearbyPeer> parse_service(const ServiceRecord& service);
// Announces this node and browses the LAN.
class Mdns {
  public:
    struct Impl;
    static Result<std::unique_ptr<Mdns>> start(const NodeId& node, std::uint16_t udp_port, std::uint16_t tcp_port,
                                               const std::string& name);
    ~Mdns();
    std::optional<NearbyPeer> next(); // blocks for the next node found; none once stopped
    void stop();                      // the goodbye goes out on destruction

  private:
    explicit Mdns(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
// Proves which node answers at an address.
using NodeProbe = std::function<std::optional<NodeId>(const SocketAddr& address)>;
// The DNS names of the tailnet peers not known to be offline.
[[nodiscard]] Result<std::vector<std::string>> parse_tailscale_status(std::string_view json);
// One scan of the tailnet (`tailscale status --json`): the machines that a probe on `port` proves.
[[nodiscard]] Result<std::vector<NearbyPeer>> scan_tailnet(const std::filesystem::path& executable, std::uint16_t port,
                                                           const NodeProbe& probe);

// ---- peers (peers.cpp): saved peers in `peers.sqlite`, nearby nodes and live sightings in memory ----

class Peers {
  public:
    [[nodiscard]] static Result<std::unique_ptr<Peers>> open(const std::filesystem::path& path);
    // Saves or refreshes a peer and drops it from nearby; a missing name or empty addresses keep what was saved.
    Result<> save(const NodeId& key, std::optional<std::string> name, std::span<const SocketAddr> addresses,
                  DiscoverySource source);
    Result<> save_nearby(const NodeId& key);
    [[nodiscard]] std::vector<PeerInfo> list() const;
    [[nodiscard]] std::vector<NearbyPeer> nearby() const;
    bool rename(const NodeId& key, std::string_view name);
    bool remove(const NodeId& key);
    void offline(const NodeId& key);
    void clear_transports();
    [[nodiscard]] std::string name(const NodeId& key) const;
    [[nodiscard]] std::vector<SocketAddr> hints(const NodeId& key) const;
    // A discovered node: a saved one gets its new addresses, any other is nearby.
    void found(NearbyPeer peer);
    // What a connection's hello showed: app version, name and protocol labels.
    void observe(const NodeId& peer, const std::string& app_version, const std::string& name,
                 std::vector<std::string> labels, TransportKind kind);

  private:
    explicit Peers(runtime::Db db) : db_(std::move(db)) {}
    [[nodiscard]] std::optional<PeerInfo> lookup(const NodeId& key) const;
    mutable std::mutex mutex_;
    mutable runtime::Db db_;
    std::map<NodeId, NearbyPeer> nearby_;
    std::map<NodeId, TransportKind> transports_;
    std::map<NodeId, std::vector<std::string>> protocols_;
};

// ---- grants a peer proved on this connection (protocols.cpp) ----

// The session actions a grant can carry, strongest last.
inline constexpr trust::Action SESSION_ACTIONS[4] = {trust::Action::view, trust::Action::fork, trust::Action::suggest,
                                                     trust::Action::drive};

class GrantAccess final : public bus::Authorize {
  public:
    explicit GrantAccess(std::shared_ptr<const trust::Store> store) : store_(std::move(store)) {}
    // Proven grants neither expired nor revoked at `now`.
    [[nodiscard]] std::vector<trust::VerifiedGrant> live(const NodeId& peer, std::int64_t now) const;
    [[nodiscard]] bool allows(const NodeId& peer, const trust::Request& request) const;
    void set(const NodeId& peer, std::vector<trust::VerifiedGrant> grants);
    [[nodiscard]] std::vector<trust::Action> session_actions(const NodeId& peer, const trust::SessionFacts& facts) const;
    // `action` on the session, or on the turn `node` is in.
    [[nodiscard]] bool allows_in(const NodeId& peer, const core::Dom& dom, trust::Action action,
                                 std::optional<core::NodeId> node) const;
    // Whether `peer` proved `action` on a non-session `resource` (sandbox, SSH, surface, folder).
    [[nodiscard]] bool covers(const NodeId& peer, const trust::Resource& resource, trust::Action action) const;
    [[nodiscard]] std::expected<void, bus::Denied> authorize(const bus::SessionId& session, const bus::NodeKey& requester,
                                                             const core::Draft& draft, const core::Dom& dom) const override;

  private:
    std::shared_ptr<const trust::Store> store_;
    mutable std::mutex mutex_;
    std::map<NodeId, std::vector<trust::VerifiedGrant>> held_;
};
// The element a draft acts on.
[[nodiscard]] core::NodeId target(const core::Draft& draft);

// ---- the node's state, shared with handlers and background threads ----

struct Parts {
    NodeConfig config;
    std::shared_ptr<trust::Store> grants;
    std::shared_ptr<GrantAccess> access;
    std::unique_ptr<Peers> peers;
    std::shared_ptr<LocalSessions> sessions;

    mutable std::mutex mutex; // guards everything below
    NodeStatus status;
    std::vector<std::pair<trust::Resource, std::string>> resources;
    std::vector<AddedProtocol> added;
    std::map<NodeId, std::vector<RemoteSession>> remote;
    std::set<trust::GrantId> undelivered; // issued while the holder was unreachable
    std::shared_ptr<Net> net;
    std::vector<std::weak_ptr<NodeEvents::Queue>> subscribers;
    struct Tasks;
    std::shared_ptr<Tasks> tasks;
    std::mutex lifecycle; // serializes start and stop

    [[nodiscard]] const NodeId& key() const { return grants->key(); }
    void emit(NodeEvent event);
    void changed() { emit(node_event::Changed{}); }
    // A connection to `peer` on `alpn`, on its address hints, within `CALL_TIMEOUT`.
    Result<Connection> dial(const NodeId& peer, std::string_view alpn);
    Result<Connection> dial_any(const SocketAddr& addr, std::string_view alpn);
};

// ---- protocols (protocols.cpp, session.cpp): owner side `serve_*`, requester side the rest ----

// One row of the dispatch table: what serves a stream accepted on the label.
struct Protocol {
    std::string label;
    std::function<Result<>(Parts&, const Connection&, Stream)> serve;
};
[[nodiscard]] std::vector<Protocol> protocols(const std::vector<AddedProtocol>& added);

// Control: hello, presence, grant delivery/renewal/revocation. `Errc::rejected` = the peer refused.
enum class ControlKind { presence, deliver, renew, revoke };
Result<Bytes> control_call(Parts& parts, const NodeId& peer, ControlKind kind, Bytes payload = {});
Result<Bytes> control_call_on(Parts& parts, const Connection& conn, ControlKind kind, Bytes payload = {});
// Proves which node answers at `address` with a control handshake over TCP.
[[nodiscard]] NodeProbe prober(std::weak_ptr<Parts> parts);

// Owner side of the grant handshake: challenges `peer` and records what it proves. Requester side: answers it.
Result<> challenge(Parts& parts, const NodeId& peer, Stream& stream);
Result<> present(Parts& parts, const NodeId& peer, Stream& stream);

Result<std::vector<FolderEntry>> folder_list(Parts& parts, const NodeId& peer, std::string_view folder, std::string_view path);
Result<Bytes> folder_read(Parts& parts, const NodeId& peer, std::string_view folder, std::string_view path);
Result<> folder_write(Parts& parts, const NodeId& peer, std::string_view folder, std::string_view path,
                      std::span<const std::uint8_t> bytes);
Result<Stream> open_added(Parts& parts, const NodeId& peer, std::string_view label);

Result<> serve_session(Parts& parts, const Connection& conn, Stream stream);
Result<std::vector<RemoteSession>> session_list(Parts& parts, const NodeId& peer);
Result<> session_prompt(Parts& parts, const NodeId& peer, std::string_view session, std::string_view text);
Result<std::unique_ptr<RemoteView>> session_open(Parts& parts, const NodeId& peer, std::string_view session);
// Copies mirrored `patches` into a new journal in `config.sessions`, re-rooted as a fork owned by this node.
Result<> fork_into_store(const Parts& parts, std::span<const core::Patch> patches, std::string_view new_id);

} // namespace loa::p2p
