#pragma once

// The one way to start a child process. Harness transports, MCP stdio servers, sandbox
// providers, remote ssh, the updater and CLI probes all spawn through `Process::spawn`.
//
//   auto p = Process::spawn({.program = "omp", .args = {"--mode", "rpc"}, .in = Stdio::pipe});
//   p->write("{...}\n");  p->read_out(buf);  p->kill_tree();  p->wait();
//
// POSIX: posix_spawn, the child leads its own process group so `kill_tree` reaches
// grandchildren. Windows: CreateProcessW inside a job object (kill-on-close), same contract.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/runtime/error.hpp"

namespace loa::runtime {

enum class Stdio { null, pipe, inherit };

struct ProcSpec {
    // A bare name is searched in PATH (the child's own PATH when `env` sets one).
    std::filesystem::path program;
    std::vector<std::string> args;
    // Applied on top of the parent environment (or alone when `inherit_env` is false).
    std::vector<std::pair<std::string, std::string>> env;
    std::vector<std::string> env_remove;
    bool inherit_env = true;
    std::optional<std::filesystem::path> cwd;
    Stdio in = Stdio::null;
    Stdio out = Stdio::pipe;
    Stdio err = Stdio::pipe;
};

struct Exit {
    std::optional<int> code; // none when killed by a signal
    int signal = 0;          // POSIX only
    [[nodiscard]] bool ok() const noexcept { return code == 0; }
    // "exit status: 3" / "signal: 9 (SIGKILL)".
    [[nodiscard]] std::string to_string() const;
};

// A running child. Destruction kills its tree and reaps it unless it was already waited for.
class Process {
  public:
    [[nodiscard]] static Result<Process> spawn(const ProcSpec& spec);

    Process(Process&& other) noexcept;
    Process& operator=(Process&& other) noexcept;
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process();

    [[nodiscard]] std::int64_t pid() const noexcept { return pid_; }

    // Blocking pipe I/O on the `Stdio::pipe` streams. Reads return 0 at end of stream.
    [[nodiscard]] Result<std::size_t> write(std::string_view bytes);
    void close_in() noexcept;
    [[nodiscard]] Result<std::size_t> read_out(std::span<char> buf);
    [[nodiscard]] Result<std::size_t> read_err(std::span<char> buf);
    // Native pipe handles (fd on POSIX, HANDLE on Windows) for event loops; -1 when not piped.
    // Ownership stays with the Process.
    [[nodiscard]] std::intptr_t out_handle() const noexcept { return out_; }
    [[nodiscard]] std::intptr_t err_handle() const noexcept { return err_; }

    // Reaps the child. With a timeout that passes first: `Errc::timeout`, the child keeps running.
    [[nodiscard]] Result<Exit> wait(std::optional<std::chrono::milliseconds> timeout = {});
    // The exit status when the child has already exited.
    [[nodiscard]] std::optional<Exit> try_wait();
    // Asks politely: SIGTERM to the group (Windows: same as kill_tree).
    void terminate() noexcept;
    // SIGKILL to the whole process group / TerminateJobObject.
    void kill_tree() noexcept;

  private:
    Process() = default;
    void reset() noexcept;

    std::int64_t pid_ = -1;
    std::intptr_t in_ = -1, out_ = -1, err_ = -1;
#ifdef _WIN32
    std::intptr_t process_ = -1, job_ = -1;
#endif
    std::optional<Exit> exited_;
};

struct ProcOutput {
    Exit status;
    std::string out;
    std::string err;
};

// Spawns with stdout/stderr piped (and stdin piped when `input` is non-empty), feeds `input`,
// collects both streams and waits. On timeout the tree is killed and `Errc::timeout` returned.
[[nodiscard]] Result<ProcOutput> run(ProcSpec spec, std::string_view input = {},
                                     std::optional<std::chrono::milliseconds> timeout = {});

} // namespace loa::runtime
