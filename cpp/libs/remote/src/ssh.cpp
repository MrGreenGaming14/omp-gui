// libssh connections: ProxyJump tunnels, host key checks, agent authentication, one pooled
// connection per host with keepalives, and on it commands, login shells and SFTP. libssh sessions
// are not thread-safe: every call on a link's session or its channels holds `Link::mu`.
//
// No code here may call a libssh function that loads private key material; the tests grep for them.

#include <libssh/callbacks.h>
#include <libssh/libssh.h>
#include <libssh/server.h>
#include <libssh/sftp.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <thread>
#include <format>

#include "internal.hpp"
#include "loa/runtime/util.hpp"

namespace loa::remote {

namespace detail {

namespace {
constexpr int SLICE_MS = 20;
std::unexpected<Error> ssh_fail(const std::string& host, ssh_session s) { return fail(Errc::io, "ssh to " + host + ": " + ssh_get_error(s)); }
} // namespace

struct Tunnel;

// One authenticated hop.
struct Link {
    std::mutex mu;
    ssh_session ssh = nullptr;
    std::unique_ptr<Tunnel> tunnel; // jump chains: this hop's transport, destroyed after `ssh`
    std::atomic<bool> dead{false};  // a keepalive went unanswered
    ~Link();
    bool alive();
};

// Pumps one end of a socket pair through a `direct-tcpip` channel of `via`; the other end is the
// next hop's transport.
struct Tunnel {
    std::shared_ptr<Link> via;
    ssh_channel channel;
    int fd;
    std::atomic<bool> done{false};
    std::jthread thread;

    Tunnel(std::shared_ptr<Link> v, ssh_channel c, int f) : via(std::move(v)), channel(c), fd(f), thread([this](std::stop_token s) { pump(s); }) {}
    ~Tunnel() {
        thread.request_stop();
        thread.join();
        ::close(fd);
        std::lock_guard lock(via->mu);
        ssh_channel_close(channel);
        ssh_channel_free(channel);
    }
    void pump(std::stop_token stop) {
        char buf[32 * 1024];
        bool sock_open = true, chan_open = true;
        while (!stop.stop_requested() && (sock_open || chan_open)) {
            pollfd p{fd, POLLIN, 0};
            if (sock_open && ::poll(&p, 1, chan_open ? 0 : SLICE_MS) > 0) {
                const auto n = ::recv(fd, buf, sizeof buf, 0);
                std::lock_guard lock(via->mu);
                if (n > 0 && ssh_channel_write(channel, buf, static_cast<std::uint32_t>(n)) == SSH_ERROR) break;
                if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) sock_open = false, ssh_channel_send_eof(channel);
            }
            int n = 0;
            if (chan_open) {
                std::lock_guard lock(via->mu);
                const int avail = ssh_channel_poll_timeout(channel, SLICE_MS, 0);
                if (avail == SSH_ERROR) break;
                if (avail == SSH_EOF || ssh_channel_is_closed(channel)) chan_open = false;
                else if (avail > 0 && (n = ssh_channel_read_nonblocking(channel, buf, sizeof buf, 0)) == SSH_ERROR) break;
            }
            for (int off = 0; off < n;) {
                const auto w = ::send(fd, buf + off, static_cast<std::size_t>(n - off), MSG_NOSIGNAL);
                if (w <= 0 && errno != EINTR) sock_open = chan_open = false;
                if (w <= 0) break;
                off += static_cast<int>(w);
            }
            if (!chan_open) ::shutdown(fd, SHUT_WR);
        }
        done = true;
        ::shutdown(fd, SHUT_RDWR);
    }
};

Link::~Link() {
    if (!ssh) return;
    std::lock_guard lock(mu);
    ssh_disconnect(ssh);
    ssh_free(ssh);
}

bool Link::alive() {
    if (dead || (tunnel && tunnel->done)) return false;
    std::lock_guard lock(mu);
    return ssh && ssh_is_connected(ssh) != 0;
}

struct Conn {
    std::string host;
    std::shared_ptr<Link> link;
    std::vector<std::shared_ptr<Link>> jumps;
    sftp_session sftp = nullptr; // opened on first use, under `link->mu`
    bool sftp_broken = false;
    ~Conn() {
        if (!link || !sftp) return;
        std::lock_guard lock(link->mu);
        sftp_free(sftp);
    }
    bool alive() { return link->alive() && std::ranges::all_of(jumps, [](const auto& j) { return j->alive(); }); }
};

} // namespace detail

