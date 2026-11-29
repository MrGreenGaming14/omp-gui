#pragma once

// A loopback OpenSSH `sshd` (unprivileged) and an `ssh-agent` holding one generated key, wired to
// a `Service` whose host `box` is the server. `sshd` comes from `LOA_SSHD`, `/usr/sbin/sshd` or
// `~/.cache/loa/openssh-server/usr/sbin/sshd`; tests that need it skip when none is found.

#include <doctest/doctest.h>

#include <netinet/in.h>
#include <pwd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <fstream>
#include <sstream>
#include <thread>

#include "loa/remote/remote.hpp"
#include "loa/runtime/proc.hpp"
#include "loa/runtime/tempfile.hpp"

namespace rm = loa::remote;
namespace fs = std::filesystem;

inline std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

inline void spit(const fs::path& p, std::string_view text) { std::ofstream(p, std::ios::binary) << text; }

inline std::optional<fs::path> sshd_path() {
    for (const auto* env : {std::getenv("LOA_SSHD")}) {
        if (env && *env) return fs::path(env);
    }
    for (const fs::path p : {fs::path("/usr/sbin/sshd"), fs::path(std::getenv("HOME")) / ".cache/loa/openssh-server/usr/sbin/sshd"}) {
        if (fs::exists(p)) return p;
    }
    return std::nullopt;
}

inline void keygen(const fs::path& path) {
    REQUIRE(loa::runtime::run({.program = "ssh-keygen", .args = {"-q", "-t", "ed25519", "-N", "", "-C", "t", "-f", path.string()}}).has_value());
}

inline std::string user() { return ::getpwuid(::getuid())->pw_name; }

struct Sshd {
    loa::runtime::TempDir dir = std::move(*loa::runtime::TempDir::create());
    fs::path agent_sock = dir.path() / "agent.sock";
    std::optional<loa::runtime::Process> agent, sshd;
    std::uint16_t port = 0;
    rm::PublicKey host_key;
    std::shared_ptr<rm::Service> service;

    // `authorized`: whether the server accepts the agent's key; `known`: the known_hosts text
    // (none trusts the server's key).
    explicit Sshd(rm::HostLimits limits, bool authorized = true, std::optional<std::string> known = std::nullopt) {
        const auto d = dir.path();
        agent = std::move(*loa::runtime::Process::spawn({.program = "ssh-agent", .args = {"-D", "-a", agent_sock.string()}, .out = loa::runtime::Stdio::null}));
        for (int i = 0; i < 300 && !fs::exists(agent_sock); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        keygen(d / "user_key");
        keygen(d / "stranger");
        REQUIRE(loa::runtime::run({.program = "ssh-add", .args = {"-q", (d / "user_key").string()}, .env = {{"SSH_AUTH_SOCK", agent_sock.string()}}})->status.ok());
        keygen(d / "host_key");
        host_key = *rm::PublicKey::from_openssh(slurp(d / "host_key.pub"));
        spit(d / "authorized_keys", slurp(d / (authorized ? "user_key.pub" : "stranger.pub")));
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{.sin_family = AF_INET, .sin_port = 0, .sin_addr = {htonl(INADDR_LOOPBACK)}};
        socklen_t len = sizeof addr;
        ::bind(fd, reinterpret_cast<sockaddr*>(&addr), len);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
        ::close(fd);
        port = ntohs(addr.sin_port);
        const auto sftp = sshd_path()->parent_path().parent_path() / "lib/openssh/sftp-server";
        spit(d / "sshd_config", std::format("Port {}\nListenAddress 127.0.0.1\nHostKey {}\nPidFile {}\nAuthorizedKeysFile {}\nStrictModes no\nUsePAM no\n"
                                            "PasswordAuthentication no\nAllowTcpForwarding yes\nPermitTTY yes\nLogLevel DEBUG1\nSubsystem sftp {}\n",
                                            port, (d / "host_key").string(), (d / "pid").string(), (d / "authorized_keys").string(),
                                            fs::exists(sftp) ? sftp.string() : "/usr/lib/openssh/sftp-server"));
        sshd = std::move(*loa::runtime::Process::spawn({.program = *sshd_path(), .args = {"-D", "-e", "-f", (d / "sshd_config").string()}, .err = loa::runtime::Stdio::pipe}));
        std::string log;
        char buf[4096];
        while (log.find("Server listening") == std::string::npos) {
            auto n = sshd->read_err(buf);
            REQUIRE((n && *n > 0));
            log.append(buf, *n);
        }
        spit(d / "known_hosts", known.value_or(known_line()));
        auto audit = rm::Audit::open(":memory:");
        REQUIRE(audit);
        service = std::make_shared<rm::Service>(*audit, rm::ServiceConfig{{d / "known_hosts"}, d / "known_hosts", agent_sock});
        service->set_hosts({rm::Host{"box", {"127.0.0.1", "127.0.0.1", port, user(), {}}, {}, std::move(limits)}});
    }
    [[nodiscard]] std::string known_line() const { return "[127.0.0.1]:" + std::to_string(port) + " " + host_key.to_openssh() + "\n"; }
    [[nodiscard]] rm::AuditRecord last() const { return service->audit().query({.limit = 1})->front(); }
};

// Every path allowed, writes and commands auto-approved.
inline rm::HostLimits open_limits() { return {.allowed_paths = {"/"}, .auto_approve_writes = true, .auto_approve_commands = true}; }
