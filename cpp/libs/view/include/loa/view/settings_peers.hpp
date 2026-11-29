#pragma once

// The Peers panel: this node, its peers and the nodes seen nearby, grants given and received,
// and the sessions and folders peers share with this node. Tokens, keys and the network stay
// with the app.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

#include "loa/core/value.hpp"
#include "loa/view/version.hpp"

namespace loa::view::settings::peers {

// A version's major, minor and patch.
using VersionParts = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;

enum class Discovery : std::uint8_t { Lan, Tailscale, AddedByKey, Incoming };
enum class Presence : std::uint8_t { Online, Offline };
// The route of the connection in use; `None` when there is none.
enum class Transport : std::uint8_t { Direct, Relay, TcpFallback, None };
// A peer's app version against this one; protocol compatibility is reported apart.
enum class VersionRelation : std::uint8_t { Behind, Ahead, Current, Unknown };

// A peer, or a node seen nearby. `shared_protocol` is `std::nullopt` until the app talked to it.
struct Peer {
    std::string key;
    std::string name;
    Discovery discovery = Discovery::Lan;
    Presence presence = Presence::Offline;
    std::optional<std::uint64_t> last_seen;
    Transport transport = Transport::None;
    std::string app_version;
    std::optional<bool> shared_protocol;

    // The first 12 characters of the key; copying takes the whole key.
    [[nodiscard]] std::string_view short_key() const noexcept;
    // Compares major, minor and patch with `local`, ignoring a `v` prefix, pre-release and build parts.
    [[nodiscard]] VersionRelation version_relation(std::string_view local) const;
    // The app version's major, minor and patch, for sorting; `std::nullopt` when it doesn't parse.
    [[nodiscard]] std::optional<VersionParts> version() const;
    // When the peer was last seen, against the app's clock `now` (seconds).
    [[nodiscard]] std::string last_seen_text(std::uint64_t now) const;

    friend bool operator==(const Peer&, const Peer&) = default;
};

// This node: where its key lives (e.g. "OS keychain"), the endpoint's state (e.g.
// "UDP 0.0.0.0:31415 · TCP 0.0.0.0:31415"), LAN (mDNS) and tailnet discovery.
LOA_VIEW_RECORD(NodeCard, std::string key; std::string name; std::string key_source; std::string endpoint;
                bool endpoint_ok = false; std::string lan; bool lan_ok = false; std::string tailscale;
                bool tailscale_ok = false; bool tailscale_available = false);

// A peer's session this node's grants reach; `title` is the session id when the grant hides it,
// `access` what the grants allow (e.g. "view, drive").
LOA_VIEW_RECORD(RemoteItem, std::string peer_key; std::string peer_name; std::string session; std::string title;
                std::string harness; std::string access; bool can_drive = false; bool can_fork = false; bool online = false);

// A peer's folder (its path on the peer) this node's grants reach.
LOA_VIEW_RECORD(SharedFolderItem, std::string peer_key; std::string peer_name; std::string path; bool can_write = false;
                bool online = false);

enum class GrantScope : std::uint8_t { Session, Prompt, Project, FutureSessions, SshHost, Surface, Sandbox, Folder };

LOA_VIEW_RECORD(ResourceChoice, std::string id; std::string label; GrantScope scope = GrantScope::Session);

// A granted resource; a prompt can also cover every future session.
LOA_VIEW_RECORD(GrantResource, std::string id; std::string label; GrantScope scope = GrantScope::Session;
                bool future_sessions = false);

enum class Permission : std::uint8_t { View, Suggest, Drive, Fork };

// Surfaces are viewed or driven (input); SSH hosts and folders read (view) or also written, and
// on SSH run (drive); a sandbox only runs tasks (drive).
[[nodiscard]] bool allowed_for(Permission permission, GrantScope scope) noexcept;

enum class GrantDirection : std::uint8_t { Given, Received };

// A grant between this node and one peer. `expires_at` `std::nullopt` renews until revoked;
// `ended` is revoked by this node or refused renewal by its issuer.
struct Grant {
    std::string id;
    std::string peer_key;
    GrantDirection direction = GrantDirection::Given;
    GrantResource resource;
    Permission permission = Permission::Fork;
    std::optional<std::uint64_t> expires_at;
    std::optional<std::uint64_t> renews_at;
    bool reshare = false;
    bool ended = false;