using detail::Conn;
using detail::Link;

// ---- dialling ----

namespace {

// Host key algorithms, certificates first so hosts with a certificate present it.
constexpr const char* HOSTKEYS =
    "ssh-ed25519-cert-v01@openssh.com,ecdsa-sha2-nistp521-cert-v01@openssh.com,ecdsa-sha2-nistp384-cert-v01@openssh.com,"
    "ecdsa-sha2-nistp256-cert-v01@openssh.com,rsa-sha2-512-cert-v01@openssh.com,rsa-sha2-256-cert-v01@openssh.com,"
    "ssh-ed25519,ecdsa-sha2-nistp521,ecdsa-sha2-nistp384,ecdsa-sha2-nistp256,rsa-sha2-512,rsa-sha2-256";

// The server's host key: trusted, or new/changed and accepted by the user (then saved).
Result<> check_host_key(ssh_session s, const Host& host, const Endpoint& ep, const KnownHosts& known, PromptQueue& prompts, std::stop_token stop) {
    const auto label = ep.hostname + ":" + std::to_string(ep.port);
    const auto refused = [&](std::string why) { return fail(Errc::auth, "host key for " + label + " refused: " + why); };
    ssh_key server_key = nullptr;
    char* b64 = nullptr;
    if (ssh_get_server_publickey(s, &server_key) != SSH_OK) return fail(Errc::io, "ssh to " + label + ": " + ssh_get_error(s));
    const int exported = ssh_pki_export_pubkey_base64(server_key, &b64);
    ssh_key_free(server_key);
    auto blob = exported == SSH_OK && b64 ? detail::b64_decode(b64) : std::nullopt;
    ssh_string_free_char(b64);
    const auto presented = blob ? PublicKey::from_blob(std::move(*blob)) : std::nullopt;
    if (!presented) return fail(Errc::protocol, "ssh to " + label + ": cannot read the server's host key");
    auto status = known.check(ep.hostname, ep.port, *presented);
    if (!status) return refused(status.error().msg);
    if (status->kind == HostKeyStatus::Kind::trusted) return {};
    if (status->kind == HostKeyStatus::Kind::revoked)
        return refused("key " + status->entry->fingerprint + " is marked @revoked in " + status->entry->file.string() + ":" +
                       std::to_string(status->entry->line));
    const bool changed = status->kind == HostKeyStatus::Kind::changed;
    if (!prompts.decide({host.name, ep.hostname, ep.port, presented->algorithm(), fingerprint(*presented), std::move(status->previous)}, stop))
        return refused(changed ? "the host key CHANGED and the new key was not accepted" : "the new host key was not accepted");
    if (auto saved = known.add(ep.hostname, ep.port, presented->key_data()); !saved) return refused("accepted, but saving it failed: " + saved.error().msg);
    return {};
}

// Connects and authenticates one hop, directly or through `via`.
Result<std::shared_ptr<Link>> hop(const Host& host, const Endpoint& ep, const std::shared_ptr<Link>& via, const KnownHosts& known,
                                  PromptQueue& prompts, const ServiceConfig& config, std::stop_token stop) {
    const auto label = ep.hostname + ":" + std::to_string(ep.port);
    auto link = std::make_shared<Link>();
    int fd = -1;
    if (via) {
        int fds[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) return fail(Errc::io, "connecting to " + label + ": socketpair failed");
        std::lock_guard lock(via->mu);
        ssh_channel channel = ssh_channel_new(via->ssh);
        if (!channel || ssh_channel_open_forward(channel, ep.hostname.c_str(), ep.port, "127.0.0.1", 0) != SSH_OK) {
            if (channel) ssh_channel_free(channel);
            ::close(fds[0]), ::close(fds[1]);
            return detail::ssh_fail(label, via->ssh);
        }
        link->tunnel = std::make_unique<detail::Tunnel>(via, channel, fds[0]);
        fd = fds[1];
    }
    std::lock_guard lock(link->mu);
    ssh_session s = link->ssh = ssh_new();
    const int no = 0;
    const long timeout = std::max<long>(1, static_cast<long>(config.connect_timeout.count() / 1000));
    const unsigned int port = ep.port;
    ssh_options_set(s, SSH_OPTIONS_PROCESS_CONFIG, &no);
    ssh_options_set(s, SSH_OPTIONS_HOST, ep.hostname.c_str());
    ssh_options_set(s, SSH_OPTIONS_PORT, &port);
    ssh_options_set(s, SSH_OPTIONS_USER, ep.user.c_str());
    ssh_options_set(s, SSH_OPTIONS_TIMEOUT, &timeout);
    ssh_options_set(s, SSH_OPTIONS_HOSTKEYS, HOSTKEYS);
    const int yes = 1;
    ssh_options_set(s, SSH_OPTIONS_NODELAY, &yes);
    if (fd >= 0) ssh_options_set(s, SSH_OPTIONS_FD, &fd); // a tunnel; else libssh dials within the timeout
    if (ssh_connect(s) != SSH_OK) return detail::ssh_fail(label, s);
    if (auto ok = check_host_key(s, host, ep, known, prompts, stop); !ok) return std::unexpected(ok.error());
    // Authentication through ssh-agent only: the agent signs, so no private key enters this process.
    const auto agent = ep.agent ? ep.agent : config.agent;
    if (!agent || agent->empty()) return fail(Errc::auth, "no ssh-agent socket for " + label + ": set IdentityAgent or SSH_AUTH_SOCK");
    ssh_options_set(s, SSH_OPTIONS_IDENTITY_AGENT, agent->string().c_str());
    switch (ssh_userauth_agent(s, ep.user.c_str())) {
    case SSH_AUTH_SUCCESS: return link;
    case SSH_AUTH_ERROR: return detail::ssh_fail(label, s);
    default: return fail(Errc::auth, "authentication as " + ep.user + "@" + label + " failed: no agent identity was accepted");
    }
}

struct Slot {
    std::mutex mu;
    std::vector<Endpoint> hops;
    std::shared_ptr<Conn> conn;
};

} // namespace

