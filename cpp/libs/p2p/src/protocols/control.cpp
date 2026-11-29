#include "loa/p2p/protocols/control.hpp"

#include <algorithm>
#include <future>
#include <thread>

#include "loa/runtime/asio/offload.hpp"

#include "loa/p2p/auth.hpp"
#include "loa/runtime/time.hpp"

namespace loa::p2p::control {

namespace {

using runtime::time::now_ms;

trust::GrantId grant_id(const Bytes& bytes) { return {std::string(bytes.begin(), bytes.end())}; }

// Exchanges hellos on `stream`; the peer's is recorded.
void hello(NodeHost& host, const Connection& conn, Stream& stream) {
    auto answer = must(wire::call<wire::ControlFrame>(stream, wire::ControlFrame{wire::Control(host.hello())}));
    const auto* peer_hello = answer.body ? std::get_if<wire::Hello>(&*answer.body) : nullptr;
    if (!peer_hello) raise(NodeError::Kind::protocol, "first control frame must be hello");
    if (!valid_hello(*peer_hello)) raise(NodeError::Kind::protocol, "invalid peer hello");
    host.observe(conn->remote(), *peer_hello, conn->kind());
}

using RenewResult = std::expected<std::vector<std::uint8_t>, trust::RenewFailure>;

RenewResult renew_blocking(NodeHost& host, const trust::PublicKey& issuer, const trust::GrantId& grant) {
    const auto& id = grant.as_str();
    auto answer = call_peer(host, issuer, wire::Control(wire::GrantRenewal{Bytes(id.begin(), id.end())}));
    if (!answer) return std::unexpected(trust::RenewFailure::unreachable(answer.error().to_string()));
    auto* result = std::get_if<wire::GrantRenewalResult>(&*answer);
    if (!result) return std::unexpected(trust::RenewFailure::unreachable("unexpected answer"));
    if (result->token) return std::move(*result->token);
    return std::unexpected(trust::RenewFailure::refused(result->refusal));
}

} // namespace

bool valid_hello(const wire::Hello& hello) {
    return !hello.app_version.empty() &&
           std::ranges::none_of(hello.protocols, [](const auto& p) { return p.name.empty() || p.version == 0; });
}

Result<wire::Control> call(NodeHost& host, const Connection& conn, wire::Control request) {
    return guard([&] {
        auto stream = must(conn->open_stream());
        hello(host, conn, stream);
        auto answer = must(wire::call<wire::ControlFrame>(stream, wire::ControlFrame{std::move(request)}));
        if (!answer.body) raise(NodeError::Kind::protocol, "empty answer");
        return std::move(*answer.body);
    });
}

Result<wire::Control> call_peer(NodeHost& host, const NodeId& peer, wire::Control request) {
    auto conn = host.dial(peer, wire::CONTROL);
    if (!conn) return std::unexpected(conn.error());
    auto answer = call(host, *conn, std::move(request));
    (*conn)->close(0, "done");
    return answer;
}

wire::Control presence() { return wire::Presence{true, now_ms()}; }

Result<> serve(NodeHost& host, const Connection& conn, Stream stream) {
    return guard([&] {
        const auto peer = conn->remote();
        hello(host, conn, stream);
        auto request = must(wire::recv<wire::ControlFrame>(*stream.recv));
        if (!request || !request->body) return;
        auto& grants = host.grants();
        auto& body = *request->body;
        if (auto* renewal = std::get_if<wire::GrantRenewal>(&body)) {
            wire::GrantRenewalResult answer;
            if (auto issued = grants.store->renew(grants.identity, grant_id(renewal->grant_id), peer, now_ms()))
                answer.token = std::move(issued->token);
            else answer.refusal = issued.error().to_string();
            return must(wire::send(*stream.send, wire::ControlFrame{wire::Control(std::move(answer))}));
        }
        Result<> result;
        if (auto* delivery = std::get_if<wire::GrantDelivery>(&body))
            result = grants.receive(peer, delivery->token, delivery->root);
        else if (auto* revocation = std::get_if<wire::GrantRevocation>(&body))
            result = grants.revoked_by(peer, grant_id(revocation->grant_id));
        else if (!std::holds_alternative<wire::Presence>(body))
            result = fail(NodeError::Kind::protocol, "not a request");
        if (result) host.changed();
        must(wire::ack<wire::ControlFrame>(*stream.send, result ? std::nullopt : std::optional(result.error().to_string())));
        must(stream.send->shutdown());
    });
}

std::optional<NodeId> Probe::probe(const SocketAddr& address) {
    auto done = std::make_shared<std::promise<std::optional<NodeId>>>();
    auto answered = done->get_future();
    std::thread([host = host_, address, done] {
        std::optional<NodeId> proven;
        if (auto conn = host->dial_any(address, wire::CONTROL)) {
            if (call(*host, *conn, presence())) proven = (*conn)->remote();
            (*conn)->close(0, "done");
        }
        done->set_value(proven);
    }).detach();
    if (answered.wait_for(wait_ * 2) != std::future_status::ready) return std::nullopt;
    return answered.get();
}

trust::Awaitable<RenewResult> RenewVia::renew(trust::PublicKey issuer, trust::GrantId grant) const {
    co_return co_await loa::runtime::offload([host = host_, issuer, grant = std::move(grant)] { return renew_blocking(*host, issuer, grant); });
}

} // namespace loa::p2p::control
