#include "loa/p2p/auth.hpp"

#include "loa/p2p/wire.hpp"

#include <algorithm>

#include "loa/runtime/log.hpp"
#include "loa/runtime/time.hpp"

namespace loa::p2p {

using runtime::time::now_ms;
using trust::Action;
using trust::Request;

NodeError grant_error(const trust::TrustError& error) { return NodeError(NodeError::Kind::grant, error.to_string()); }

namespace {

// The value of a grant store call; its error thrown as a `grant` error.
template <class T>
T granted(trust::Result<T> r) {
    if (!r) throw grant_error(r.error());
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}

// Copies `bytes` into a fixed-size array; false when the sizes differ.
template <class A>
bool fill(A& out, const Bytes& bytes) {
    if (bytes.size() != out.size()) return false;
    std::ranges::copy(bytes, out.begin());
    return true;
}

} // namespace

bool GrantGate::allows(const bus::NodeKey& peer, const Request& request, std::int64_t now) const {
    auto grants = live_grants(peer, now);
    return std::ranges::any_of(grants, [&](const trust::VerifiedGrant& g) { return g.authorize(request, now).has_value(); });
}

std::vector<trust::VerifiedGrant> GrantAccess::live_grants(const bus::NodeKey& peer, std::int64_t now) const {
    std::vector<trust::VerifiedGrant> held;
    {
        std::scoped_lock lock(mutex_);
        if (auto it = held_.find(peer); it != held_.end()) held = it->second;
    }
    std::erase_if(held, [&](const trust::VerifiedGrant& g) {
        return g.expires_ms() <= now ||
               std::ranges::any_of(g.chain(), [&](const trust::Link& link) { return store_->is_revoked(link.grant); });
    });
    return held;
}

void GrantAccess::set(const bus::NodeKey& peer, std::vector<trust::VerifiedGrant> grants) {
    std::scoped_lock lock(mutex_);
    held_.insert_or_assign(peer, std::move(grants));
}

std::vector<Action> GrantAccess::session_actions(const bus::NodeKey& peer, const trust::SessionFacts& facts) const {
    const auto now = now_ms();
    std::vector<Action> out;
    for (Action action : SESSION_ACTIONS)
        if (GrantGate::allows(peer, Request::session(action, facts), now)) out.push_back(action);
    return out;
}

bool GrantAccess::turn_visible(const bus::NodeKey& peer, const trust::SessionFacts& facts, core::NodeId turn) const {
    return GrantGate::allows(peer, Request::turn(Action::view, facts, turn), now_ms());
}

bool GrantAccess::allows_in(const bus::NodeKey& peer, const core::Dom& dom, Action action,
                            std::optional<core::NodeId> node) const {
    auto facts = trust::SessionFacts::from_dom(dom);
    if (!facts) return false;
    const auto now = now_ms();
    const auto turn = node ? trust::turn_of(dom, *node) : std::nullopt;
    auto grants = live_grants(peer, now);
    return std::ranges::any_of(grants, [&](const trust::VerifiedGrant& grant) {
        return grant.authorize(Request::session(action, *facts), now).has_value() ||
               (turn && grant.authorize(Request::turn(action, *facts, *turn), now).has_value());
    });
}

core::NodeId target(const core::Draft& draft) {
    return std::visit(
        [](const auto& d) -> core::NodeId {
            if constexpr (requires { d.parent; }) return d.parent;
            else return d.node;
        },
        draft.v);
}

std::expected<void, bus::Denied> GrantAccess::authorize(const bus::SessionId& session, const bus::NodeKey& requester,
                                                        const core::Draft& draft, const core::Dom& dom) const {
    if (allows_in(requester, dom, Action::drive, target(draft))) return {};
    return std::unexpected(bus::Denied{"no drive grant on " + session.str() + " for this peer"});
}

std::expected<void, bus::Denied> Refuse::authorize(const bus::SessionId&, const bus::NodeKey&, const core::Draft&,
                                                   const core::Dom&) const {
    return std::unexpected(bus::Denied{"this node does not own the session"});
}

GrantService::GrantService(std::shared_ptr<trust::GrantStore> store_, trust::NodeIdentity identity_,
                           std::int64_t renew_margin_ms_)
    : store(std::move(store_)), access(std::make_shared<GrantAccess>(store)), identity(std::move(identity_)),
      renew_margin_ms(renew_margin_ms_) {}

Result<> GrantService::challenge(const NodeId& peer, Stream& stream) const {
    return guard([&] {
        const auto challenge = granted(trust::Challenge::random());
        wire::Frame frame{wire::Body(wire::Challenge{Bytes(challenge.bytes.begin(), challenge.bytes.end())})};
        auto reply = must(wire::call<wire::Frame>(stream, frame));
        const auto* present = reply.body ? std::get_if<wire::Present>(&*reply.body) : nullptr;
        if (!present) raise(NodeError::Kind::protocol, "expected the requester's grants");
        const trust::Verifier verifier(key(), *store);
        const auto now = now_ms();
        std::vector<trust::VerifiedGrant> proven;
        for (const auto& grant : present->grants) {
            trust::Proof proof;
            if (!fill(proof.bytes, grant.proof)) continue;
            auto verified = verifier.verify(trust::Presented{grant.token, &proof}, peer, challenge, now);
            if (verified) proven.push_back(std::move(*verified));
            else loa::runtime::log::debug("p2p", "presented grant from " + peer.to_string() + " refused: " + verified.error().to_string());
        }
        access->set(trust::to_bus(peer), std::move(proven));
    });
}

Result<> GrantService::present(const NodeId& peer, Stream& stream) const {
    return guard([&] {
        auto frame = must(wire::expect<wire::Frame>(*stream.recv));
        const auto* nonce = frame.body ? std::get_if<wire::Challenge>(&*frame.body) : nullptr;
        if (!nonce) raise(NodeError::Kind::protocol, "expected a challenge");
        trust::Challenge challenge;
        if (!fill(challenge.bytes, nonce->nonce)) raise(NodeError::Kind::protocol, "challenge is not 32 bytes");
        const auto now = now_ms();
        wire::Present out;
        for (auto& g : granted(store->received_all())) {
            if (g.root != peer || g.refused_ms || g.expires_ms <= now) continue;
            auto proof = trust::prove(identity, challenge, g.token);
            out.grants.push_back({std::move(g.token), Bytes(proof.bytes.begin(), proof.bytes.end())});
        }
        must(wire::send(*stream.send, wire::Frame{wire::Body(std::move(out))}));
    });
}

bool GrantService::covers(const NodeId& peer, const trust::Resource& resource, Action action) const {
    namespace r = trust::resource;
    std::optional<Request> request;
    if (std::holds_alternative<r::Sandbox>(resource)) request = Request::sandbox(action);
    else if (auto* ssh = std::get_if<r::Ssh>(&resource)) request = Request::ssh(action, ssh->host);
    else if (auto* surface = std::get_if<r::Surface>(&resource)) request = Request::surface(action, surface->uri);
    else if (auto* folder = std::get_if<r::Folder>(&resource)) request = Request::folder(action, folder->path);
    return request && access->GrantGate::allows(trust::to_bus(peer), *request, now_ms());
}

std::vector<GrantInfo> GrantService::infos() const {
    std::vector<GrantInfo> out;
    if (auto issued = store->issued())
        for (auto& r : *issued)
            out.push_back(GrantInfo{.id = std::move(r.id),
                                    .peer = r.holder,
                                    .direction = GrantDirection::given,
                                    .scopes = r.scopes.value_or(std::vector<trust::Scope>{}),
                                    .until_ms = r.until_ms,
                                    .reshare = r.reshare,
                                    .ended = r.revoked_ms.has_value()});
    if (auto received = store->received_all())
        for (auto& r : *received)
            out.push_back(GrantInfo{.id = r.id,
                                    .peer = r.issuer,
                                    .direction = GrantDirection::received,
                                    .scopes = r.scopes().value_or(std::vector<trust::Scope>{}),
                                    .expires_ms = r.expires_ms,
                                    .renews_at_ms = r.refused_ms ? std::nullopt : std::optional(r.expires_ms - renew_margin_ms),
                                    .reshare = r.reshare,
                                    .ended = r.refused_ms.has_value()});
    return out;
}

bool GrantService::holds_from(const NodeId& peer) const {
    auto held = store->received_all();
    return held && std::ranges::any_of(*held, [&](const trust::ReceivedGrant& g) { return g.root == peer && !g.refused_ms; });
}

Result<> GrantService::receive(const NodeId& sender, std::span<const std::uint8_t> token,
                               std::span<const std::uint8_t> root_bytes) const {
    return guard([&] {
        trust::PublicKey root = sender;
        if (!root_bytes.empty() && !fill(root.bytes, Bytes(root_bytes.begin(), root_bytes.end())))
            raise(NodeError::Kind::protocol, "root key is not 32 bytes");
        if (granted(store->receive(key(), root, token)).issuer != sender)
            raise(NodeError::Kind::refused, "only a grant's issuer may deliver it");
    });
}

Result<> GrantService::revoked_by(const NodeId& sender, const trust::GrantId& id) const {
    return guard([&] {
        const auto held = granted(store->received(id));
        if (!held) return;
        if (held->issuer != sender) raise(NodeError::Kind::refused, "only a grant's issuer may revoke it");
        granted(store->record_revocation(id, held->issuer, now_ms()));
        granted(store->mark_refused(id, now_ms()));
    });
}

} // namespace loa::p2p