struct Service::Pool::State {
    State(PromptQueue& p, ServiceConfig c) : known(c.known_hosts, c.known_hosts_write), prompts(p), config(std::move(c)) {}
    KnownHosts known;
    PromptQueue& prompts;
    ServiceConfig config;
    std::mutex mu;
    std::map<std::string, std::shared_ptr<Slot>> slots;
    std::condition_variable_any wake;
    std::jthread keepalive; // last: stops before the rest goes

    // Sends keepalives; a connection that misses one is redialled on next use.
    void beat(std::stop_token stop) {
        std::unique_lock lock(mu);
        while (!wake.wait_for(lock, stop, config.keepalive, [] { return false; }) && !stop.stop_requested()) {
            std::vector<std::shared_ptr<Slot>> all;
            for (const auto& [_, slot] : slots) all.push_back(slot);
            lock.unlock();
            for (const auto& slot : all) {
                std::unique_lock s(slot->mu, std::try_to_lock);
                if (!s.owns_lock() || !slot->conn) continue; // dialling right now
                auto links = slot->conn->jumps;
                links.push_back(slot->conn->link);
                for (const auto& link : links) {
                    std::lock_guard l(link->mu);
                    if (link->ssh && ssh_send_keepalive(link->ssh) != SSH_OK) link->dead = true;
                }
            }
            lock.lock();
        }
    }
};

Service::Pool::Pool(PromptQueue& prompts, ServiceConfig config) : state(std::make_shared<State>(prompts, std::move(config))) {
    state->keepalive = std::jthread([s = state.get()](std::stop_token stop) { s->beat(stop); });
}

Service::Pool::~Pool() = default;

void Service::Pool::disconnect(const std::string& host) {
    std::shared_ptr<Slot> slot;
    {
        std::lock_guard lock(state->mu);
        if (auto node = state->slots.extract(host)) slot = std::move(node.mapped());
    }
    if (!slot) return;
    std::unique_lock lock(slot->mu);
    auto conn = std::move(slot->conn); // closed after the slot is unlocked
    lock.unlock();
}

