#pragma once

// Internal: helpers shared by the remote sources and the SSH primitives the service runs.

#include "loa/remote/remote.hpp"

namespace loa::remote::detail {

[[nodiscard]] std::optional<std::string> b64_decode(std::string_view text);
[[nodiscard]] std::string b64_encode(std::string_view bytes);
// Invalid UTF-8 replaced by U+FFFD.
[[nodiscard]] std::string lossy(std::string_view s);
[[nodiscard]] std::string lower(std::string_view s);

// An authenticated connection (with its jump hops) from the pool.
struct Conn;

// SFTP file attributes; `type` is an SSH_FILEXFER_TYPE_* value.
struct Attrs {
    std::uint64_t size = 0;
    std::uint32_t permissions = 0, mtime = 0;
    std::uint8_t type = 0;
};

// Errors that are the server answering carry `Errc::not_found`, `permission_denied` or
// `rejected`; `io` means the channel failed (it is reopened on next use).
[[nodiscard]] Result<std::string> sftp_realpath(Conn& c, const std::string& path);
[[nodiscard]] Result<std::optional<Attrs>> sftp_stat(Conn& c, const std::string& path);
[[nodiscard]] Result<std::string> sftp_read(Conn& c, const std::string& path, std::uint64_t max);
[[nodiscard]] Result<std::vector<std::pair<std::string, Attrs>>> sftp_list(Conn& c, const std::string& path);
// Replaces `path`, keeping its permission bits: atomically (true) when the server can rename over it.
[[nodiscard]] Result<bool> sftp_write(Conn& c, const std::string& path, std::string_view data);
[[nodiscard]] Result<ExecOutput> exec(Conn& c, const std::string& command, std::size_t max_output, std::chrono::milliseconds timeout,
                                      std::stop_token stop);
[[nodiscard]] Result<std::shared_ptr<Shell>> shell(std::shared_ptr<Conn> c, std::uint16_t cols, std::uint16_t rows);

} // namespace loa::remote::detail

namespace loa::remote {

// Dials hosts and keeps one connection per host, with keepalives.
struct Service::Pool {
    Pool(PromptQueue& prompts, ServiceConfig config);
    ~Pool();
    [[nodiscard]] Result<std::shared_ptr<detail::Conn>> get(const Host& host, std::stop_token stop);
    void disconnect(const std::string& host);

    struct State;
    std::shared_ptr<State> state;
};

} // namespace loa::remote
