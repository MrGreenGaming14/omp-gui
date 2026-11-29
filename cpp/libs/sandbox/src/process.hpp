#pragma once

// Internal: fork/exec with piped stdio, an optional cleared environment and process group.

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/sandbox/channel.hpp"

namespace loa::sandbox::detail {

enum class Stdio { null, piped, inherit };

struct Spawn {
    std::filesystem::path program;
    std::vector<std::string> args;
    std::optional<std::filesystem::path> cwd;
    bool clear_env = false;
    std::vector<std::pair<std::string, std::string>> env; // on top, replacing same names
    Stdio in = Stdio::null;
    Stdio out = Stdio::null;
    Stdio err = Stdio::null;
    bool new_group = false;
    bool kill_on_drop = true; // else reaped in the background when destroyed unwaited
};

class Process {
  public:
    [[nodiscard]] static Result<Process> spawn(const Spawn& spec);
    Process(int pid, int in, int out, int err, bool kill_on_drop) noexcept
        : pid_(pid), in_(in), out_(out), err_(err), kill_on_drop_(kill_on_drop) {}
    Process(Process&& other) noexcept { *this = std::move(other); }
    Process& operator=(Process&& other) noexcept;
    ~Process() { reset(); }

    [[nodiscard]] int pid() const noexcept { return pid_; }
    // The parent's pipe ends, owned by the caller; -1 when not piped or taken.
    [[nodiscard]] int take_stdin() noexcept { return std::exchange(in_, -1); }
    [[nodiscard]] int take_stdout() noexcept { return std::exchange(out_, -1); }
    [[nodiscard]] int take_stderr() noexcept { return std::exchange(err_, -1); }
    // Raw wait statuses.
    [[nodiscard]] Result<int> wait();
    [[nodiscard]] Result<std::optional<int>> try_wait();
    void kill() noexcept;

  private:
    void reset() noexcept;
    int pid_ = -1, in_ = -1, out_ = -1, err_ = -1;
    bool kill_on_drop_ = true;
    std::optional<int> status_;
};

struct Captured {
    int status = 0;
    std::string out;
    std::string err;
    [[nodiscard]] bool success() const noexcept;
};

// Runs `spec` with stdout/stderr captured and `input` on stdin; past `timeout` the child is
// killed and the run fails with `ErrorCode::timeout`.
[[nodiscard]] Result<Captured> run(Spawn spec, std::string_view input = {},
                                   std::optional<std::chrono::milliseconds> timeout = std::nullopt);
// Rust `ExitStatus` display of a raw wait status.
[[nodiscard]] std::string status_string(int raw);
[[nodiscard]] std::optional<int> exit_code(int raw) noexcept;
[[nodiscard]] std::optional<int> exit_signal(int raw) noexcept;

// Rust `String::from_utf8_lossy`, and the same trimmed.
[[nodiscard]] std::string lossy(std::string_view s);
[[nodiscard]] std::string lossy_trim(std::string_view s);

} // namespace loa::sandbox::detail