Result<std::shared_ptr<Conn>> Service::Pool::get(const Host& host, std::stop_token stop) {
    std::shared_ptr<Slot> slot;
    {
        std::lock_guard lock(state->mu);
        auto& entry = state->slots[host.name];
        if (!entry) entry = std::make_shared<Slot>();
        slot = entry;
    }
    std::lock_guard pooled(slot->mu);
    auto hops = host.jumps;
    hops.push_back(host.target);
    if (slot->conn && slot->conn->alive() && slot->hops == hops) return slot->conn;
    slot->conn.reset();
    auto conn = std::make_shared<Conn>();
    conn->host = host.name;
    for (std::size_t i = 0; i < hops.size(); ++i) {
        auto next = hop(host, hops[i], i == 0 ? nullptr : conn->jumps.back(), state->known, state->prompts, state->config, stop);
        if (!next) return std::unexpected(next.error());
        (i + 1 == hops.size() ? conn->link : conn->jumps.emplace_back()) = std::move(*next);
    }
    slot->conn = conn;
    slot->hops = std::move(hops);
    return conn;
}

// ---- commands ----

namespace {

struct Capped {
    std::string bytes;
    std::uint64_t dropped = 0;
    void push(std::string_view data, std::size_t cap) {
        const auto take = std::min(cap > bytes.size() ? cap - bytes.size() : 0, data.size());
        bytes.append(data.substr(0, take));
        dropped += data.size() - take;
    }
};

struct ExitState {
    std::optional<std::uint32_t> status;
    std::optional<std::string> signal;
};

// A session channel on `link` with exit callbacks into `exit`; freed by `close`.
Result<ssh_channel> open_channel(Link& link, const std::string& host, ssh_channel_callbacks_struct& cb) {
    ssh_channel channel = ssh_channel_new(link.ssh);
    if (channel && ssh_channel_open_session(channel) == SSH_OK) {
        ssh_callbacks_init(&cb);
        ssh_set_channel_callbacks(channel, &cb);
        return channel;
    }
    if (channel) ssh_channel_free(channel);
    return detail::ssh_fail(host, link.ssh);
}

void free_channel(ssh_channel channel, ssh_channel_callbacks_struct& cb) {
    ssh_remove_channel_callbacks(channel, &cb);
    if (ssh_channel_is_open(channel)) ssh_channel_close(channel);
    ssh_channel_free(channel);
}

} // namespace

Result<ExecOutput> detail::exec(Conn& c, const std::string& command, std::size_t max_output, std::chrono::milliseconds timeout, std::stop_token stop) {
    auto& link = *c.link;
    ExitState exit;
    ssh_channel_callbacks_struct cb{};
    cb.userdata = &exit;
    cb.channel_exit_status_function = [](ssh_session, ssh_channel, int status, void* u) { static_cast<ExitState*>(u)->status = static_cast<std::uint32_t>(status); };
    cb.channel_exit_signal_function = [](ssh_session, ssh_channel, const char* sig, int, const char*, const char*, void* u) {
        static_cast<ExitState*>(u)->signal = std::string(sig ? sig : "");
    };
    std::unique_lock lock(link.mu);
    auto opened = open_channel(link, c.host, cb);
    if (!opened) return std::unexpected(opened.error());
    ssh_channel channel = *opened;
    if (ssh_channel_request_exec(channel, command.c_str()) != SSH_OK) {
        auto e = ssh_is_connected(link.ssh) ? fail(Errc::rejected, c.host + " refused to run the command") : detail::ssh_fail(c.host, link.ssh);
        free_channel(channel, cb);
        return e;
    }
    lock.unlock();
    Capped out, err;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    auto end = ExecOutput::End::exited;
    char buf[16 * 1024];
    std::mutex idle_mu;
    std::condition_variable_any idle_cv;
    for (;;) {
        if (stop.stop_requested()) end = ExecOutput::End::cancelled;
        else if (std::chrono::steady_clock::now() >= deadline) end = ExecOutput::End::timed_out;
        if (end != ExecOutput::End::exited) break;
        bool idle = true;
        lock.lock();
        const int polled = ssh_channel_poll_timeout(channel, SLICE_MS, 0);
        if (polled == SSH_ERROR && !ssh_channel_is_closed(channel)) {
            auto e = detail::ssh_fail(c.host, link.ssh);
            free_channel(channel, cb);
            return e;
        }
        for (int stream = 0; stream < 2; ++stream) {
            for (int n; (n = ssh_channel_read_nonblocking(channel, buf, sizeof buf, stream)) > 0; idle = false)
                (stream == 0 ? out : err).push(std::string_view(buf, static_cast<std::size_t>(n)), max_output);
        }
        const bool closed = ssh_channel_is_closed(channel) != 0;
        lock.unlock();
        if (closed) break;
        // At EOF the poll returns at once; wait a slice for the exit status and close.
        std::unique_lock w(idle_mu);
        if (idle || polled == SSH_EOF) idle_cv.wait_for(w, stop, std::chrono::milliseconds(SLICE_MS), [] { return false; });
    }
    lock.lock();
    // Ask the server to stop the process; closing the channel ends it on servers that ignore signals.
    if (end != ExecOutput::End::exited) ssh_channel_request_send_signal(channel, "KILL");
    free_channel(channel, cb);
    return ExecOutput{lossy(out.bytes), lossy(err.bytes), exit.status, exit.signal, out.dropped, err.dropped, end};
}

