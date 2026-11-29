#include "loa/sandbox/providers.hpp"

#include <asio.hpp>

#include <cstdlib>
#include <format>
#include <fstream>
#include <iterator>
#include <thread>

#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/ssh.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/sandbox/isolation.hpp"
#include "loa/sandbox/service.hpp"
#include "process.hpp"

namespace loa::sandbox {

namespace fs = std::filesystem;
using contracts::Awaitable;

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
#else
constexpr std::string_view ARCH = "x86_64";
#endif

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

Awaitable<Result<std::unique_ptr<Sandbox>>> started(Result<std::unique_ptr<ProcessSandbox>> sandbox) {
    if (!sandbox) co_return std::unexpected(sandbox.error());
    co_return std::unique_ptr<Sandbox>(std::move(*sandbox));
}

std::string joined(const std::vector<std::string>& items) {
    std::string out;
    for (const auto& item : items) out += (out.empty() ? "" : ", ") + item;
    return out;
}

HostCommand docker(const fs::path& program, std::vector<std::string> args) {
    HostCommand cmd{program, std::move(args), std::nullopt, true, {}};
    for (const char* key : CLIENT_ENV) {
        if (const char* value = std::getenv(key)) cmd.env.emplace_back(key, value);
    }
    return cmd;
}

// Never prompts: the app has no terminal to answer on.
HostCommand remote(const fs::path& ssh, const std::string& host, std::string script) {
    return HostCommand{ssh, {"-T", "-o", "BatchMode=yes", "--", host, std::move(script)}};
}

Result<std::string> server_version(const fs::path& program) {
    auto spec = docker(program, {"version", "--format", "{{.Server.Version}}"});
    auto out = detail::run(detail::Spawn{spec.program, spec.args, std::nullopt, true, spec.env}, {}, std::chrono::seconds(5));
    if (!out && out.error().code() == ErrorCode::timeout) return std::unexpected(loa::Error(ErrorCode::timeout, "no answer within 5 s"));
    if (!out) return std::unexpected(out.error());
    if (!out->success()) {
        const auto err = detail::lossy_trim(out->err);
        return std::unexpected(loa::Error(ErrorCode::io, std::format("{}: {}", detail::status_string(out->status), err.substr(0, err.find('\n')))));
    }
    return detail::lossy_trim(out->out);
}

class PeerProvider final : public SandboxProvider {
  public:
    explicit PeerProvider(std::shared_ptr<PeerLink> link) : link_(std::move(link)) {}
    SandboxKind kind() const override { return SandboxKind::Peer; }
    std::string describe() const override {
        std::vector<std::string> peers;
        for (const auto& peer : link_->peers()) {
            auto name = link_->name(peer);
            peers.push_back(name ? std::format("{} ({})", peer, *name) : peer);
        }
        if (peers.empty()) return "a peer node that granted sandbox access (none right now); set options.peer";
        return "a peer node; set options.peer to one of " + joined(peers);
    }
    Awaitable<Result<std::unique_ptr<Sandbox>>> start(const SandboxSpec& spec) const override;

  private:
    std::shared_ptr<PeerLink> link_;
};

class PeerSandbox final : public Sandbox {
  public:
    explicit PeerSandbox(Channel channel) : channel_(std::move(channel)) {}
    std::optional<Channel> take_channel() override { return std::exchange(channel_, std::nullopt); }
    WorkspaceMode workspace_mode() const override { return WorkspaceMode::Copied; }
    Awaitable<Result<>> stop() override { co_return Result<>{}; }

