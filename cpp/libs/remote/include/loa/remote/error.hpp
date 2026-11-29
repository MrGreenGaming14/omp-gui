#pragma once

// Everything that can go wrong in the remote server.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>

namespace loa::remote {
// The longest ProxyJump chain followed.
inline constexpr std::size_t MAX_JUMPS = 16;


enum class ErrorKind {
    io, resolve, unknown_host, proxy_jump_cycle, proxy_jump_too_deep, no_agent, agent, auth_failed,
    host_key_rejected, ssh, connect, connect_timeout, sftp, known_hosts, refused, denied,
    invalid_request, too_large, edit, audit, cancelled, timed_out,
};

// One error: its kind, the variant's main field (`host`, `path` or none), its `reason`/`message`
// field and its display text, which is what the model and the audit log see.
class Error {
  public:
    using S = std::string;
    static Error io(S path, S m) { return {ErrorKind::io, path, m, "reading " + path + ": " + m}; }
    static Error resolve(S host, S m) { return {ErrorKind::resolve, host, m, "resolving " + host + ": " + m}; }
    static Error unknown_host(S host) { return {ErrorKind::unknown_host, host, {}, "host `" + host + "` is not configured"}; }
    static Error proxy_jump_cycle(S host) {
        return {ErrorKind::proxy_jump_cycle, host, {}, "ProxyJump chain for `" + host + "` loops back on itself"};
    }
    static Error proxy_jump_too_deep(S host) {
        return {ErrorKind::proxy_jump_too_deep, host, {},
                "ProxyJump chain for `" + host + "` is deeper than " + std::to_string(MAX_JUMPS) + " hops"};
    }
    static Error no_agent(S host) {
        return {ErrorKind::no_agent, host, {}, "no ssh-agent socket for " + host + ": set IdentityAgent or SSH_AUTH_SOCK"};
    }
    static Error agent(S path, S m) { return {ErrorKind::agent, path, m, "ssh-agent at " + path + ": " + m}; }
    static Error auth_failed(S user, S host, std::size_t tried) {
        Error e{ErrorKind::auth_failed, host, user,
                "authentication as " + user + "@" + host + " failed: none of the " + std::to_string(tried) + " agent identities was accepted"};
        e.tried_ = tried;
        return e;
    }
    static Error host_key_rejected(S host, S r) { return {ErrorKind::host_key_rejected, host, r, "host key for " + host + " refused: " + r}; }
    static Error ssh(S host, S m) { return {ErrorKind::ssh, host, m, "ssh to " + host + ": " + m}; }
    static Error connect(S host, S m) { return {ErrorKind::connect, host, m, "connecting to " + host + ": " + m}; }
    static Error connect_timeout(S host) { return {ErrorKind::connect_timeout, host, {}, "connecting to " + host + " timed out"}; }
    // `m` starting with `status:` is the server answering (the channel still works).
    static Error sftp(S host, S m) { return {ErrorKind::sftp, host, m, "sftp on " + host + ": " + m}; }
    static Error known_hosts(S path, S m) { return {ErrorKind::known_hosts, path, m, "known_hosts " + path + ": " + m}; }
    static Error refused(S r) { return {ErrorKind::refused, {}, r, "refused by host limits: " + r}; }
    static Error denied(std::optional<S> r) {
        return {ErrorKind::denied, {}, r.value_or(""), r ? "denied by the user: " + *r : S("denied by the user")};
    }
    static Error invalid_request(S m) { return {ErrorKind::invalid_request, {}, m, m}; }
    static Error too_large(S path, std::uint64_t size, std::uint64_t max) {
        return {ErrorKind::too_large, path, {},
                "file " + path + " is " + std::to_string(size) + " bytes, over the " + std::to_string(max) + " byte limit"};
    }
    static Error edit(S path, S m) { return {ErrorKind::edit, path, m, "edit of " + path + ": " + m}; }
    static Error audit(S m) { return {ErrorKind::audit, {}, m, "audit log: " + m}; }
    static Error cancelled() { return {ErrorKind::cancelled, {}, {}, "cancelled"}; }
    static Error timed_out() { return {ErrorKind::timed_out, {}, {}, "timed out"}; }

    [[nodiscard]] ErrorKind kind() const noexcept { return kind_; }
    [[nodiscard]] const S& subject() const noexcept { return subject_; }
    [[nodiscard]] const S& reason() const noexcept { return reason_; }
    [[nodiscard]] std::size_t tried() const noexcept { return tried_; }
    [[nodiscard]] const S& message() const noexcept { return message_; }

    friend bool operator==(const Error&, const Error&) = default;

  private:
    Error(ErrorKind kind, S subject, S reason, S message)
        : kind_(kind), subject_(std::move(subject)), reason_(std::move(reason)), message_(std::move(message)) {}

    ErrorKind kind_;
    S subject_;
    S reason_;
    S message_;
    std::size_t tried_ = 0;
};

template <typename T = void>
using Result = std::expected<T, Error>;

} // namespace loa::remote
