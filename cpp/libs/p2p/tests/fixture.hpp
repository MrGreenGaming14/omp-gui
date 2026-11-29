#pragma once

// A loopback node pair: two real nodes in this process, each with a bus of sessions and a temp data dir.

#include <doctest/doctest.h>

#include <chrono>
#include <thread>

#include "loa/bus/bus.hpp"
#include "loa/bus/store.hpp"
#include "loa/p2p/node.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/time.hpp"

namespace fixture {
using namespace loa;
using namespace loa::p2p;
using namespace std::chrono_literals;
namespace attr = core::attr;

struct Discard final : bus::Persist {
    std::expected<void, bus::PersistError> append(const core::Patch&) override { return {}; }
};

struct Peer {
    runtime::TempDir dir;
    std::shared_ptr<bus::Bus> bus = std::make_shared<bus::Bus>();
    std::shared_ptr<Node> node;
    std::vector<std::shared_ptr<bus::SessionWriter>> writers;

    explicit Peer(std::string name, std::vector<AddedProtocol> added = {}) : dir(std::move(*runtime::TempDir::create())) {
        open(std::move(name), std::move(added));
    }

    void open(std::string name, std::vector<AddedProtocol> added = {}) {
        auto store = bus::Store::make(dir.path() / "sessions");
        REQUIRE(store);
        auto config = NodeConfig::make(dir.path() / "node", std::move(name), "1.0");
        config.bind = "127.0.0.1:0";
        config.mdns = false;
        config.tailscale = std::nullopt;
        config.presence_interval = 3600s;
        config.renew_margin_ms = trust::DEFAULT_TTL_MS + 60'000; // held grants are always due
        config.sessions = std::make_shared<bus::Store>(std::move(*store));
        const std::array<std::uint8_t, 32> seed{static_cast<std::uint8_t>(config.name.at(0)), 7};
        auto opened = Node::open(std::move(config), trust::NodeIdentity::from_secret_bytes(seed),
                                 trust::key_source::Memory{"test"}, std::make_shared<BusSessions>(bus));
        REQUIRE_MESSAGE(opened, opened.error().to_string());
        node = *opened;
        for (auto& protocol : added) node->add(std::move(protocol));
        REQUIRE(node->start());
    }

    [[nodiscard]] std::string key() const { return node->key().to_string(); }
    [[nodiscard]] endpoint::Listening listening() const { return std::get<endpoint::Listening>(node->status().endpoint); }

    // A live session `id` with one turn holding a user prompt; returns the turn.
    core::NodeId session(const std::string& id, const std::string& prompt = "Why does it fail?") {
        const auto k = trust::to_bus(node->key());
        auto writer = bus->open(bus::WriterConfig{bus::SessionId(id), k, k, {}, std::make_unique<Discard>(), node->authorizer()});
        REQUIRE(writer);
        const auto ts = runtime::time::now_ms();
        using core::Draft, core::ElementKind, core::Value;
        auto root = (*writer)->commit_at(Draft::insert(core::NodeId::DOCUMENT, ElementKind::Session,
                                                       {{std::string(attr::ID), Value(id)}, {std::string(attr::HARNESS), Value("omp")},
                                                        {std::string(attr::NODE), Value(key())}, {std::string(attr::CREATED), Value(ts)},
                                                        {std::string(attr::SCHEMA), Value(1)}, {std::string(attr::TITLE), Value("Fix it")}}),
                                         ts);
        auto turn = (*writer)->commit_at(Draft::insert(root->node, ElementKind::Turn), ts);
        REQUIRE((*writer)->commit_at(Draft::insert(turn->node, ElementKind::Message, {{std::string(attr::ROLE), Value("user")}}, prompt), ts));
        writers.push_back(*writer);
        return turn->node;
    }

    trust::GrantId grant(const Peer& to, trust::Resource resource, trust::Action action) {
        auto id = node->issue_grant(to.key(), {*trust::Scope::make(std::move(resource), {action})}, std::nullopt, false);
        REQUIRE_MESSAGE(id, id.error().to_string());
        return *id;
    }
};

// Two started nodes that saved each other at `udp` (QUIC) or `tcp` addresses.
struct Pair {
    Peer owner, guest{"guest"};
    explicit Pair(bool tcp = false, std::vector<AddedProtocol> added = {}) : owner("owner", std::move(added)) {
        const auto at = [&](const Peer& p) { return tcp ? p.listening().tcp : p.listening().udp.at(0); };
        REQUIRE(guest.node->add_peer(owner.key(), at(owner)));
        REQUIRE(owner.node->add_peer(guest.key(), at(guest)));
    }
};

// Polls `ok` for up to five seconds.
template <class F>
bool eventually(F&& ok) {
    for (int i = 0; i < 500; ++i, std::this_thread::sleep_for(10ms))
        if (ok()) return true;
    return false;
}

} // namespace fixture
