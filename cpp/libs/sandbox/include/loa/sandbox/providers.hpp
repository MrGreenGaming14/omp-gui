#pragma once

// The built in providers: local, docker, ssh, peer and, with `LOA_SANDBOX_VM`, firecracker and qemu.

#include "loa/sandbox/provider.hpp"

namespace loa::sandbox {

inline constexpr std::string_view STUB_NAME = "loa-sandbox-stub";
// Protocol name for peer sandbox streams on the node's router.
inline constexpr std::string_view PEER_PROTOCOL = "loa-sandbox";

// `LOA_SANDBOX_STUB`, then next to the running executable or up to five directories above, then `PATH`.
[[nodiscard]] std::optional<std::filesystem::path> find_stub();
// What Windows processes need to start at all; empty on Unix.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> system_env();

// The stub is a child in the host workspace.
class LocalProvider final : public SandboxProvider {
  public:
    explicit LocalProvider(std::filesystem::path stub) : stub_(std::move(stub)) {}
    [[nodiscard]] SandboxKind kind() const override { return SandboxKind::Local; }
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] contracts::Awaitable<Result<std::unique_ptr<Sandbox>>> start(const SandboxSpec& spec) const override;
    [[nodiscard]] Result<std::unique_ptr<ProcessSandbox>> start_blocking(const SandboxSpec& spec) const;

  private:
    std::filesystem::path stub_;
};

// Mounts the host workspace and keeps the stub on stdio.
class DockerProvider final : public SandboxProvider {
  public:
    DockerProvider(std::filesystem::path docker, std::filesystem::path stub, std::string image, bool network)
        : docker_(std::move(docker)), stub_(std::move(stub)), image_(std::move(image)), network_(network) {}
    [[nodiscard]] SandboxKind kind() const override { return SandboxKind::Docker; }
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] contracts::Awaitable<Result<std::unique_ptr<Sandbox>>> start(const SandboxSpec& spec) const override;
    [[nodiscard]] HostCommand run_command(const SandboxSpec& spec) const;

  private:
    std::filesystem::path docker_, stub_;
    std::string image_;
    bool network_;
};

// The host's `ssh` client runs the uploaded stub (which must suit the remote OS and CPU).
class SshProvider final : public SandboxProvider {
  public:
    SshProvider(std::filesystem::path ssh, std::vector<std::string> hosts, std::filesystem::path local_stub)
        : ssh_(std::move(ssh)), hosts_(std::move(hosts)), local_stub_(std::move(local_stub)) {}
    [[nodiscard]] SandboxKind kind() const override { return SandboxKind::Ssh; }
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] contracts::Awaitable<Result<std::unique_ptr<Sandbox>>> start(const SandboxSpec& spec) const override;

  private:
    Result<std::unique_ptr<Sandbox>> start_blocking(const SandboxSpec& spec) const;
    std::filesystem::path ssh_;
    std::vector<std::string> hosts_; // with exactly one, calls may leave `options.host` out
    std::filesystem::path local_stub_;
};

// The hosts of the settings, else the aliases of `~/.ssh/config`.
[[nodiscard]] std::vector<std::string> ssh_hosts(const SandboxConfig& config);

// The peer side of a sandbox stream: runs `stub` with an empty environment in a new temporary
// directory and pipes the stream to it until either side ends.
[[nodiscard]] Result<> serve_stub_blocking(Channel channel, const std::filesystem::path& stub);

#ifdef LOA_SANDBOX_VM
// `qemu-system-aarch64` on arm64 hosts, else `qemu-system-x86_64`.
[[nodiscard]] std::string_view qemu_program() noexcept;

class QemuProvider final : public SandboxProvider {
  public:
    QemuProvider(std::filesystem::path qemu, std::filesystem::path disk, std::optional<std::filesystem::path> kernel, bool kvm,
                 std::uint32_t memory_mib = 512, std::uint32_t cpus = 1)
        : qemu_(std::move(qemu)), disk_(std::move(disk)), kernel_(std::move(kernel)), kvm_(kvm), memory_mib_(memory_mib), cpus_(cpus) {}
    [[nodiscard]] SandboxKind kind() const override { return SandboxKind::Vm; }
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] contracts::Awaitable<Result<std::unique_ptr<Sandbox>>> start(const SandboxSpec& spec) const override;
    [[nodiscard]] HostCommand run_command(const SandboxSpec& spec) const;

  private:
    std::filesystem::path qemu_, disk_; // the raw disk boots with `-snapshot`, so it never changes
    std::optional<std::filesystem::path> kernel_;
    bool kvm_;
    std::uint32_t memory_mib_, cpus_;
};

namespace detail {
// The VM factories, defined in vm.cpp.
extern const ProviderFactory FIRECRACKER_FACTORY;
extern const ProviderFactory QEMU_FACTORY;
} // namespace detail
#endif

} // namespace loa::sandbox
