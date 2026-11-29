#pragma once

#include <cstdint>
#include <expected>
#include <string>

namespace loa::mcp {

// Everything the MCP client, registry and stores report; `message` is the display text.
struct Error {
    enum class Kind : std::uint8_t {
        InvalidName, EmptyCommand, UnclosedQuote, Url, Header, ReservedHeader, UnknownServer, NameTaken,
        NotRunning, NotAllowed, Connect, Service, Store, HttpClient, Bridge,
    };

    Kind kind = Kind::Connect;
    std::string message;

    using S = const std::string&;
    static Error invalid_name(S n) { return {Kind::InvalidName, "`" + n + "` isn't a valid server name: use letters, digits, `-`, `_` or `.`"}; }
    static Error empty_command() { return {Kind::EmptyCommand, "the command line is empty"}; }
    static Error unclosed_quote() { return {Kind::UnclosedQuote, "the command line has an unclosed quote"}; }
    static Error bad_url(S url, S reason) { return {Kind::Url, "`" + url + "` isn't a usable MCP url: " + reason}; }
    static Error header(S n) { return {Kind::Header, "`" + n + "` isn't a valid HTTP header"}; }
    static Error reserved_header(S n) { return {Kind::ReservedHeader, "the `" + n + "` header is set by the MCP client and can't be overridden"}; }
    static Error unknown_server(S n) { return {Kind::UnknownServer, "no server named `" + n + "`"}; }
    static Error name_taken(S n) { return {Kind::NameTaken, "a server named `" + n + "` already exists"}; }
    static Error not_running(S n) { return {Kind::NotRunning, "server `" + n + "` isn't running"}; }
    static Error not_allowed(S server, S tool) { return {Kind::NotAllowed, "tool `" + tool + "` of server `" + server + "` isn't allowed here"}; }
    static Error connect(S server, S m) { return {Kind::Connect, "couldn't connect to `" + server + "`: " + m}; }
    static Error service(S server, S m) { return {Kind::Service, "server `" + server + "`: " + m}; }
    static Error store(S m) { return {Kind::Store, "server config store: " + m}; }
    static Error http_client(S m) { return {Kind::HttpClient, "building the HTTP client: " + m}; }
    static Error bridge(S m) { return {Kind::Bridge, "omp bridge: " + m}; }

    [[nodiscard]] const std::string& to_string() const noexcept { return message; }
    friend bool operator==(const Error&, const Error&) = default;
};

template <typename T = void>
using Result = std::expected<T, Error>;

using StoreError = std::string;

} // namespace loa::mcp
