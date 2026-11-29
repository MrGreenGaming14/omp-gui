#pragma once

// The host side of the stub protocol.

#include <atomic>
#include <memory>
#include <mutex>

#include "loa/contracts/async.hpp"
#include "loa/sandbox/channel.hpp"
#include "loa/sandbox/proto.hpp"

namespace loa::sandbox {

struct ExecOutput {
    proto::Bytes stdout_data;
    proto::Bytes stderr_data;
    proto::ExitStatus status;
    friend bool operator==(const ExecOutput&, const ExecOutput&) = default;
};

// A connection to one stub. Requests may run concurrently; a reader thread routes answers by
// request id. `_blocking` calls block the caller; the coroutines run them off the executor.
class StubClient {
  public:
    struct State;

    // Waits for the stub's hello (skipping output before it) and starts routing answers.
    [[nodiscard]] static Result<std::shared_ptr<StubClient>> connect_blocking(Channel channel);
    [[nodiscard]] static contracts::Awaitable<Result<std::shared_ptr<StubClient>>> connect(Channel channel);

    [[nodiscard]] Result<ExecOutput> exec_blocking(proto::ExecRequest exec) const;
    [[nodiscard]] contracts::Awaitable<Result<ExecOutput>> exec(proto::ExecRequest exec) const;
    // A command that must succeed: its stdout; a failure carries its stderr.
    [[nodiscard]] Result<proto::Bytes> run_blocking(proto::ExecRequest exec) const;
    [[nodiscard]] contracts::Awaitable<Result<proto::Bytes>> run(proto::ExecRequest exec) const;
    // Asks the stub to kill its commands and exit.
    [[nodiscard]] Result<> shutdown_blocking() const;
    [[nodiscard]] contracts::Awaitable<Result<>> shutdown() const;

    StubClient(std::unique_ptr<ByteWriter> writer, std::shared_ptr<State> state)
        : writer_(std::move(writer)), state_(std::move(state)) {}

  private:
    [[nodiscard]] Result<> send(const proto::Request& request) const;

    mutable std::mutex writer_mutex_;
    std::unique_ptr<ByteWriter> writer_;
    std::shared_ptr<State> state_;
    mutable std::atomic<std::uint32_t> next_id_{1};
};

} // namespace loa::sandbox
