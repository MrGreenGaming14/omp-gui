#pragma once

// Every error of the node, its transports and its protocols.

#include <expected>
#include <string>
#include <type_traits>
#include <utility>

namespace loa::p2p {

class NodeError {
  public:
    enum class Kind {
        io,
        net,
        connect,
        wrong_peer,
        protocol,
        decode,
        invalid_key,
        invalid_address,
        refused,
        timeout,
        unavailable,
        // `patch <got> is not next after <last>`, pre-formatted in `message`.
        sequence,
        // This node does not own the session; `message` is unused.
        not_owner,
        // A grant store or token error, displayed transparently.
        grant,
        journal,
        apply,
        request,
        replicate,
        // `unknown peer <key>`, pre-formatted in `message`.
        unknown_peer,
        // The endpoint is not running; `message` is the display text.
        not_started,
    };

    NodeError(Kind kind, std::string message) : kind_(kind), message_(std::move(message)) {}

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    // For `refused` the peer's refusal text, for `protocol` the problem.
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    [[nodiscard]] std::string to_string() const;

  private:
    Kind kind_;
    std::string message_;
};

template <class T = void>
using Result = std::expected<T, NodeError>;

[[nodiscard]] inline std::unexpected<NodeError> fail(NodeError::Kind kind, std::string message) {
    return std::unexpected(NodeError(kind, std::move(message)));
}

// Internals throw `NodeError`; `guard` turns it back into a `Result` at the API.
[[noreturn]] inline void raise(NodeError::Kind kind, std::string message) { throw NodeError(kind, std::move(message)); }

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
    } catch (NodeError& e) {
        return std::unexpected(std::move(e));
    }
}

} // namespace loa::p2p
