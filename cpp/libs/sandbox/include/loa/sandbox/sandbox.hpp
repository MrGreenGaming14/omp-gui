#pragma once

// Sandboxes for the `sandbox_task` host tool. A provider (one row of `providers()`) starts a
// place to work and runs `loa-sandbox-stub` there; the host talks to the stub over a byte
// `Channel` with a `Client`. The worker agent runs on the host through a harness adapter, so
// model calls, credentials and journals never enter a sandbox; only its `sandbox_*` tools do.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/contracts/tools.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"

namespace loa::core {
class PatchSink;
class Dom;
} // namespace loa::core

namespace loa::runtime {
class Process;
} // namespace loa::runtime

namespace loa::harness {
struct Harness;
}

namespace loa::sandbox {

namespace fs = std::filesystem;

inline constexpr std::string_view TASK_TOOL = "sandbox_task";
inline constexpr std::string_view STUB_NAME = "loa-sandbox-stub";
// Protocol name for peer sandbox streams on the node's router.
inline constexpr std::string_view PEER_PROTOCOL = "loa-sandbox";
inline constexpr std::string_view NO_STUB = "loa-sandbox-stub was not found next to the app or on PATH (set LOA_SANDBOX_STUB)";

// A duplex byte stream to a stub. `read` returns 0 at the end of the stream; `close` ends the
// outbound half.
struct Channel {
    std::function<Result<std::size_t>(std::span<char>)> read;
    std::function<Result<>(std::string_view)> write;
    std::function<void()> close;
};

// ---- the stub protocol ---------------------------------------------------------------------

struct ExecRequest {
    std::vector<std::string> argv;
    std::optional<std::string> cwd; // relative to the stub root
    std::vector<std::pair<std::string, std::string>> env;
    std::optional<std::string> stdin_data;
    std::optional<std::uint64_t> timeout_ms; // kills the command's process tree

    // `/bin/sh -c script sh args…`: the script sees `args` as `$1`, `$2`, ….
    [[nodiscard]] static ExecRequest shell(std::string_view script, const std::vector<std::string>& args = {});
    friend bool operator==(const ExecRequest&, const ExecRequest&) = default;
};

struct ExitStatus {
    std::optional<std::int32_t> code;
    std::optional<std::int32_t> signal;
    bool timed_out = false;
    [[nodiscard]] bool success() const noexcept { return code == 0; }
    friend bool operator==(const ExitStatus&, const ExitStatus&) = default;
};

struct ExecOutput {
    std::string out, err;
    ExitStatus status;
    friend bool operator==(const ExecOutput&, const ExecOutput&) = default;
};

// A connection to one stub. Calls block and may run concurrently; a reader thread routes
// answers by request id.
class Client {
  public:
    struct State;
    // Waits for the stub's hello (skipping output before it, such as boot messages).
    [[nodiscard]] static Result<std::shared_ptr<Client>> connect(Channel channel);
    [[nodiscard]] Result<ExecOutput> exec(ExecRequest exec) const;
    // A command that must succeed: its stdout; a failure carries its stderr.
    [[nodiscard]] Result<std::string> run(ExecRequest exec) const;
    // Asks the stub to kill its commands and exit.
    [[nodiscard]] Result<> shutdown() const;

    Client(Channel channel, std::shared_ptr<State> state) : channel_(std::move(channel)), state_(std::move(state)) {}

  private:
    mutable std::mutex write_mutex_;
    Channel channel_;
    std::shared_ptr<State> state_;
};

// ---- providers -----------------------------------------------------------------------------

enum class Kind : std::uint8_t { local, docker, firecracker, vm, ssh, peer };
[[nodiscard]] std::string_view to_string(Kind kind) noexcept;
[[nodiscard]] std::optional<Kind> parse_kind(std::string_view name) noexcept;

// Per call options of `sandbox_task`; providers fall back to their settings.
struct Options {
    std::optional<std::string> image; // docker
    std::optional<std::string> host;  // ssh
    std::optional<std::string> peer;  // peer
    std::optional<bool> network;      // docker, firecracker, vm
    std::optional<std::uint32_t> memory_mib, cpus;
    friend bool operator==(const Options&, const Options&) = default;
};

// Kept by the app as JSON with these field names; missing fields take their defaults.
struct Config {
    std::string docker_image = "debian:stable-slim"; // needs a C library compatible with the host stub
    bool docker_network = false;
    std::optional<fs::path> firecracker_kernel, firecracker_rootfs; // rootfs init runs the stub on ttyS0
    std::optional<fs::path> vm_disk, vm_kernel;                     // qemu; init runs the stub on the first serial port
    std::vector<std::string> ssh_hosts;                             // empty: the hosts of ~/.ssh/config