  private:
    std::optional<Channel> channel_;
};

Awaitable<Result<std::unique_ptr<Sandbox>>> PeerProvider::start(const SandboxSpec& spec) const {
    if (!spec.options.peer) co_return std::unexpected(error::provider("peer", "peer is required"));
    const auto peer = *spec.options.peer;
    if (const auto known = link_->peers(); std::ranges::find(known, peer) == known.end())
        co_return std::unexpected(error::provider("peer", "no sandbox grant from peer " + peer));
    auto channel = co_await link_->open(peer);
    if (!channel) co_return std::unexpected(channel.error());
    co_return std::unique_ptr<Sandbox>(std::make_unique<PeerSandbox>(std::move(*channel)));
}

ProviderStatus status(SandboxKind kind, Availability availability, std::string detail) { return {kind, availability, std::move(detail)}; }

Awaitable<ProviderStatus> probe_local(const Machine& machine, const SandboxConfig&) {
    if (!machine.stub) co_return status(SandboxKind::Local, Availability::Unavailable, std::string(NO_STUB));
    co_return status(SandboxKind::Local, Availability::Ready,
                     std::format("Runs on this machine without OS isolation; isolated tasks use a {} checkout", backend_name()));
}

std::shared_ptr<SandboxProvider> build_local(const Machine& machine, const SandboxConfig&) {
    return machine.stub ? std::make_shared<LocalProvider>(*machine.stub) : nullptr;
}

Awaitable<ProviderStatus> probe_docker(const Machine& machine, const SandboxConfig& config) {
    constexpr auto kind = SandboxKind::Docker;
    if (WINDOWS) co_return status(kind, Availability::Unavailable, std::string(REMOTE_STUB_UNSUPPORTED));
    const auto program = machine.which("docker");
    if (!program) co_return status(kind, Availability::Unavailable, "Docker is not installed");
    if (!machine.stub) co_return status(kind, Availability::Unavailable, std::string(NO_STUB));
    auto version = co_await runtime::offload([program = *program] { return server_version(program); });
    if (!version) co_return status(kind, Availability::Unavailable, "The Docker daemon is not reachable: " + version.error().message());
    co_return status(kind, Availability::Ready, std::format("Docker {}, default image {}", *version, config.docker_image));
}

std::shared_ptr<SandboxProvider> build_docker(const Machine& machine, const SandboxConfig& config) {
    if (WINDOWS) return nullptr;
    auto program = machine.which("docker");
    if (!program || !machine.stub) return nullptr;
    return std::make_shared<DockerProvider>(*program, *machine.stub, config.docker_image, config.docker_network);
}

Awaitable<ProviderStatus> probe_ssh(const Machine& machine, const SandboxConfig& config) {
    constexpr auto kind = SandboxKind::Ssh;
    if (WINDOWS) co_return status(kind, Availability::Unavailable, std::string(REMOTE_STUB_UNSUPPORTED));
    if (!machine.which("ssh")) co_return status(kind, Availability::Unavailable, "No ssh client is installed");
    if (!machine.stub) co_return status(kind, Availability::Unavailable, std::string(NO_STUB));
    const auto list = ssh_hosts(config);
    if (list.empty()) co_return status(kind, Availability::NotConfigured, "Add a host to ~/.ssh/config or the sandbox settings");
    co_return status(kind, Availability::Ready, std::format("{}; hosts must run {} on {}", joined(list), OS, ARCH));
}

std::shared_ptr<SandboxProvider> build_ssh(const Machine& machine, const SandboxConfig& config) {
    if (WINDOWS) return nullptr;
    auto ssh = machine.which("ssh");
    if (!ssh || !machine.stub) return nullptr;
    return std::make_shared<SshProvider>(*ssh, ssh_hosts(config), *machine.stub);
}

Awaitable<ProviderStatus> probe_peer(const Machine& machine, const SandboxConfig&) {
    constexpr auto kind = SandboxKind::Peer;
    if (!machine.peers || !machine.peers->running()) co_return status(kind, Availability::Unavailable, "Peer networking is not running");
    // The user knows peers by name; the key stands in for an unnamed one.
    std::vector<std::string> names;
    for (const auto& peer : machine.peers->peers()) names.push_back(machine.peers->name(peer).value_or(peer));
    if (names.empty()) co_return status(kind, Availability::NotConfigured, "No peer has granted this device sandbox access");
    co_return status(kind, Availability::Ready, joined(names));
}

std::shared_ptr<SandboxProvider> build_peer(const Machine& machine, const SandboxConfig&) {
    if (!machine.peers || !machine.peers->running()) return nullptr;
    return std::make_shared<PeerProvider>(machine.peers);
}

} // namespace