// ---- login shells ----

struct Shell::Channel {
    std::shared_ptr<Conn> conn;
    ssh_channel channel = nullptr;
    ssh_channel_callbacks_struct cb{};
    std::optional<std::uint32_t> exit_status;
    bool done = false, hung_up = false; // under the link mutex
    ~Channel() {
        if (!channel) return;
        std::lock_guard lock(conn->link->mu);
        free_channel(channel, cb);
    }
};

Result<std::shared_ptr<Shell>> detail::shell(std::shared_ptr<Conn> conn, std::uint16_t cols, std::uint16_t rows) {
    auto c = std::make_shared<Shell::Channel>();
    c->conn = conn;
    c->cb.userdata = c.get();
    c->cb.channel_exit_status_function = [](ssh_session, ssh_channel, int status, void* u) {
        static_cast<Shell::Channel*>(u)->exit_status = static_cast<std::uint32_t>(status);
    };
    auto& link = *conn->link;
    std::lock_guard lock(link.mu);
    auto opened = open_channel(link, conn->host, c->cb);
    if (!opened) return std::unexpected(opened.error());
    c->channel = *opened;
    const auto refused = [&](std::string what) {
        if (!ssh_is_connected(link.ssh)) return detail::ssh_fail(conn->host, link.ssh);
        return fail(Errc::rejected, conn->host + (ssh_channel_is_closed(c->channel) ? " closed the shell channel at once" : " refused to open " + what));
    };
    if (ssh_channel_request_pty_size(c->channel, "xterm-256color", cols, rows) != SSH_OK) return refused("a terminal");
    if (ssh_channel_request_shell(c->channel) != SSH_OK) return refused("a shell");
    return std::make_shared<Shell>(std::move(c));
}

Shell::~Shell() { (void)close(); }

std::optional<std::string> Shell::read_for(std::chrono::milliseconds timeout) {
    auto& link = *c_->conn->link;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    char buf[16 * 1024];
    for (;;) {
        socket_t fd = SSH_INVALID_SOCKET;
        {
            std::lock_guard lock(link.mu);
            if (c_->done) return std::string();
            for (int stream = 0; stream < 2; ++stream) {
                if (const int n = ssh_channel_read_nonblocking(c_->channel, buf, sizeof buf, stream); n > 0) return std::string(buf, static_cast<std::size_t>(n));
            }
            const int out = ssh_channel_poll(c_->channel, 0), err = ssh_channel_poll(c_->channel, 1);
            c_->done = ssh_channel_is_closed(c_->channel) || !ssh_is_connected(link.ssh) || out == SSH_ERROR || err == SSH_ERROR;
            if (c_->done) return std::string();
            if (out > 0 || err > 0) continue; // read it now
            fd = ssh_get_fd(link.ssh);
        }
        // Wait for the server without the lock: holding it through the poll starved writers.
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (left <= 0) return std::nullopt;
        pollfd p{fd, POLLIN, 0};
        (void)::poll(&p, 1, static_cast<int>(std::min<std::int64_t>(left, detail::SLICE_MS)));
    }
}

