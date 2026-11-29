#pragma once

// The project's one error model: every fallible API returns `loa::Result<T>`, an
// `std::expected<T, loa::Error>` whose error is a code plus a human message. Detail that
// used to live in per-module error variants (offsets, paths, sequence numbers) goes in `msg`.

#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace loa {

enum class Errc : int {
    unknown = 0,
    invalid_argument, // bad input from a caller or a config file
    parse,            // malformed text/bytes
    io,               // OS or network failure
    not_found,
    already_exists,
    permission_denied, // OS permission, grant/trust refusal
    timeout,
    cancelled,
    unsupported, // optional operation the implementation does not offer
    internal,    // a bug: invariant broken
    busy,        // resource is mid-operation (turn running, SQLite busy)
    locked,      // held by another process (journal lock, db lock)
    closed,      // channel/session/process already gone
    conflict,    // concurrent modification, constraint violation
    corrupt,     // persisted data fails validation
    protocol,    // peer/child spoke the wire protocol wrongly
    rejected,    // remote side answered with a refusal
    not_addressable,
    auth, // sign-in required or credentials invalid
};

[[nodiscard]] std::string_view to_string(Errc code) noexcept;

struct Error {
    Errc code = Errc::unknown;
    std::string msg;

    Error() = default;
    Error(Errc c, std::string m) : code(c), msg(std::move(m)) {}

    [[nodiscard]] const std::string& to_string() const noexcept { return msg; }

    friend bool operator==(const Error&, const Error&) = default;
};

template <class T = void>
using Result = std::expected<T, Error>;

// `return loa::fail(Errc::io, "reading " + path);`
[[nodiscard]] inline std::unexpected<Error> fail(Errc code, std::string msg) {
    return std::unexpected(Error(code, std::move(msg)));
}

} // namespace loa
