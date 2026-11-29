#pragma once

// What the updater's gates need from this app: probes of a candidate omp (tool schemas, session
// format through a golden resume and fork, config keys, RPC versions, golden round trips), the
// smol changelog reviewer, and how the peers' app versions stand against this one.

#include <chrono>
#include <vector>

#include "loa/updater/updater.hpp"

namespace loa::p2p {
class Node;
}

namespace loa::ui {

// Every probe of `updater::GateProbes`; one probe, process start included, gets `timeout`.
[[nodiscard]] updater::GateProbes gate_probes(std::chrono::milliseconds timeout);

// The standing of every peer that said hello, against app `version`.
[[nodiscard]] std::vector<updater::PeerStanding> peer_standings(const p2p::Node& node, const updater::Version& version);

} // namespace loa::ui