    [[nodiscard]] runtime::json::Value to_json() const;
    [[nodiscard]] static Result<Config> from_json(const runtime::json::Value& json);
    [[nodiscard]] static Result<Config> load(const fs::path& path); // missing file: defaults
    [[nodiscard]] Result<> save(const fs::path& path) const;
    friend bool operator==(const Config&, const Config&) = default;
};

// Streams to peers that granted this node sandbox access (backed by the app's p2p node).
struct PeerLink {
    std::function<std::vector<std::string>()> peers; // keys of the peers that can run a sandbox now
    std::function<std::optional<std::string>(std::string_view)> name;
    std::function<Result<Channel>(const std::string&)> open; // a stream to the peer's `serve_stub`
};

struct Machine {
    std::optional<fs::path> stub;
    std::optional<PeerLink> peers; // none: peer networking is not running
    [[nodiscard]] static Machine self();
};

struct Spec {
    std::string name; // unique per run: names containers and temp files
    fs::path workspace;
    std::vector<std::pair<std::string, std::string>> env; // the stub's whole environment
    Options options;
};

// Shared: the stub's root is the workspace (or a mount of it). Copied: `copy_in`/`copy_out`.
enum class WorkspaceMode { shared, copied };

// A started sandbox. `stop` (or destruction, best effort) ends it and removes what the
// provider created.
struct Sandbox {
    Channel channel;
    WorkspaceMode mode = WorkspaceMode::shared;
    std::string provider;
    std::shared_ptr<runtime::Process> process;
    std::optional<std::vector<std::string>> teardown; // argv removing what is left
    std::string gone; // teardown stderr meaning nothing was left
    [[nodiscard]] Result<> stop();
    ~Sandbox();
};

enum class Availability { ready, not_configured, unavailable };

struct ProviderStatus {
    Kind kind;
    Availability availability;
    std::string detail;
    friend bool operator==(const ProviderStatus&, const ProviderStatus&) = default;
};

// One row per kind in this build. `check` is cheap unless `deep` (which may ask a daemon).
struct Provider {
    Kind kind;
    ProviderStatus (*check)(const Machine&, const Config&, bool deep);
    std::string (*describe)(const Machine&, const Config&);
    Result<std::unique_ptr<Sandbox>> (*start)(const Machine&, const Config&, const Spec&);
};
[[nodiscard]] std::span<const Provider> providers();
[[nodiscard]] const Provider* find_provider(Kind kind);

// `LOA_SANDBOX_STUB`, then next to the running executable or up to five directories above, then `PATH`.
[[nodiscard]] std::optional<fs::path> find_stub();
// The peer side of a sandbox stream: runs `stub` with an empty environment in a new temporary
// directory and pipes the stream to it until either side ends.
[[nodiscard]] Result<> serve_stub(Channel channel, const fs::path& stub);

// ---- workspaces ----------------------------------------------------------------------------

// Tar copies through the stub for copied sandboxes; Git data stays on the host. Every member of
// a guest archive is checked before anything is unpacked.
[[nodiscard]] Result<> copy_in(const Client& client, const fs::path& workspace);
[[nodiscard]] Result<> copy_out(const Client& client, const fs::path& workspace);

// An isolated checkout (git worktree, clone, or ovnfs with `LOA_SANDBOX_OVNFS`), removed when destroyed.
class Checkout {
  public:
    [[nodiscard]] static Result<std::unique_ptr<Checkout>> create(const fs::path& workspace);
    ~Checkout();
    [[nodiscard]] const fs::path& path() const noexcept { return dir; }
    // Binary capable unified Git patch of everything changed since it was made.
    [[nodiscard]] Result<std::string> patch() const;