std::span<const ProviderFactory> provider_factories() {
    static const ProviderFactory factories[] = {
        {SandboxKind::Local, probe_local, build_local},
        {SandboxKind::Docker, probe_docker, build_docker},
#ifdef LOA_SANDBOX_VM
        detail::FIRECRACKER_FACTORY,
        detail::QEMU_FACTORY,
#endif
        {SandboxKind::Ssh, probe_ssh, build_ssh},
        {SandboxKind::Peer, probe_peer, build_peer},
    };
    return factories;
}

std::optional<fs::path> find_stub() {
    std::vector<fs::path> candidates;
    if (const char* explicit_stub = std::getenv("LOA_SANDBOX_STUB")) candidates.emplace_back(explicit_stub);
    std::error_code ec;
    if (const auto exe = fs::read_symlink("/proc/self/exe", ec); !ec) {
        auto dir = exe.parent_path();
        for (int i = 0; i < 5 && !dir.empty(); ++i) {
            candidates.push_back(dir / STUB_NAME);
            if (dir == dir.parent_path()) break;
            dir = dir.parent_path();
        }
    }
    for (const auto& candidate : candidates) {
        if (auto found = runtime::exec::which(candidate)) return found;
    }
    return runtime::exec::which(fs::path(STUB_NAME));
}

std::vector<std::pair<std::string, std::string>> system_env() {
    std::vector<std::pair<std::string, std::string>> env;
    if (!WINDOWS) return env;
    for (const char* key : {"SystemRoot", "windir", "ComSpec", "PATHEXT"}) {
        if (const char* value = std::getenv(key)) env.emplace_back(key, value);
    }
    if (const char* root = std::getenv("SystemRoot")) {
        std::string sh;
        if (auto found = runtime::exec::which("sh")) sh = ";" + found->parent_path().string();
        env.emplace_back("PATH", std::format("{}\\System32;{}{}", root, root, sh));
    }
    return env;
}

std::string LocalProvider::describe() const {
    return "this machine, in the workspace or its isolated checkout; no OS level isolation";
}

Result<std::unique_ptr<ProcessSandbox>> LocalProvider::start_blocking(const SandboxSpec& spec) const {
    HostCommand cmd{stub_, {spec.workspace.string()}, spec.workspace, true, system_env()};
    cmd.env.insert(cmd.env.end(), spec.env.begin(), spec.env.end());
    return process("local", cmd, WorkspaceMode::Shared);
}

Awaitable<Result<std::unique_ptr<Sandbox>>> LocalProvider::start(const SandboxSpec& spec) const { return started(start_blocking(spec)); }

std::string DockerProvider::describe() const {
    return std::format("a Docker container (options.image, default {}; network {} unless options.network)", image_,
                       network_ ? "on" : "off");
}

HostCommand DockerProvider::run_command(const SandboxSpec& spec) const {
    const auto network = spec.options.network.value_or(network_) ? "bridge" : "none";
    auto cmd = docker(docker_, {"run", "--rm", "-i", "--name", spec.name, "--network", network, "--mount",
                                std::format("type=bind,src={},dst=/workspace", spec.workspace.string()), "--workdir", "/workspace",
                                "--mount", std::format("type=bind,src={},dst={},readonly", stub_.string(), MOUNTED_STUB)});
    if (spec.options.memory_mib) cmd.args.insert(cmd.args.end(), {"--memory", std::format("{}m", *spec.options.memory_mib)});
    if (spec.options.cpus) cmd.args.insert(cmd.args.end(), {"--cpus", std::to_string(*spec.options.cpus)});
    for (const auto& [key, value] : spec.env) cmd.args.insert(cmd.args.end(), {"--env", key + "=" + value});
    const auto image = spec.options.image && !spec.options.image->empty() ? *spec.options.image : image_;
    cmd.args.insert(cmd.args.end(), {image, std::string(MOUNTED_STUB), "/workspace"});
    return cmd;
}

Awaitable<Result<std::unique_ptr<Sandbox>>> DockerProvider::start(const SandboxSpec& spec) const {
    // `--rm` may have removed the container already when the stub exited.
    return started(process("docker", run_command(spec), WorkspaceMode::Shared,
                           Teardown{docker(docker_, {"rm", "-f", spec.name}), "No such container"}));
}

