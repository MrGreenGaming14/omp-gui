#pragma once

// The session lifecycle without a UI. The app hands each `Command` to `Runtime::dispatch` and
// gets a `Transition` back: effects to run, each resolving to a `Completion` the app dispatches
// as `command::Completed`, and events to react to, in order.
//
// Starting, resuming and spawning is a handshake: the runtime emits
// `runtime_event::PrepareSession` with the base config; the app adds its areas' parts and
// dispatches `command::Prepared`, which launches the harness exactly once.

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/app_runtime/session.hpp"
#include "loa/contracts/harness.hpp"

namespace loa::app_runtime {

// The permission picker's choices: omp's approval modes.
struct AccessMode {
    std::string_view id;
    std::string_view label;
    std::string_view detail;
};
inline constexpr std::array<AccessMode, 4> ACCESS{{
    {"always-ask", "Ask first", "Reads run; edits and commands ask"},
    {"always-ask-cached", "Ask and remember", "Asks before file reads and writes, remembers answers"},
    {"write", "Auto-edit", "Reads and edits run; commands ask"},
    {"yolo", "Full access", "Everything runs without asking"},
}};
inline constexpr std::string_view ACCESS_DEFAULT = "always-ask";

// Empty for an id `ACCESS` doesn't list.
[[nodiscard]] std::string_view access_label(std::string_view id);

struct ResumeError {
    // `Unsupported`: the harness can't resume it; a new session takes the prompt.
    enum class Kind : std::uint8_t { Unsupported, Failed } kind = Kind::Failed;
    std::string message;
    // `Unsupported` and `Format` adapter errors are unsupported; the rest failed.
    [[nodiscard]] static ResumeError from(const contracts::AdapterError& error);
    friend bool operator==(const ResumeError&, const ResumeError&) = default;
};

// One start, resume or spawn, from `runtime_event::PrepareSession` to its `Completion`.
using OperationId = std::uint64_t;

namespace completion {
// `prompt` is sent once the session runs.
struct Started {
    OperationId operation = 0;
    SessionId id;
    std::expected<HarnessPtr, std::string> result;
    std::optional<contracts::Prompt> prompt;
};
struct Resumed {
    OperationId operation = 0;
    SessionId id;
    std::expected<HarnessPtr, ResumeError> result;
    contracts::Prompt prompt;
};
struct Spawned {
    OperationId operation = 0;
    SessionId id;
    std::expected<HarnessPtr, std::string> result;
    std::optional<contracts::Prompt> prompt;
};
// A harness call on the active session returned: send, interrupt, or stop for an access restart.
struct Done {
    std::expected<void, std::string> result;
};
// The harness of a closed or discarded session stopped.
struct ShutDown {
    std::expected<void, std::string> result;
};
} // namespace completion

using Completion = std::variant<completion::Started, completion::Resumed, completion::Spawned, completion::Done, completion::ShutDown>;

// Harness work: call it once and `co_await` it on the `loa::runtime` executor.
using Effect = std::move_only_function<contracts::Awaitable<Completion>()>;

// Starts a session whose journal it creates, with its full config.
using SpawnStart = std::function<contracts::Awaitable<std::expected<HarnessPtr, std::string>>(contracts::SessionConfig)>;

// A session an area creates itself (fork, rewind, compaction); it becomes the active session.
struct Spawn {
    SessionId id; // `start` must create it in the library
    std::string harness;
    SpawnStart start;
    std::optional<contracts::Prompt> prompt;
};

namespace runtime_event {
// Add every area's part to `config` and dispatch `command::Prepared`.
struct PrepareSession {
    OperationId operation = 0;
    contracts::SessionConfig config;
    std::string harness;
    bool resume = false;
};
struct Session {
    SessionEvent event;
};
struct Notice {
    std::string text;
};
// A new session's harness failed to start; the session is gone.
struct StartFailed {
    SessionId id;
};
// The prompt is dropped.
struct ResumeFailed {
    SessionId id;
};
// Continue the active session in a new one, in `folder` when set.
struct ContinueRequested {
    std::optional<std::filesystem::path> folder;
    contracts::Prompt prompt;
};
// Send `prompt` with `command::Send`.
struct SendRequested {
    SessionId id;
    contracts::Prompt prompt;
};
struct SessionStarted {
    SessionId id;
};
struct TurnStarted {
    SessionId id;
};
struct TurnEnded {
    SessionId id;
};
struct SummaryChanged {
    SessionId id;
};
struct StatusChanged {
    SessionId id;
};
// Back to the composer, which stops waiting for its turn.
struct PromptReturned {
    contracts::Prompt prompt;
};
} // namespace runtime_event

using RuntimeEvent = std::variant<runtime_event::PrepareSession, runtime_event::Session, runtime_event::Notice, runtime_event::StartFailed,
                                  runtime_event::ResumeFailed, runtime_event::ContinueRequested, runtime_event::SendRequested,
                                  runtime_event::SessionStarted, runtime_event::TurnStarted, runtime_event::TurnEnded,
                                  runtime_event::SummaryChanged, runtime_event::StatusChanged, runtime_event::PromptReturned>;

struct Transition {
    std::vector<Effect> effects;
    std::vector<RuntimeEvent> events;
};

namespace command {
struct Start {
    std::optional<contracts::Prompt> prompt;
};
// Show session `id`, loading it when needed.
struct Open {
    SessionId id;
};
// Resumes the active session first when no harness runs it.
struct Send {
    contracts::Prompt prompt;
};
using Spawn = app_runtime::Spawn;
struct Interrupt {};
struct Close {
    SessionId id;
    bool delete_ = false;
};
struct SetAccess {
    std::string id;
};
struct Prepared {
    OperationId operation = 0;
    contracts::SessionConfig config;
};
struct Completed {
    Completion completion;
};
} // namespace command

using Command = std::variant<command::Start, command::Open, command::Send, command::Spawn, command::Interrupt, command::Close,
                             command::SetAccess, command::Prepared, command::Completed>;

using Launch = std::move_only_function<Effect(OperationId, contracts::SessionConfig)>;

struct Pending {
    SessionId session;
    Launch launch; // empty once launched
};

struct Operations {
    std::map<OperationId, Pending> pending;
    OperationId next = 0;
};

// A frame of feed events, applied one at a time so reactions see the post-patch DOM.
class FeedBatch {
  private:
    friend class Runtime;
    FeedBatch() = default;

    SessionId id_;
    std::shared_ptr<const core::Dom> synced_;
    std::vector<bus::Event> events_;
    std::size_t index_ = 0;
    bool active_ = false;
    bool was_busy_ = false;
    bool finished_ = false;
};

} // namespace loa::app_runtime
