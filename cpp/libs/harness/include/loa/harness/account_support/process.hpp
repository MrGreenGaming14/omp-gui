#pragma once

// Process runner for harness CLIs.

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "loa/contracts/account.hpp"
#include "loa/contracts/async.hpp"
#include "loa/runtime/error.hpp"
#include "loa/settings/models/error.hpp"

namespace loa::harness::account_support {

using loa::contracts::Awaitable;
using loa::contracts::CommandSpec;
using loa::settings::models::Error;
using loa::settings::models::Result;

// Exit code (`nullopt` when ended by a signal) and output decoded as lossy UTF-8.
struct ProcessOutput {
    std::optional<int> code;
    std::string out;
    std::string err;
    friend bool operator==(const ProcessOutput&, const ProcessOutput&) = default;
};

class ProcessReader {
  public:
    virtual ~ProcessReader() = default;
    // At least one byte; 0 at end of stream.
    [[nodiscard]] virtual Awaitable<std::expected<std::size_t, loa::Error>> read_some(std::span<char> buf) = 0;
    [[nodiscard]] Awaitable<std::expected<std::string, loa::Error>> read_to_end();
};

// Closed on destruction.
class ProcessWriter {
  public:
    virtual ~ProcessWriter() = default;
    [[nodiscard]] virtual Awaitable<std::expected<void, loa::Error>> write_all(std::string bytes) = 0;
};

// A child process; read stdout and stderr while it runs. The `take_*` pipes are null after the first call.
class RunningProcess {
  public:
    virtual ~RunningProcess() = default;
    // Closes stdin first unless it was taken; `nullopt` when ended by a signal.
    [[nodiscard]] virtual Awaitable<Result<std::optional<int>>> wait() = 0;
    [[nodiscard]] virtual Awaitable<Result<>> kill() = 0;
    [[nodiscard]] virtual std::unique_ptr<ProcessWriter> take_stdin() = 0;
    [[nodiscard]] virtual std::unique_ptr<ProcessReader> take_stdout() = 0;
    [[nodiscard]] virtual std::unique_ptr<ProcessReader> take_stderr() = 0;
};

// A program that cannot be started is an `Error::Kind::Process`.
class ProcessRunner {
  public:
    virtual ~ProcessRunner() = default;
    // Runs to completion with stdin closed.
    [[nodiscard]] virtual Awaitable<Result<ProcessOutput>> output(CommandSpec spec) const = 0;
    // Starts with stdin, stdout and stderr piped.
    [[nodiscard]] virtual Awaitable<Result<std::unique_ptr<RunningProcess>>> spawn(CommandSpec spec) const = 0;
};

// Over Asio pipes on the calling coroutine's executor; spawned processes die with their `RunningProcess`.
class AsioProcessRunner final : public ProcessRunner {
  public:
    [[nodiscard]] Awaitable<Result<ProcessOutput>> output(CommandSpec spec) const override;
    [[nodiscard]] Awaitable<Result<std::unique_ptr<RunningProcess>>> spawn(CommandSpec spec) const override;
};

} // namespace loa::harness::account_support