bool Shell::closed() const {
    std::lock_guard lock(c_->conn->link->mu);
    return c_->done;
}

std::optional<std::uint32_t> Shell::exit_status() const {
    std::lock_guard lock(c_->conn->link->mu);
    return c_->exit_status;
}

Result<> Shell::write(std::string_view bytes) {
    std::lock_guard lock(c_->conn->link->mu);
    if (c_->hung_up) return fail(Errc::closed, "the shell on " + c_->conn->host + " is closed");
    if (ssh_channel_write(c_->channel, bytes.data(), static_cast<std::uint32_t>(bytes.size())) == SSH_ERROR)
        return detail::ssh_fail(c_->conn->host, c_->conn->link->ssh);
    return {};
}

Result<> Shell::resize(std::uint16_t cols, std::uint16_t rows) {
    std::lock_guard lock(c_->conn->link->mu);
    if (c_->hung_up) return fail(Errc::closed, "the shell on " + c_->conn->host + " is closed");
    if (ssh_channel_change_pty_size(c_->channel, cols, rows) == SSH_ERROR) return detail::ssh_fail(c_->conn->host, c_->conn->link->ssh);
    return {};
}

Result<> Shell::close() {
    std::lock_guard lock(c_->conn->link->mu);
    if (std::exchange(c_->hung_up, true) || !ssh_channel_is_open(c_->channel)) return {};
    ssh_channel_send_eof(c_->channel);
    if (ssh_channel_close(c_->channel) == SSH_ERROR) return detail::ssh_fail(c_->conn->host, c_->conn->link->ssh);
    return {};
}

// ---- SFTP ----