    fs::path repo, root, dir; // dir: the workspace inside the checkout root
    std::string name, baseline, backend;
};
[[nodiscard]] std::string_view checkout_backend();
// Applies a `Checkout::patch` to the repository of `workspace`, all or nothing.
[[nodiscard]] Result<> apply_patch(const fs::path& workspace, std::string_view patch);

struct PatchFile {
    std::string path;
    std::size_t added = 0, removed = 0;
    bool binary = false;
    friend bool operator==(const PatchFile&, const PatchFile&) = default;
};
[[nodiscard]] std::vector<PatchFile> patch_files(std::string_view patch);

// ---- runs and the service ------------------------------------------------------------------

struct TaskArgs {
    std::string task;
    Kind kind = Kind::local;
    Options options;
    bool isolation = false; // work on an isolated checkout and return a patch
    std::optional<std::string> agent, model_role;
    [[nodiscard]] static Result<TaskArgs> from_json(const runtime::json::Value& json);
};

struct TaskResult {
    std::string session_id;
    std::optional<std::string> final_message, patch;
    [[nodiscard]] runtime::json::Value to_json() const;
    friend bool operator==(const TaskResult&, const TaskResult&) = default;
};

struct Run {
    std::uint64_t run = 0;
    std::string parent, worker; // calling session, worker session
    Kind kind = Kind::local;
    std::string task;
    bool isolated = false;
    fs::path workspace;
    friend bool operator==(const Run&, const Run&) = default;
};

struct Running {
    friend bool operator==(const Running&, const Running&) = default;
};
struct Finished {
    std::optional<std::string> final_message, patch; // no patch for runs on the workspace itself
    std::vector<PatchFile> files;
    bool applied = false;
    friend bool operator==(const Finished&, const Finished&) = default;
};
struct Failed {
    std::string error;
    friend bool operator==(const Failed&, const Failed&) = default;
};
using RunState = std::variant<Running, Finished, Failed>;

struct RunEntry {
    Run run;
    RunState state;
    [[nodiscard]] std::optional<std::string_view> pending_patch() const; // a patch not yet applied
    friend bool operator==(const RunEntry&, const RunEntry&) = default;
};

// Every run in start order; the sink sees each change (on the worker's thread).
class RunLog {
  public:
    [[nodiscard]] std::vector<RunEntry> entries() const;
    [[nodiscard]] std::optional<RunEntry> get(std::uint64_t run) const;
    [[nodiscard]] std::size_t running() const;
    void mark_applied(std::uint64_t run);
    void on_change(std::function<void(const RunEntry&)> sink);
    void update(std::uint64_t run, const std::function<void(RunEntry&)>& change, std::optional<Run> start = {});

  private:
    mutable std::mutex mutex_;
    std::vector<RunEntry> entries_;
    std::vector<std::function<void(const RunEntry&)>> sinks_;
};

// The text of the last assistant message that isn't thinking.
[[nodiscard]] std::optional<std::string> final_message(const core::Dom& dom);

// Creates the empty journal of a worker session (the app backs it with the session library).
using WorkerJournal = std::function<Result<std::shared_ptr<core::PatchSink>>(std::string_view session_id)>;

class Service {
  public:
    Service(Config config, WorkerJournal journal) : config_(std::move(config)), journal_(std::move(journal)), machine_(Machine::self()) {}

    void set_stub(std::optional<fs::path> stub) { machine_.stub = std::move(stub); }
    void set_peers(std::optional<PeerLink> peers) { machine_.peers = std::move(peers); }
    [[nodiscard]] const std::optional<fs::path>& stub() const noexcept { return machine_.stub; }
    [[nodiscard]] const Config& config() const noexcept { return config_; }
    void set_config(Config config) { config_ = std::move(config); } // applies to sessions started afterwards
    [[nodiscard]] RunLog& runs() const noexcept { return *runs_; }
    // Every kind, `deep` checked. Blocking.
    [[nodiscard]] std::vector<ProviderStatus> probe() const;

    // The `sandbox_task` host tool for a new session whose worker runs on `harness` with
    // `templ`'s settings in `templ.cwd`; a call blocks until the worker is done. None when no
    // provider can run here.
    [[nodiscard]] std::optional<contracts::ToolSpec> host_tool(const harness::Harness& harness, const contracts::SessionConfig& templ) const;

  private:
    Config config_;
    WorkerJournal journal_;
    Machine machine_;
    std::shared_ptr<RunLog> runs_ = std::make_shared<RunLog>();
};

} // namespace loa::sandbox
