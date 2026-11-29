#pragma once

// Length-prefixed protobuf frames (`proto/p2p.proto`) on peer streams.

#include "p2p.hpp"
#include "p2p.pb.h"

namespace loa::core {
struct Patch;
}

namespace loa::p2p::wire {

inline constexpr std::string_view CONTROL = "omp/control/1";
inline constexpr std::string_view SESSION = "omp/session/1";
inline constexpr std::string_view FOLDER = "omp/folder/1";
inline constexpr std::string_view LOCAL[3] = {CONTROL, SESSION, FOLDER}; // in hello order
inline constexpr std::size_t MAX_FRAME_SIZE = 1024 * 1024;

// One body with its 4-byte big-endian length; an empty or oversized one is refused before writing.
Result<> send_frame(SendHalf& tx, std::string_view body);
// The next body; none only on a clean end of stream before it.
Result<std::optional<std::string>> recv_frame(RecvHalf& rx);

template <class M>
Result<> send(SendHalf& tx, const M& message) {
    return send_frame(tx, message.SerializeAsString());
}

template <class M>
Result<std::optional<M>> recv(RecvHalf& rx) {
    auto body = recv_frame(rx);
    if (!body) return std::unexpected(body.error());
    if (!*body) return std::optional<M>();
    M message;
    if (!message.ParseFromString(**body)) return fail(Errc::parse, "malformed " + message.GetTypeName());
    return std::optional<M>(std::move(message));
}

// The next answer: an early end is `protocol`, a refusal (an `Ack` or `error` with text) is `rejected`.
template <class M>
Result<M> expect(RecvHalf& rx) {
    auto message = recv<M>(rx);
    if (!message) return std::unexpected(message.error());
    if (!*message) return fail(Errc::protocol, "the stream ended early");
    auto& m = **message;
    if constexpr (requires { m.has_ack(); }) {
        if (m.body_case() == M::BODY_NOT_SET) return fail(Errc::protocol, "empty frame");
        if (m.has_ack() && !m.ack().error().empty()) return fail(Errc::rejected, m.ack().error());
    } else if (!m.error().empty()) {
        return fail(Errc::rejected, m.error());
    }
    return std::move(m);
}

// Sends `request` and waits for its answer.
template <class Rep, class Req>
Result<Rep> call(Stream& stream, const Req& request) {
    if (auto sent = send(*stream.send, request); !sent) return std::unexpected(sent.error());
    return expect<Rep>(*stream.recv);
}

// An acknowledgement frame, or a refusal when `error` is set.
template <class M>
[[nodiscard]] M ack(std::optional<std::string> error = std::nullopt) {
    M m;
    m.mutable_ack()->set_error(error.value_or(""));
    return m;
}

[[nodiscard]] std::string to_wire(const core::Patch& patch);
[[nodiscard]] Result<core::Patch> patch(std::string_view wire);

} // namespace loa::p2p::wire
