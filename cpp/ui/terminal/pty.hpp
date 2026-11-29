#pragma once

// An open PTY: the terminal's reader thread polls `read`, the GUI thread writes and resizes. Local
// programs run on forkpty (ConPTY on Windows, `local_shell.cpp`); remote shells come from the remote
// library (`terminal.cpp`).

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "loa/runtime/error.hpp"
#include "terminal/emulator.hpp"

namespace loa::ui::term {

// `program` with `args` (the user's login shell when unset) in `cwd`, with `env` added to the app's.
struct LocalShell {
    std::optional<std::filesystem::path> program;
    std::vector<std::string> args;
    std::filesystem::path cwd;
    std::vector<std::pair<std::string, std::string>> env;
};

struct Read {
    std::string data; // empty with `closed` unset: the wait timed out
    bool closed = false;
    std::optional<std::uint32_t> exit_code;
};

class Pty {
  public:
    virtual ~Pty() = default;
    [[nodiscard]] virtual Result<Read> read(std::chrono::milliseconds wait) = 0;
    virtual Result<> write(std::string_view bytes) = 0;
    virtual Result<> resize(Grid size) = 0;
    // Hangs up (SIGHUP, like closing a terminal window); the next read reports the end.
    virtual void hangup() = 0;
};

[[nodiscard]] Result<std::unique_ptr<Pty>> open_local(const LocalShell& shell, Grid size);

} // namespace loa::ui::term
