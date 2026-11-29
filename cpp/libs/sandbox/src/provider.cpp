// The provider table: local process, docker, firecracker and qemu (`LOA_SANDBOX_VM`), ssh and
// peer. Each runs the stub somewhere and hands back a channel to it.

#include <algorithm>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <thread>

#include "loa/runtime/exec.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/proc.hpp"
#include "loa/runtime/ssh.hpp"
#include "loa/runtime/tempfile.hpp"
#include "proto.hpp"

#if defined(LOA_SANDBOX_VM) && defined(__linux__)
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace loa::sandbox {

namespace {

#ifdef _WIN32
constexpr bool WINDOWS = true;
constexpr std::string_view OS = "windows";
#elif defined(__APPLE__)
constexpr bool WINDOWS = false;
constexpr std::string_view OS = "macos";
#else
constexpr bool WINDOWS = false;
constexpr std::string_view OS = "linux";
#endif
#if defined(__aarch64__)
constexpr std::string_view ARCH = "aarch64";
constexpr std::string_view QEMU = "qemu-system-aarch64";
#else
constexpr std::string_view ARCH = "x86_64";
constexpr std::string_view QEMU = "qemu-system-x86_64";
#endif

constexpr std::string_view KIND_NAMES[] = {"local", "docker", "firecracker", "vm", "ssh", "peer"};
// Docker and SSH run the stub inside a Linux guest; a Windows host only has a Windows stub.
constexpr std::string_view REMOTE_STUB_UNSUPPORTED = "the sandbox stub on Windows runs only on the local provider";
// Where the host stub is mounted, read only, inside a container.
constexpr std::string_view MOUNTED_STUB = "/opt/loa/loa-sandbox-stub";
// Where SSH runs get their private directories on the host.
constexpr std::string_view REMOTE_ROOT = "/tmp/loa-sandbox";
// Host variables the Docker CLI needs to find its daemon; they never reach the container.
constexpr const char* CLIENT_ENV[] = {
    "PATH", "HOME", "XDG_RUNTIME_DIR", "DOCKER_HOST", "DOCKER_CONTEXT", "DOCKER_CONFIG", "DOCKER_CERT_PATH", "DOCKER_TLS_VERIFY",
    // Windows: where processes find the system, and the user profile that holds `.docker`.
    "SystemRoot", "windir", "ComSpec", "PATHEXT", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "ProgramData", "ProgramFiles",
};

using Started = Result<std::unique_ptr<Sandbox>>;

std::unexpected<Error> provider_error(std::string_view provider, std::string msg) {
    return fail(Errc::unknown, std::format("{}: {}", provider, msg));
}

std::string joined(const std::vector<std::string>& items) {
    std::string out;
    for (const auto& item : items) out += (out.empty() ? "" : ", ") + item;
    return out;
}

ProviderStatus status(Kind kind, Availability a, std::string detail) { return {kind, a, std::move(detail)}; }

std::optional<fs::path> which(std::string_view name) { return runtime::exec::which(fs::path(name)); }

// What Windows processes need to start at all; empty on Unix.
std::vector<std::pair<std::string, std::string>> system_env() {
    std::vector<std::pair<std::string, std::string>> env;
    if (!WINDOWS) return env;
    for (const char* key : {"SystemRoot", "windir", "ComSpec", "PATHEXT"}) {
        if (const char* value = std::getenv(key)) env.emplace_back(key, value);
    }
    if (const char* root = std::getenv("SystemRoot")) {
        const auto sh = which("sh");
        env.emplace_back("PATH", std::format("{}\\System32;{}{}", root, root, sh ? ";" + sh->parent_path().string() : ""));
    }
    return env;
}

runtime::ProcSpec docker_cli(const fs::path& docker, std::vector<std::string> args) {
    runtime::ProcSpec spec{.program = docker, .args = std::move(args), .inherit_env = false};
    for (const char* key : CLIENT_ENV) {
        if (const char* value = std::getenv(key)) spec.env.emplace_back(key, value);
    }
    return spec;
}

// Never prompts: the app has no terminal to answer on.
std::vector<std::string> ssh_argv(const fs::path& ssh, const std::string& host, std::string script) {
    return {ssh.string(), "-T", "-o", "BatchMode=yes", "--", host, std::move(script)};
}

runtime::ProcSpec argv_spec(const std::vector<std::string>& argv) { return {.program = argv.front(), .args = {argv.begin() + 1, argv.end()}}; }

// The stub on the stdio of a host process (stderr discarded).
Started spawn(std::string_view provider, runtime::ProcSpec spec, WorkspaceMode mode, std::optional<std::vector<std::string>> teardown = {},
              std::string gone = {}) {
    spec.in = spec.out = runtime::Stdio::pipe;
    spec.err = runtime::Stdio::null;
    auto p = runtime::Process::spawn(spec);
    if (!p) return provider_error(provider, p.error().msg);
    auto proc = std::make_shared<runtime::Process>(std::move(*p));
    return std::unique_ptr<Sandbox>(new Sandbox{wire::process_channel(proc), mode, std::string(provider), proc, std::move(teardown), std::move(gone)});
}

std::vector<std::string> ssh_hosts(const Config& config) {
    if (!config.ssh_hosts.empty()) return config.ssh_hosts;
    if (auto home = runtime::fs::home()) return runtime::ssh::aliases(*home / ".ssh/config");
    return {};
}

// ---- local ----

ProviderStatus local_check(const Machine& m, const Config&, bool) {
    if (!m.stub) return status(Kind::local, Availability::unavailable, std::string(NO_STUB));
    return status(Kind::local, Availability::ready,
                  std::format("Runs on this machine without OS isolation; isolated tasks use a {} checkout", checkout_backend()));
}
std::string local_describe(const Machine&, const Config&) {
    return "this machine, in the workspace or its isolated checkout; no OS level isolation";
}
Started local_start(const Machine& m, const Config&, const Spec& spec) {
    runtime::ProcSpec cmd{.program = *m.stub, .args = {spec.workspace.string()}, .env = system_env(), .inherit_env = false, .cwd = spec.workspace};
    cmd.env.insert(cmd.env.end(), spec.env.begin(), spec.env.end());
    return spawn("local", std::move(cmd), WorkspaceMode::shared);
}

// ---- docker: mounts the workspace and the host stub ----

ProviderStatus docker_check(const Machine& m, const Config& c, bool deep) {
    constexpr auto kind = Kind::docker;
    if (WINDOWS) return status(kind, Availability::unavailable, std::string(REMOTE_STUB_UNSUPPORTED));
    const auto docker = which("docker");
    if (!docker) return status(kind, Availability::unavailable, "Docker is not installed");
    if (!m.stub) return status(kind, Availability::unavailable, std::string(NO_STUB));
    if (!deep) return status(kind, Availability::ready, "Docker");
    auto out = runtime::run(docker_cli(*docker, {"version", "--format", "{{.Server.Version}}"}), {}, std::chrono::seconds(5));
    if (!out || !out->status.ok()) {
        const auto why = !out ? out.error().msg : wire::lossy(out->err, true);
        return status(kind, Availability::unavailable, "The Docker daemon is not reachable: " + why.substr(0, why.find('\n')));
    }
    return status(kind, Availability::ready, std::format("Docker {}, default image {}", wire::lossy(out->out, true), c.docker_image));
}
std::string docker_describe(const Machine&, const Config& c) {
    return std::format("a Docker container (options.image, default {}; network {} unless options.network)", c.docker_image,
                       c.docker_network ? "on" : "off");
}
Started docker_start(const Machine& m, const Config& c, const Spec& spec) {
    const auto docker = which("docker");
    if (!docker || !m.stub) return provider_error("docker", "Docker or the stub is missing");
    auto cmd = docker_cli(*docker, {"run", "--rm", "-i", "--name", spec.name, "--network", spec.options.network.value_or(c.docker_network) ? "bridge" : "none",
                                    "--mount", std::format("type=bind,src={},dst=/workspace", spec.workspace.string()), "--workdir", "/workspace",
                                    "--mount", std::format("type=bind,src={},dst={},readonly", m.stub->string(), MOUNTED_STUB)});
    if (spec.options.memory_mib) cmd.args.insert(cmd.args.end(), {"--memory", std::format("{}m", *spec.options.memory_mib)});
    if (spec.options.cpus) cmd.args.insert(cmd.args.end(), {"--cpus", std::to_string(*spec.options.cpus)});
    for (const auto& [key, value] : spec.env) cmd.args.insert(cmd.args.end(), {"--env", key + "=" + value});
    const auto image = spec.options.image && !spec.options.image->empty() ? *spec.options.image : c.docker_image;
    cmd.args.insert(cmd.args.end(), {image, std::string(MOUNTED_STUB), "/workspace"});
    // `--rm` may have removed the container already when the stub exited.
    return spawn("docker", std::move(cmd), WorkspaceMode::shared, std::vector<std::string>{docker->string(), "rm", "-f", spec.name},
                 "No such container");
}

// ---- ssh: the host's ssh client runs the uploaded stub (which must suit the remote OS and CPU) ----

ProviderStatus ssh_check(const Machine& m, const Config& c, bool) {
    constexpr auto kind = Kind::ssh;
    if (WINDOWS) return status(kind, Availability::unavailable, std::string(REMOTE_STUB_UNSUPPORTED));
    if (!which("ssh")) return status(kind, Availability::unavailable, "No ssh client is installed");
    if (!m.stub) return status(kind, Availability::unavailable, std::string(NO_STUB));
    const auto hosts = ssh_hosts(c);
    if (hosts.empty()) return status(kind, Availability::not_configured, "Add a host to ~/.ssh/config or the sandbox settings");
    return status(kind, Availability::ready, std::format("{}; hosts must run {} on {}", joined(hosts), OS, ARCH));
}
std::string ssh_describe(const Machine&, const Config& c) {
    const auto hosts = ssh_hosts(c);
    if (hosts.size() == 1) return std::format("the SSH host {} (options.host may name another)", hosts.front());
    return "an SSH host; set options.host to one of " + joined(hosts);
}
Started ssh_start(const Machine& m, const Config& c, const Spec& spec) {
    const auto hosts = ssh_hosts(c);
    const auto host = spec.options.host ? *spec.options.host : hosts.size() == 1 ? hosts.front() : std::string();
    const auto ssh = which("ssh");
    if (host.empty() || host.starts_with('-')) return provider_error("ssh", "a valid host is required");
    if (!ssh || !m.stub) return provider_error("ssh", "ssh or the stub is missing");
    // The stub sits beside the workspace root, so copying out never brings it back.
    const auto dir = std::format("{}/{}", REMOTE_ROOT, spec.name);
    const auto q_root = runtime::exec::shell_quote(dir + "/workspace"), q_stub = runtime::exec::shell_quote(dir + "/loa-sandbox-stub");
    const auto cleanup = ssh_argv(*ssh, host, "rm -rf -- " + runtime::exec::shell_quote(dir));
    std::ifstream file(*m.stub, std::ios::binary);
    if (!file) return fail(Errc::not_found, "can't read " + m.stub->string());
    const std::string binary{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    // One round trip creates the private directory and receives the stub on stdin.
    auto upload = runtime::run(argv_spec(ssh_argv(*ssh, host, std::format("umask 077 && mkdir -p -- {} && cat > {} && chmod 700 -- {}", q_root, q_stub, q_stub))),
                               binary);
    if (!upload || !upload->status.ok()) {
        (void)runtime::run(argv_spec(cleanup));
        return provider_error("ssh", "stub upload failed: " + (upload ? upload->status.to_string() + ": " + wire::lossy(upload->err, true) : upload.error().msg));
    }
    return spawn("ssh", argv_spec(ssh_argv(*ssh, host, std::format("exec {} {}", q_stub, q_root))), WorkspaceMode::copied, cleanup);
}

// ---- peer: a node that granted this one sandbox access ----

ProviderStatus peer_check(const Machine& m, const Config&, bool) {
    if (!m.peers) return status(Kind::peer, Availability::unavailable, "Peer networking is not running");
    // The user knows peers by name; the key stands in for an unnamed one.
    std::vector<std::string> names;
    for (const auto& peer : m.peers->peers()) names.push_back(m.peers->name(peer).value_or(peer));
    if (names.empty()) return status(Kind::peer, Availability::not_configured, "No peer has granted this device sandbox access");
    return status(Kind::peer, Availability::ready, joined(names));
}
std::string peer_describe(const Machine& m, const Config&) {
    std::vector<std::string> peers;
    for (const auto& peer : m.peers->peers()) {
        auto name = m.peers->name(peer);
        peers.push_back(name ? std::format("{} ({})", peer, *name) : peer);
    }
    return "a peer node; set options.peer to one of " + joined(peers);
}
Started peer_start(const Machine& m, const Config&, const Spec& spec) {
    if (!m.peers) return provider_error("peer", "peer networking is not running");
    if (!spec.options.peer) return provider_error("peer", "peer is required");
    if (const auto known = m.peers->peers(); std::ranges::find(known, *spec.options.peer) == known.end())
        return provider_error("peer", "no sandbox grant from peer " + *spec.options.peer);
    auto channel = m.peers->open(*spec.options.peer);
    if (!channel) return std::unexpected(channel.error());
    auto sandbox = std::make_unique<Sandbox>();
    sandbox->channel = std::move(*channel);
    sandbox->mode = WorkspaceMode::copied;
    sandbox->provider = "peer";
    return sandbox;
}

#ifdef LOA_SANDBOX_VM
// ---- qemu: a raw disk booted with `-snapshot`, so it never changes ----

ProviderStatus qemu_check(const Machine&, const Config& c, bool) {
    if (!which(QEMU)) return status(Kind::vm, Availability::unavailable, std::format("{} is not installed", QEMU));
    if (!c.vm_disk) return status(Kind::vm, Availability::not_configured, "Set a guest disk image whose init runs loa-sandbox-stub on the first serial port");
    return status(Kind::vm, Availability::ready,
                  std::format("Disk {}, {}", c.vm_disk->string(), runtime::exec::kvm_available() ? "KVM accelerated" : "without KVM (slow)"));
}
std::string qemu_describe(const Machine&, const Config&) {
    return "a qemu virtual machine (options.network to allow network); the workspace is copied in and out";
}
Started qemu_start(const Machine&, const Config& c, const Spec& spec) {
    const auto qemu = which(QEMU);
    if (!qemu || !c.vm_disk) return provider_error("vm", "qemu or the disk image is missing");
    runtime::ProcSpec cmd{.program = *qemu,
                          .args = {"-display", "none", "-monitor", "none", "-serial", "stdio", "-snapshot", "-m",
                                   std::to_string(spec.options.memory_mib.value_or(512)), "-smp", std::to_string(spec.options.cpus.value_or(1)),
                                   "-drive", std::format("file={},format=raw,if=virtio", c.vm_disk->string()), "-nic",
                                   spec.options.network == true ? "user,model=virtio-net-pci" : "none"}};
    if (runtime::exec::kvm_available()) cmd.args.insert(cmd.args.end(), {"-accel", "kvm"});
    if (c.vm_kernel) cmd.args.insert(cmd.args.end(), {"-kernel", c.vm_kernel->string(), "-append", "console=ttyS0 root=/dev/vda rw"});
    return spawn("vm", std::move(cmd), WorkspaceMode::copied);
}

// ---- firecracker: configured through its API socket (Linux only) ----

ProviderStatus firecracker_check(const Machine&, const Config& c, bool) {
    constexpr auto kind = Kind::firecracker;
#if !defined(__linux__)
    (void)c;
    return status(kind, Availability::unavailable, "Firecracker needs Linux (KVM)");
#else
    if (!which("firecracker")) return status(kind, Availability::unavailable, "Firecracker is not installed");
    if (!runtime::exec::kvm_available()) return status(kind, Availability::unavailable, "/dev/kvm is not accessible");
    if (!c.firecracker_kernel || !c.firecracker_rootfs)
        return status(kind, Availability::not_configured, "Set a guest kernel and a rootfs whose init runs loa-sandbox-stub on ttyS0");
    return status(kind, Availability::ready, std::format("Kernel {}, rootfs {}", c.firecracker_kernel->string(), c.firecracker_rootfs->string()));
#endif
}
std::string firecracker_describe(const Machine&, const Config&) {
    return "a Firecracker microVM without network; the workspace is copied in and out";
}

#if defined(__linux__)
Result<> firecracker_api(const fs::path& socket_path, std::string_view path, const runtime::json::Value& body_json) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return fail(Errc::io, "socket failed");
    const std::unique_ptr<const int, void (*)(const int*)> close_fd(&fd, [](const int* f) { ::close(*f); });
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const auto name = socket_path.string();
    if (name.size() >= sizeof addr.sun_path) return provider_error("firecracker", "API socket path is too long");
    std::ranges::copy(name, addr.sun_path);
    if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) < 0) return fail(Errc::io, "connecting " + name);
    const auto body = runtime::json::dump(body_json);
    const auto request = std::format("PUT {} HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                                     path, body.size(), body);
    for (std::string_view rest = request; !rest.empty();) {
        const auto n = ::send(fd, rest.data(), rest.size(), MSG_NOSIGNAL);
        if (n >= 0) rest.remove_prefix(static_cast<std::size_t>(n));
        else if (errno != EINTR) return fail(Errc::io, "writing " + name);
    }
    std::string response;
    char buf[4096];
    for (ssize_t n; (n = ::read(fd, buf, sizeof buf)) != 0;) {
        if (n > 0) response.append(buf, static_cast<std::size_t>(n));
        else if (errno != EINTR) return fail(Errc::io, "reading " + name);
    }
    if (response.starts_with("HTTP/1.1 2") || response.starts_with("HTTP/1.0 2")) return {};
    return provider_error("firecracker", std::format("{}: {}", path, response));
}
#endif

Started firecracker_start(const Machine&, const Config& c, const Spec& spec) {
#if !defined(__linux__)
    (void)c, (void)spec;
    return provider_error("firecracker", "Firecracker needs Linux (KVM)");
#else
    namespace json = runtime::json;
    const auto firecracker = which("firecracker");
    if (!firecracker || !c.firecracker_kernel || !c.firecracker_rootfs) return provider_error("firecracker", "not configured");
    if (spec.options.network == true) return provider_error("firecracker", "network access requires a configured guest TAP device");
    // Runs never change the configured image and leave nothing behind.
    auto pattern = (fs::temp_directory_path() / "loa-fc-XXXXXX").string();
    if (!::mkdtemp(pattern.data())) return fail(Errc::io, "mkdtemp failed");
    const fs::path run_dir(pattern);
    const auto socket = run_dir / "api.sock", rootfs = run_dir / "rootfs";
    std::error_code ec;
    fs::copy_file(*c.firecracker_rootfs, rootfs, ec);
    if (ec) return provider_error("firecracker", std::format("copying {}: {}", c.firecracker_rootfs->string(), ec.message()));
    auto sandbox = spawn("firecracker", {.program = *firecracker, .args = {"--api-sock", socket.string()}}, WorkspaceMode::copied,
                         std::vector<std::string>{"rm", "-rf", "--", run_dir.string()});
    if (!sandbox) return sandbox;
    for (int i = 0; i < 100 && !fs::exists(socket, ec); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const std::pair<std::string_view, json::Value> calls[] = {
        {"/machine-config", json::Object{{"vcpu_count", std::uint64_t{spec.options.cpus.value_or(1)}},
                                         {"mem_size_mib", std::uint64_t{spec.options.memory_mib.value_or(512)}}}},
        {"/boot-source", json::Object{{"kernel_image_path", c.firecracker_kernel->string()}, {"boot_args", "console=ttyS0 reboot=k panic=1 pci=off"}}},
        {"/drives/rootfs", json::Object{{"drive_id", "rootfs"}, {"path_on_host", rootfs.string()}, {"is_root_device", true}, {"is_read_only", false}}},
        {"/actions", json::Object{{"action_type", "InstanceStart"}}},
    };
    for (const auto& [path, body] : calls) {
        if (auto r = firecracker_api(socket, path, body); !r) return std::unexpected(r.error());
    }
    return sandbox;
#endif
}
#endif

constexpr Provider PROVIDERS[] = {
    {Kind::local, local_check, local_describe, local_start},
    {Kind::docker, docker_check, docker_describe, docker_start},
#ifdef LOA_SANDBOX_VM
    {Kind::firecracker, firecracker_check, firecracker_describe, firecracker_start},
    {Kind::vm, qemu_check, qemu_describe, qemu_start},
#endif
    {Kind::ssh, ssh_check, ssh_describe, ssh_start},
    {Kind::peer, peer_check, peer_describe, peer_start},
};

} // namespace

std::string_view to_string(Kind kind) noexcept { return KIND_NAMES[static_cast<std::size_t>(kind)]; }

std::optional<Kind> parse_kind(std::string_view name) noexcept {
    const auto it = std::ranges::find(KIND_NAMES, name);
    if (it == std::end(KIND_NAMES)) return std::nullopt;
    return static_cast<Kind>(it - std::begin(KIND_NAMES));
}

std::span<const Provider> providers() { return PROVIDERS; }

const Provider* find_provider(Kind kind) {
    const auto it = std::ranges::find(PROVIDERS, kind, &Provider::kind);
    return it == std::end(PROVIDERS) ? nullptr : &*it;
}

Machine Machine::self() { return Machine{find_stub(), std::nullopt}; }

std::optional<fs::path> find_stub() {
    std::vector<fs::path> candidates;
    if (const char* explicit_stub = std::getenv("LOA_SANDBOX_STUB")) candidates.emplace_back(explicit_stub);
    std::error_code ec;
    if (const auto exe = fs::read_symlink("/proc/self/exe", ec); !ec) {
        for (auto dir = exe.parent_path(); candidates.size() < 6 && !dir.empty(); dir = dir.parent_path()) {
            candidates.push_back(dir / STUB_NAME);
            if (dir == dir.parent_path()) break;
        }
    }
    for (const auto& candidate : candidates) {
        if (auto found = runtime::exec::which(candidate)) return found;
    }
    return which(STUB_NAME);
}

Result<> Sandbox::stop() {
    if (auto argv = std::exchange(teardown, std::nullopt)) {
        auto out = runtime::run(argv_spec(*argv));
        if (!out) return provider_error(provider, "teardown failed (" + out.error().msg + ")");
        const auto err = wire::lossy(out->err, true);
        if (!out->status.ok() && (gone.empty() || err.find(gone) == std::string::npos))
            return provider_error(provider, std::format("teardown failed ({}: {})", out->status.to_string(), err.substr(0, err.find('\n'))));
    }
    if (channel.close) channel.close();
    if (!process) return {};
    if (!process->try_wait()) process->kill_tree();
    auto waited = process->wait();
    if (!waited) return std::unexpected(waited.error());
    return {};
}

Sandbox::~Sandbox() {
    if (!teardown) return;
    auto p = runtime::Process::spawn(argv_spec(*teardown));
    if (p) std::thread([p = std::move(*p)]() mutable { (void)p.wait(); }).detach();
}

Result<> serve_stub(Channel channel, const fs::path& stub) {
    auto root = runtime::TempDir::create();
    if (!root) return std::unexpected(root.error());
    auto sandbox = spawn("peer", {.program = stub, .args = {root->path().string()}, .env = system_env(), .inherit_env = false, .cwd = root->path()},
                         WorkspaceMode::copied);
    if (!sandbox) return std::unexpected(sandbox.error());
    auto& inner = (*sandbox)->channel;
    // Copies until either side ends; the error of the read, or of the write when `own_write`.
    const auto copy = [](const Channel& from, const Channel& to, bool own_write) -> Result<> {
        std::string buf(64 * 1024, '\0');
        Result<> result;
        for (;;) {
            auto n = from.read(buf);
            if (!n || *n == 0) {
                if (!n) result = std::unexpected(n.error());
                break;
            }
            if (auto w = to.write(std::string_view(buf).substr(0, *n)); !w) {
                if (own_write) result = std::unexpected(w.error());
                break;
            }
        }
        to.close();
        return result;
    };
    // Closing the stub's stdin ends it, which ends the outbound copy.
    Result<> inbound;
    std::jthread in([&] { inbound = copy(channel, inner, false); });
    auto outbound = copy(inner, channel, true);
    // The stub ended; stop it so the inbound stream may close too.
    auto stopped = (*sandbox)->stop();
    in.join();
    if (!stopped) return stopped;
    if (!inbound) return inbound;
    return outbound;
}

} // namespace loa::sandbox