std::string SshProvider::describe() const {
    if (hosts_.empty()) return "an SSH host; set options.host";
    if (hosts_.size() == 1) return std::format("the SSH host {} (options.host may name another)", hosts_.front());
    return "an SSH host; set options.host to one of " + joined(hosts_);
}

Result<std::unique_ptr<Sandbox>> SshProvider::start_blocking(const SandboxSpec& spec) const {
    const auto host = spec.options.host ? *spec.options.host : hosts_.size() == 1 ? hosts_.front() : std::string();
    if (host.empty() || host.starts_with('-')) return std::unexpected(error::provider("ssh", "a valid host is required"));
    // The stub sits beside the workspace root, so copying out never brings it back.
    const auto dir = std::format("{}/{}", REMOTE_ROOT, spec.name);
    const auto q_root = runtime::exec::shell_quote(dir + "/workspace");
    const auto q_stub = runtime::exec::shell_quote(dir + "/loa-sandbox-stub");
    const auto cleanup = remote(ssh_, host, std::format("rm -rf -- {}", runtime::exec::shell_quote(dir)));
    std::ifstream file(local_stub_, std::ios::binary);
    if (!file) return std::unexpected(error::os(local_stub_.string(), errno));
    const std::string binary{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    // One round trip creates the private directory and receives the stub on stdin.
    const auto setup = remote(ssh_, host, std::format("umask 077 && mkdir -p -- {} && cat > {} && chmod 700 -- {}", q_root, q_stub, q_stub));
    auto upload = detail::run(detail::Spawn{setup.program, setup.args}, binary);
    if (!upload) return std::unexpected(upload.error());
    if (!upload->success()) {
        (void)detail::run(detail::Spawn{cleanup.program, cleanup.args});
        return std::unexpected(error::provider(
            "ssh", std::format("stub upload failed ({}): {}", detail::status_string(upload->status), detail::lossy_trim(upload->err))));
    }
    auto sandbox = process("ssh", remote(ssh_, host, std::format("exec {} {}", q_stub, q_root)), WorkspaceMode::Copied, Teardown{cleanup, {}});
    if (!sandbox) return std::unexpected(sandbox.error());
    return std::unique_ptr<Sandbox>(std::move(*sandbox));
}

Awaitable<Result<std::unique_ptr<Sandbox>>> SshProvider::start(const SandboxSpec& spec) const {
    co_return co_await runtime::offload([this, spec] { return start_blocking(spec); });
}

std::vector<std::string> ssh_hosts(const SandboxConfig& config) {
    if (!config.ssh_hosts.empty()) return config.ssh_hosts;
    if (auto home = runtime::fs::home()) return runtime::ssh::aliases(*home / ".ssh/config");
    return {};
}

Result<> serve_stub_blocking(Channel channel, const fs::path& stub) {
    auto root = runtime::TempDir::create();
    if (!root) return std::unexpected(root.error());
    auto sandbox = process("peer", HostCommand{stub, {root->path().string()}, root->path(), true, system_env()}, WorkspaceMode::Copied);
    if (!sandbox) return std::unexpected(sandbox.error());
    auto stub_channel = (*sandbox)->take_channel();
    // Copies `from` to `to` until either ends; the error of the read, or of the write when `own_write`.
    const auto copy = [](ByteReader& from, ByteWriter& to, bool own_write) -> Result<> {
        std::string buf(64 * 1024, '\0');
        Result<> result;
        for (;;) {
            auto n = from.read(buf);
            if (!n) {
                result = std::unexpected(n.error());
                break;
            }
            if (*n == 0) break;
            if (auto w = to.write_all(std::string_view(buf).substr(0, *n)); !w) {
                if (own_write) result = std::unexpected(w.error());
                break;
            }
        }
        (void)to.shutdown();
        return result;
    };
    // Closing the stub's stdin ends it, which ends the outbound copy.
    Result<> inbound;
    std::jthread in([&] { inbound = copy(*channel.reader, *stub_channel->writer, false); });
    auto outbound = copy(*stub_channel->reader, *channel.writer, true);
    // The stub ended; stop it so the inbound stream may close too.
    auto stopped = (*sandbox)->stop_blocking();
    in.join();
    if (!stopped) return stopped;
    if (!inbound) return inbound;
    return outbound;
}

} // namespace loa::sandbox