namespace detail {

namespace {

// The open SFTP channel, under the held link lock.
Result<sftp_session> sftp_of(Conn& c) {
    if (std::exchange(c.sftp_broken, false)) sftp_free(std::exchange(c.sftp, nullptr));
    if (c.sftp) return c.sftp;
    c.sftp = sftp_new(c.link->ssh);
    if (c.sftp && sftp_init(c.sftp) == SSH_OK) return c.sftp;
    if (c.sftp) sftp_free(std::exchange(c.sftp, nullptr));
    return fail(Errc::io, "sftp on " + c.host + ": " + ssh_get_error(c.link->ssh));
}

// The last operation's failure; a broken channel is dropped so the next call opens a new one.
std::unexpected<Error> sftp_error(Conn& c, std::string_view what, std::string_view path) {
    const int code = sftp_get_error(c.sftp);
    const auto errc = code == SSH_FX_NO_SUCH_FILE || code == SSH_FX_NO_SUCH_PATH ? Errc::not_found
                      : code == SSH_FX_OK || code == SSH_FX_CONNECTION_LOST || code == SSH_FX_NO_CONNECTION || code == SSH_FX_BAD_MESSAGE ? Errc::io
                                                                                                                                         : Errc::unknown;
    auto e = fail(errc, std::format("sftp on {}: {} {}: {}", c.host, what, path, errc == Errc::io ? ssh_get_error(c.link->ssh) : "status: " + std::to_string(code)));
    c.sftp_broken |= errc == Errc::io;
    return e;
}

Attrs attrs(sftp_attributes a) {
    Attrs out{a->size, a->permissions, a->mtime, a->type};
    sftp_attributes_free(a);
    return out;
}

// Writes `data` to a new handle on `path` opened with `flags`.
Result<> put(Conn& c, sftp_session s, const std::string& path, int flags, mode_t mode, std::string_view data) {
    sftp_file f = sftp_open(s, path.c_str(), flags, mode);
    if (!f) return sftp_error(c, "open", path);
    for (std::size_t off = 0; off < data.size();) {
        const auto n = sftp_write(f, data.data() + off, std::min<std::size_t>(data.size() - off, 32 * 1024));
        if (n <= 0) {
            auto e = sftp_error(c, "write", path);
            sftp_close(f);
            return e;
        }
        off += static_cast<std::size_t>(n);
    }
    if (sftp_close(f) != SSH_OK) return sftp_error(c, "close", path);
    return {};
}

} // namespace

#define LOA_SFTP(c)                                                                                                                        \
    std::lock_guard lock((c).link->mu);                                                                                                    \
    auto opened = sftp_of(c);                                                                                                              \
    if (!opened) return std::unexpected(opened.error());                                                                                   \
    sftp_session s = *opened

Result<std::string> sftp_realpath(Conn& c, const std::string& path) {
    LOA_SFTP(c);
    char* real = sftp_canonicalize_path(s, path.c_str());
    if (!real) return sftp_error(c, "realpath", path);
    std::string out(real);
    ssh_string_free_char(real);
    return out;
}

Result<std::optional<Attrs>> sftp_stat(Conn& c, const std::string& path) {
    LOA_SFTP(c);
    if (sftp_attributes a = sftp_stat(s, path.c_str())) return attrs(a);
    if (sftp_get_error(s) == SSH_FX_NO_SUCH_FILE) return std::nullopt;
    return sftp_error(c, "stat", path);
}

Result<std::string> sftp_read(Conn& c, const std::string& path, std::uint64_t max) {
    LOA_SFTP(c);
    sftp_file f = sftp_open(s, path.c_str(), O_RDONLY, 0);
    if (!f) return sftp_error(c, "open", path);
    std::unique_ptr<sftp_file_struct, decltype(&sftp_close)> owned(f, &sftp_close);
    sftp_attributes a = sftp_fstat(f);
    if (!a) return sftp_error(c, "stat", path);
    if (const auto size = attrs(a).size; size > max)
        return fail(Errc::invalid_argument, std::format("file {} is {} bytes, over the {} byte limit", path, size, max));
    std::string out;
    char buf[32 * 1024];
    for (ssize_t n; (n = sftp_read(f, buf, sizeof buf)) != 0;) {
        if (n < 0) return sftp_error(c, "read", path);
        if (out.size() + static_cast<std::size_t>(n) > max)
            return fail(Errc::invalid_argument, std::format("file {} is over the {} byte limit", path, max));
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

Result<std::vector<std::pair<std::string, Attrs>>> sftp_list(Conn& c, const std::string& path) {
    LOA_SFTP(c);
    sftp_dir dir = sftp_opendir(s, path.c_str());
    if (!dir) return sftp_error(c, "opendir", path);
    std::vector<std::pair<std::string, Attrs>> out;
    while (sftp_attributes a = sftp_readdir(s, dir)) {
        std::string name = a->name ? a->name : "";
        // readdir reports what the entry is, not what a link points to: lstat semantics.
        const bool link = a->type == SSH_FILEXFER_TYPE_SYMLINK;
        auto at = attrs(a);
        if (link) at.type = SSH_FILEXFER_TYPE_SYMLINK;
        if (name != "." && name != "..") out.emplace_back(std::move(name), at);
    }
    const bool ok = sftp_dir_eof(dir);
    sftp_closedir(dir);
    if (!ok) return sftp_error(c, "readdir", path);
    std::ranges::sort(out, {}, &std::pair<std::string, Attrs>::first);
    return out;
}

Result<bool> sftp_write(Conn& c, const std::string& path, std::string_view data) {
    LOA_SFTP(c);
    mode_t mode = 0644;
    if (sftp_attributes a = sftp_lstat(s, path.c_str())) mode = attrs(a).permissions & 07777;
    const auto slash = path.rfind('/');
    const auto tmp = path.substr(0, slash + 1) + "." + path.substr(slash + 1) + ".loa-" + runtime::text::random_hex(6);
    if (auto written = put(c, s, tmp, O_WRONLY | O_CREAT | O_EXCL, mode, data)) {
        // posix-rename@openssh.com replaces the target; a plain SFTPv3 rename refuses to.
        if (sftp_rename(s, tmp.c_str(), path.c_str()) == SSH_OK) return true;
        (void)sftp_unlink(s, tmp.c_str());
    } else if (written.error().code == Errc::io) {
        return std::unexpected(written.error());
    }
    if (!c.sftp) return fail(Errc::io, "sftp on " + c.host + ": channel lost");
    if (auto ok = put(c, s, path, O_WRONLY | O_CREAT | O_TRUNC, mode, data); !ok) return std::unexpected(ok.error());
    return false;
}

} // namespace detail

} // namespace loa::remote