    // The expiry and the time to the next renewal against the app's clock `now` (seconds).
    [[nodiscard]] std::string expiry_text(std::uint64_t now) const;

    friend bool operator==(const Grant&, const Grant&) = default;
};

// A validated request for the app's grant issuer.
LOA_VIEW_RECORD(GrantInput, std::string peer_key; GrantResource resource; Permission permission = Permission::Fork;
                std::uint64_t ttl_seconds = 0; bool reshare = false);

// The app's snapshot; `now` is the UTC instant in seconds, refreshed to update countdowns.
LOA_VIEW_RECORD(Data, NodeCard node; std::vector<Peer> peers; std::vector<Peer> nearby; std::vector<Grant> grants;
                std::vector<ResourceChoice> resources; std::vector<RemoteItem> remote_sessions;
                std::vector<SharedFolderItem> shared_folders; std::string local_version; std::uint64_t now = 0);

// `RenewGrant` extends a given grant by its original duration and resends it; `Refresh` probes
// every peer; `OpenRemote` opens a peer's session, `ForkRemote` copies it into a new local one.
namespace intent {
LOA_VIEW_RECORD(ValidateKey, std::string key);
LOA_VIEW_RECORD(AddPeer, std::string key; std::optional<std::string> address);
LOA_VIEW_RECORD(AddDiscovered, std::string key);
LOA_VIEW_RECORD(CopyKey, std::string key);
LOA_VIEW_RECORD(RemovePeer, std::string key);
LOA_VIEW_RECORD(RenamePeer, std::string key; std::string name);
LOA_VIEW_RECORD(CreateGrant, GrantInput input);
LOA_VIEW_RECORD(RevokeGrant, std::string id);
LOA_VIEW_RECORD(RenewGrant, std::string id);
LOA_VIEW_RECORD(Refresh);
LOA_VIEW_RECORD(ScanTailscale);
LOA_VIEW_RECORD(OpenRemote, std::string peer; std::string session);
LOA_VIEW_RECORD(ForkRemote, std::string peer; std::string session);
LOA_VIEW_RECORD(BrowseFolder, std::string peer; std::string folder);
} // namespace intent

using Intent = std::variant<intent::ValidateKey, intent::AddPeer, intent::AddDiscovered, intent::CopyKey,
                            intent::RemovePeer, intent::RenamePeer, intent::CreateGrant, intent::RevokeGrant,
                            intent::RenewGrant, intent::Refresh, intent::ScanTailscale, intent::OpenRemote,
                            intent::ForkRemote, intent::BrowseFolder>;

} // namespace loa::view::settings::peers

namespace loa::core {
template <>
struct StrEnum<loa::view::settings::peers::Discovery> {
    static constexpr std::array<std::string_view, 4> values{"LAN (mDNS)", "Tailscale", "Added by key", "Connected to this node"};
};
template <>
struct StrEnum<loa::view::settings::peers::Presence> {
    static constexpr std::array<std::string_view, 2> values{"online", "offline"};
};
template <>
struct StrEnum<loa::view::settings::peers::Transport> {
    static constexpr std::array<std::string_view, 4> values{"direct", "relay", "TCP fallback", "disconnected"};
};
template <>
struct StrEnum<loa::view::settings::peers::VersionRelation> {
    static constexpr std::array<std::string_view, 4> values{"behind", "ahead", "current", "version unknown"};
};
template <>
struct StrEnum<loa::view::settings::peers::Permission> {
    static constexpr std::array<std::string_view, 4> values{"view", "suggest", "drive", "fork"};
};
template <>
struct StrEnum<loa::view::settings::peers::GrantDirection> {
    static constexpr std::array<std::string_view, 2> values{"Given", "Received"};
};
} // namespace loa::core
