#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "loa/p2p/error.hpp"
#include "loa/p2p/transport.hpp"

namespace loa::p2p {

// Whether an optional discovery source works here.
struct Availability {
    // `off`: turned off, or its tool isn't installed.
    enum class State { off, active, failed };
    State state = State::off;
    std::string detail;
    friend bool operator==(const Availability&, const Availability&) = default;
};

// How an unsaved node became known.
enum class NearbySource { mdns, tailscale, incoming };

// A node seen but not saved as a peer.
struct NearbyPeer {
    NodeId key;
    std::optional<std::string> name;
    std::vector<SocketAddr> addresses;
    NearbySource source = NearbySource::mdns;
    std::int64_t seen_ms = 0;
    std::optional<std::string> app_version;
    // The protocol labels it announced, when it connected or answered a probe.
    std::vector<std::string> protocols;

    // Seen now.
    static NearbyPeer make(NodeId key, NearbySource source, std::optional<std::string> name,
                           std::vector<SocketAddr> addresses);
    // Folds a later sighting in: mDNS replaces addresses, the others add to them.
    void merge(NearbyPeer seen);

    friend bool operator==(const NearbyPeer&, const NearbyPeer&) = default;
};

// `found` first, then the `old` ones it lacks unless `replace`; `old` when `found` is empty.
[[nodiscard]] std::vector<SocketAddr> merge_addresses(std::span<const SocketAddr> old, std::vector<SocketAddr> found,
                                                      bool replace);

// Resolves `host` to distinct `ip:port` texts; the error is the resolver's message.
[[nodiscard]] std::expected<std::vector<SocketAddr>, std::string> lookup_host(const std::string& host,
                                                                            std::uint16_t port);

inline constexpr std::string_view MDNS_SERVICE_TYPE = "_loa._udp.local.";

// One DNS-SD service instance: what is announced and what a browse resolves.
struct ServiceRecord {
    std::string ty_domain;  // "_loa._udp.local."
    std::string fullname;   // "<instance>.<ty_domain>"
    std::string hostname;   // "<instance>.local."
    std::uint16_t port = 0; // SRV port (UDP)
    std::vector<std::pair<std::string, std::string>> txt;
    // Resolved IPs in display form ("1.2.3.4", "fe80::1").
    std::vector<std::string> addresses;

    [[nodiscard]] const std::string* property(std::string_view key) const;
};

// What a node announces about itself.
struct Announce {
    NodeId node;
    std::uint16_t udp_port = 0;
    std::uint16_t tcp_port = 0;
    std::string name;

    // The service record, without starting multicast; zero ports are refused.
    [[nodiscard]] Result<ServiceRecord> info() const;
    friend bool operator==(const Announce&, const Announce&) = default;
};

// A resolved announcement as a nearby node; `nullopt` when incomplete.
[[nodiscard]] std::optional<NearbyPeer> parse_service(const ServiceRecord& service);

// Announces this node and browses the LAN.
class Mdns {
  public:
    static Result<std::unique_ptr<Mdns>> start(const Announce& announce);
    ~Mdns();

    // Blocks for the next node found; `nullopt` once stopped.
    std::optional<NearbyPeer> next();
    // Stops browsing: a blocked `next` returns `nullopt` soon after. The goodbye goes out on destruction.
    void stop();

    struct Impl;

  private:
    explicit Mdns(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Proves which node answers at an address; a bare TCP connect never does.
using NodeProbe = std::function<std::optional<NodeId>(const SocketAddr& address)>;

// The DNS names of the peers not known to be offline; malformed names are skipped.
[[nodiscard]] Result<std::vector<std::string>> parse_tailscale_status(std::string_view json);

// The first address of each candidate that the probe proves, as a nearby node.
[[nodiscard]] std::vector<NearbyPeer>
admit_candidates(const std::vector<std::pair<std::string, std::vector<SocketAddr>>>& candidates, const NodeProbe& probe);

// One scan of the tailnet (`tailscale status --json`): the machines that answered on `port`.
[[nodiscard]] Result<std::vector<NearbyPeer>> scan_tailnet(const std::filesystem::path& executable, std::uint16_t port,
                                                           const NodeProbe& probe);

} // namespace loa::p2p
