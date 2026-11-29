#pragma once

// Length-prefixed protobuf frames (`proto/p2p.proto`) on peer streams.

#include <format>

#include "loa/bus/bus.hpp"
#include "p2p.hpp"
#include "p2p.pb.h"

namespace loa::p2p::wire {

inline constexpr std::string_view CONTROL = "omp/control/1";
inline constexpr std::string_view SESSION = "omp/session/1";
inline constexpr std::string_view FOLDER = "omp/folder/1";
inline constexpr std::string_view LOCAL[3] = {CONTROL, SESSION, FOLDER}; // in hello order
inline constexpr std::size_t MAX_FRAME_SIZE = 1024 * 1024;

// One body with its 4-byte big-endian length; an empty or oversized one is refused before writing.
inline Result<> send_frame(SendHalf& tx, std::string_view body) {
    if (body.empty() || body.size() > MAX_FRAME_SIZE)
        return fail(Errc::protocol, std::format("frame of {} bytes is empty or exceeds {}", body.size(), MAX_FRAME_SIZE));
    const auto len = static_cast<std::uint32_t>(body.size());
    Bytes framed{static_cast<std::uint8_t>(len >> 24), static_cast<std::uint8_t>(len >> 16),
                 static_cast<std::uint8_t>(len >> 8), static_cast<std::uint8_t>(len)};
    framed.insert(framed.end(), body.begin(), body.end());
    return tx.write_all(framed);
}

// The next body; none only on a clean end of stream before it.
inline Result<std::optional<std::string>> recv_frame(RecvHalf& rx) {
    std::uint8_t header[4];
    auto first = rx.read(std::span(header, 1));
    if (!first) return std::unexpected(first.error());
    if (*first == 0) return std::optional<std::string>();
    if (auto rest = rx.read_exact(std::span(header + 1, 3)); !rest) return std::unexpected(rest.error());
    const std::size_t len = std::size_t{header[0]} << 24 | std::size_t{header[1]} << 16 | std::size_t{header[2]} << 8 | header[3];
    if (len == 0 || len > MAX_FRAME_SIZE) return fail(Errc::protocol, std::format("invalid frame size: {}", len));
    std::string data(len, '\0');
    if (auto body = rx.read_exact(std::span(reinterpret_cast<std::uint8_t*>(data.data()), len)); !body)
        return std::unexpected(body.error());
    return std::optional(std::move(data));
}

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

// A gated protocol's opening; the connection closes with it unless `conn` is taken.
struct Opened {
    Connection conn;
    Stream stream;
    Opened(Connection c, Stream s) : conn(std::move(c)), stream(std::move(s)) {}
    Opened(Opened&&) = default;
    ~Opened() {
        if (conn) conn->close(0, "done");
    }
};

// Dials `peer` on `label`, sends `first` and proves this node's grants. Throws.
template <class M>
Opened open_gated(Parts& parts, const NodeId& peer, std::string_view label, const M& first) {
    auto conn = must(parts.dial(peer, label));
    Opened out(conn, must(conn->open_stream()));
    must(send(*out.stream.send, first));
    must(present(parts, peer, out.stream));
    return out;
}

// An acknowledgement frame, or a refusal when `error` is set.
template <class M>
[[nodiscard]] M ack(std::optional<std::string> error = std::nullopt) {
    M m;
    m.mutable_ack()->set_error(error.value_or(""));
    return m;
}

[[nodiscard]] inline std::string to_wire(const core::Patch& patch) {
    const auto bytes = bus::encode_patch(patch);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline Result<core::Patch> patch(std::string_view wire) {
    auto patch = bus::decode_patch(std::span(reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size()));
    if (!patch) return fail(Errc::protocol, patch.error().msg);
    return std::move(*patch);
}

} // namespace loa::p2p::wire
