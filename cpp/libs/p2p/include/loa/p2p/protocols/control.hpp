#pragma once

#include <chrono>
#include <memory>
#include <optional>

#include "loa/p2p/discovery.hpp"
#include "loa/p2p/protocols/host.hpp"
#include "loa/trust/renew.hpp"

namespace loa::p2p::control {

// Whether a peer's hello is usable: an app version, and named protocols with versions above 0.
[[nodiscard]] bool valid_hello(const wire::Hello& hello);

// The dialer's side of one request on an open connection.
Result<wire::Control> call(NodeHost& host, const Connection& conn, wire::Control request);
// Dials `peer` on `omp/control/1`, makes one request and closes.
Result<wire::Control> call_peer(NodeHost& host, const NodeId& peer, wire::Control request);

// This node is online now.
[[nodiscard]] wire::Control presence();

// The listener's side of one control stream.
Result<> serve(NodeHost& host, const Connection& conn, Stream stream);

// A tailnet probe: the control handshake over TCP proves the node key; gives up after twice `wait`.
[[nodiscard]] NodeProbe prober(std::shared_ptr<NodeHost> host, std::chrono::milliseconds wait = std::chrono::seconds(3));

// Asks the issuer for a fresh token of `grant` over control (a `trust::RenewTransport`).
[[nodiscard]] std::expected<std::vector<std::uint8_t>, trust::RenewFailure>
renew(NodeHost& host, const trust::PublicKey& issuer, const trust::GrantId& grant);

} // namespace loa::p2p::control
