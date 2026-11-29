#pragma once

// Sandbox providers: each starts a place to work, runs the exec stub there and hands back a byte
// channel to it. A `ProviderFactory` per kind probes this machine and builds its provider.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/runtime/json.hpp"
#include "loa/sandbox/channel.hpp"

namespace loa::sandbox {

struct SandboxConfig;

namespace detail {
class Process;
}

// `Local` is a child process on the host without isolation; `Vm` is qemu. Ordered as declared.
enum class SandboxKind : std::uint8_t { Local, Docker, Firecracker, Vm, Ssh, Peer };

inline constexpr SandboxKind SANDBOX_KINDS[] = {SandboxKind::Local, SandboxKind::Docker, SandboxKind::Firecracker,
                                                SandboxKind::Vm,    SandboxKind::Ssh,    SandboxKind::Peer};

[[nodiscard]] std::string_view as_str(SandboxKind kind) noexcept;
[[nodiscard]] std::optional<SandboxKind> parse_kind(std::string_view name) noexcept;

// Per call options from the `sandbox_task` arguments; providers fall back to their settings.
struct SandboxOptions {
    std::optional<std::string> image; // docker
    std::optional<std::string> host;  // ssh
    std::optional<std::string> peer;  // peer
    std::optional<bool> network;      // docker, firecracker, vm
    std::optional<std::uint32_t> memory_mib;
    std::optional<std::uint32_t> cpus;

    [[nodiscard]] static std::expected<SandboxOptions, std::string> from_json(const runtime::json::Value& json);
    [[nodiscard]] static runtime::json::Value schema();
    friend bool operator==(const SandboxOptions&, const SandboxOptions&) = default;
};

struct SandboxSpec {
    std::string name; // unique per run: names containers and temp files
    std::filesystem::path workspace;
    std::vector<std::pair<std::string, std::string>> env; // the stub's whole environment
    SandboxOptions options;
};

// Shared: the stub's root is the workspace (or a mount of it). Copied: `sync` copies it in and out.
enum class WorkspaceMode { Shared, Copied };

class Sandbox {
  public:
    virtual ~Sandbox() = default;
    // None after the first call.
    [[nodiscard]] virtual std::optional<Channel> take_channel() = 0;
    [[nodiscard]] virtual WorkspaceMode workspace_mode() const = 0;
    // Stops it and removes what the provider created; destruction does so on a best effort basis.
    [[nodiscard]] virtual contracts::Awaitable<Result<>> stop() = 0;
};

class SandboxProvider {
  public:
    virtual ~SandboxProvider() = default;
    [[nodiscard]] virtual SandboxKind kind() const = 0;
    // What this sandbox is and which options it takes, for the agent.
    [[nodiscard]] virtual std::string describe() const = 0;
    [[nodiscard]] virtual contracts::Awaitable<Result<std::unique_ptr<Sandbox>>> start(const SandboxSpec& spec) const = 0;
};

struct HostCommand {
    std::filesystem::path program;
    std::vector<std::string> args;
    std::optional<std::filesystem::path> cwd;
    bool clear_env = false;
    std::vector<std::pair<std::string, std::string>> env;
};

// What a sandbox leaves behind and the command that removes it: awaited by `stop`, started
// detached on destruction. A failure whose stderr contains `gone` only means nothing was left.
struct Teardown {
    HostCommand command;
    std::string_view gone;
};

// A stub talking over the stdio of a host process.
class ProcessSandbox final : public Sandbox {
  public:
    ProcessSandbox(std::unique_ptr<detail::Process> child, Channel channel, WorkspaceMode mode, std::optional<Teardown> teardown,
                   std::string_view provider);
    ~ProcessSandbox() override;
    [[nodiscard]] std::optional<Channel> take_channel() override { return std::exchange(channel_, std::nullopt); }
    [[nodiscard]] WorkspaceMode workspace_mode() const override { return mode_; }
    [[nodiscard]] contracts::Awaitable<Result<>> stop() override;
    [[nodiscard]] Result<> stop_blocking();

  private:
    std::unique_ptr<detail::Process> child_;
    std::optional<Channel> channel_;
    WorkspaceMode mode_;
    std::optional<Teardown> teardown_;
    std::string_view provider_;
};

// Spawns `command` with the stub on its stdio (stderr discarded).
[[nodiscard]] Result<std::unique_ptr<ProcessSandbox>> process(std::string_view provider, const HostCommand& command,
                                                              WorkspaceMode mode, std::optional<Teardown> teardown = std::nullopt);

// Authenticated streams to peers that granted this node sandbox access.
class PeerLink {
  public:
    virtual ~PeerLink() = default;
    [[nodiscard]] virtual bool running() const { return true; }
    // Names or keys of the peers that can run a sandbox now.
    [[nodiscard]] virtual std::vector<std::string> peers() const = 0;
    [[nodiscard]] virtual std::optional<std::string> name(std::string_view /*peer*/) const { return std::nullopt; }
    // Opens a stream to the peer's `serve_stub`.
    [[nodiscard]] virtual contracts::Awaitable<Result<Channel>> open(std::string peer) const = 0;
};

struct Machine {
    std::optional<std::filesystem::path> stub;
    std::shared_ptr<PeerLink> peers;

    [[nodiscard]] static Machine self();
    [[nodiscard]] std::optional<std::filesystem::path> which(std::string_view name) const;
    [[nodiscard]] bool kvm() const;
};

// NotConfigured: installed but needs settings. Unavailable: missing software, hardware or permission.
enum class Availability { Ready, NotConfigured, Unavailable };

struct ProviderStatus {
    SandboxKind kind;
    Availability availability;
    std::string detail;
    friend bool operator==(const ProviderStatus&, const ProviderStatus&) = default;
};

inline constexpr std::string_view NO_STUB = "loa-sandbox-stub was not found next to the app or on PATH (set LOA_SANDBOX_STUB)";
// Docker and SSH run the stub inside a Linux guest; a Windows host only has a Windows stub.
inline constexpr std::string_view REMOTE_STUB_UNSUPPORTED = "the sandbox stub on Windows runs only on the local provider";

// Probes one kind of provider and builds it (null when this machine lacks the programs or
// settings; it can still fail at run time).
struct ProviderFactory {
    SandboxKind kind;
    contracts::Awaitable<ProviderStatus> (*probe)(const Machine& machine, const SandboxConfig& config);
    std::shared_ptr<SandboxProvider> (*build)(const Machine& machine, const SandboxConfig& config);
};

// The built in factories of this build, in `SandboxKind` order.
[[nodiscard]] std::span<const ProviderFactory> provider_factories();
// The factory of `kind`; it must be in this build.
[[nodiscard]] const ProviderFactory& provider_factory(SandboxKind kind);

} // namespace loa::sandbox
