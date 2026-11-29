#pragma once

// Internal: authenticated libssh connections. libssh sessions are not thread-safe: every call on
// a link's `ssh_session` or its channels holds `Link::mu`; long waits poll in short slices.

#include <libssh/libssh.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "loa/remote/error.hpp"
#include "loa/remote/hosts.hpp"

namespace loa::remote::detail {

struct Tunnel;

// One authenticated hop.
struct Link {
    std::mutex mu;
    ssh_session ssh = nullptr;
    std::unique_ptr<Tunnel> tunnel; // jump chains: the hop's transport, destroyed after `ssh`
    std::atomic<bool> dead{false}; // a keepalive went unanswered

    Link() = default;
    Link(const Link&) = delete;
    Link& operator=(const Link&) = delete;
    ~Link();
    [[nodiscard]] bool alive();
};

class Sftp;

// An authenticated connection, with the jump connections it tunnels through kept alive.
struct Session {
    std::string host;
    std::shared_ptr<Link> link;
    std::vector<std::shared_ptr<Link>> jumps;

    // The SFTP channel, opened on first use; `reset_sftp` makes the next call open a new one.
    [[nodiscard]] Result<std::shared_ptr<Sftp>> sftp();
    void reset_sftp();
    [[nodiscard]] bool alive();

  private:
    std::mutex sftp_mu_;
    std::shared_ptr<Sftp> sftp_;
};

// Opens a session channel on `link`; the caller frees it with `close_channel`.
[[nodiscard]] Result<ssh_channel> open_channel(Link& link, const std::string& host);
// Closes and frees a channel (lock taken here).
void close_channel(Link& link, ssh_channel channel);

} // namespace loa::remote::detail
