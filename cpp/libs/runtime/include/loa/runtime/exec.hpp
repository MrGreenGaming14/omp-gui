#pragma once

// Legacy process helpers over `proc.hpp`; D5 deletes this once callers use `Process`/`run` and `fs.hpp`.

// Finding, writing and running executables. Children forked by other threads inherit
// writable descriptors, so fresh files can hit `ETXTBSY`; these helpers avoid or retry it.

#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "loa/runtime/error.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/util.hpp"

namespace loa::runtime::exec {

using Path = std::filesystem::path;

// Calls `spawn` again after a doubling backoff (2 ms up to 50 ms, 12 tries, about 0.4 s
// in total) while it fails with `ETXTBSY`. `spawn` returns `std::expected<T, std::error_code>`.
template <typename F>
auto retry_busy(F&& spawn) -> decltype(spawn()) {
    auto delay = std::chrono::milliseconds(2);
    for (int attempt = 1; attempt < 12; ++attempt) {
        auto result = spawn();
        if (result || result.error() != std::errc::text_file_busy) return result;
        std::this_thread::sleep_for(delay);
        delay = std::min(delay * 2, std::chrono::milliseconds(50));
    }
    return spawn();
}

using fs::is_executable;
using fs::is_path_var;
using fs::which;
using fs::which_in;
using fs::write_executable;
using runtime::kvm_available;
using runtime::parse_version;
using runtime::shell_quote;
[[nodiscard]] inline Path resolve(const Path& program) { return fs::resolve(program); }
[[nodiscard]] inline Path resolve_in(const Path& program, std::optional<std::string_view> path_var) {
    return fs::resolve(program, path_var);
}

// The process environment (`environ`).
[[nodiscard]] char* const* process_env() noexcept;

// A child's environment: when `inherit`, the `environ` entries in order except those whose name
// `drop(name)` accepts; then each `extra` pair as `key=value`.
template <typename Drop, typename Extra>
[[nodiscard]] std::vector<std::string> child_env(Drop&& drop, const Extra& extra, bool inherit = true) {
    std::vector<std::string> out;
    if (inherit) {
        for (auto e = process_env(); e && *e; ++e) {
            const std::string_view entry(*e);
            if (!drop(entry.substr(0, entry.find('=')))) out.emplace_back(entry);
        }
    }
    for (const auto& [key, value] : extra) out.push_back(key + "=" + value);
    return out;
}

// A null-terminated pointer array over `items`, for argv and envp; `items` must outlive it.
[[nodiscard]] std::vector<char*> c_strings(std::vector<std::string>& items);

// A program to run: `env` goes on top of the app's environment.
struct Command {
    Path program;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    std::optional<Path> current_dir;
    // Variables of the app's environment the child must not inherit; `env` still applies.
    std::vector<std::string> env_remove;
};

// A command running `program` as `resolve` finds it.
[[nodiscard]] Command command(const Path& program, std::vector<std::string> args = {},
                              std::vector<std::pair<std::string, std::string>> env = {}, std::optional<Path> current_dir = {});

// A child's wait status.
struct ExitStatus {
    int raw = 0;
    [[nodiscard]] bool success() const noexcept;
    // The exit code, none when killed by a signal.
    [[nodiscard]] std::optional<int> code() const noexcept;
    // "exit status: 3" or "signal: 9 (SIGKILL)", as Rust's `ExitStatus` display.
    [[nodiscard]] std::string to_string() const;
};

struct Output {
    ExitStatus status;
    std::string out;
    std::string err;
};

// Runs a command with stdin closed, capturing both output streams.
[[nodiscard]] std::expected<Output, Error> output(const Command& cmd, std::optional<std::chrono::milliseconds> timeout = {});

// Runs `exe args` and returns its stdout; errors name the command and its first stderr line.
[[nodiscard]] std::expected<std::string, Error> probe_cli(const Path& exe, const std::vector<std::string>& args,
                                                          std::chrono::milliseconds timeout);

// Runs `cmd` to completion: stdout on success, else the exit status and first stderr line.
[[nodiscard]] std::expected<std::string, std::string> run_checked(const Command& cmd);

// The last lines a child wrote to a stream, kept in a bounded ring by a reader thread.
// Copies share the ring.
class StderrTail {
  public:
    // Takes ownership of `fd` and drains it on a thread, keeping its last `lines` lines
    // (invalid UTF-8 replaced by U+FFFD, trailing whitespace trimmed).
    [[nodiscard]] static StderrTail spawn(int fd, std::size_t lines);

    [[nodiscard]] std::string joined() const;
    // Waits until the stream reached its end; false when `timeout` passed first.
    [[nodiscard]] bool wait_closed(std::chrono::milliseconds timeout) const;

    struct State;

  private:
    explicit StderrTail(std::shared_ptr<State> state) : state_(std::move(state)) {}
    std::shared_ptr<State> state_;
};

} // namespace loa::runtime::exec
