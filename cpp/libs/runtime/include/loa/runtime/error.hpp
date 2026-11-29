#pragma once

// The project's one error model: every fallible API returns `loa::Result<T>`, an
// `std::expected<T, loa::Error>` whose error is a code plus a human message. Detail that
// used to live in per-module error variants (offsets, paths, sequence numbers) goes in `msg`.

#include <expected>
#include <memory>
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
    // `e.code` is the value; `e.code()` keeps pre-slim callers compiling until their domain migrates.
    struct Code {
        Errc value = Errc::unknown;
        constexpr Code() = default;
        constexpr Code(Errc v) noexcept : value(v) {} // NOLINT(google-explicit-constructor)
        constexpr operator Errc() const noexcept { return value; } // NOLINT(google-explicit-constructor)
        constexpr Errc operator()() const noexcept { return value; }
    };

    Code code;
    std::string msg;

    Error() = default;
    Error(Errc c, std::string m) : code(c), msg(std::move(m)) {}

    // ---- legacy surface: deleted by D5 once no caller uses it ----
    std::shared_ptr<const Error> cause;
    Error(Errc c, std::string m, Error source)
        : code(c), msg(std::move(m)), cause(std::make_shared<const Error>(std::move(source))) {}
    [[nodiscard]] const std::string& message() const noexcept { return msg; }
    [[nodiscard]] const Error* source() const noexcept { return cause.get(); }
    [[nodiscard]] Error context(std::string message) const& { return Error(code, std::move(message), *this); }
    // ---- end legacy ----

    // "msg: cause msg: ..." (just `msg` for errors built the slim way).
    [[nodiscard]] std::string to_string() const;

    friend bool operator==(const Error& a, const Error& b) noexcept;
};

template <class T = void>
using Result = std::expected<T, Error>;

// `return loa::fail(Errc::io, "reading " + path);`
[[nodiscard]] inline std::unexpected<Error> fail(Errc code, std::string msg) {
    return std::unexpected(Error(code, std::move(msg)));
}

using ErrorCode = Errc; // legacy alias, deleted by D5

} // namespace loa
