#pragma once

// Live sessions: the runtime's copy of each open session's DOM, the feed that keeps it in step with the session
// writer, and the Recents listing.

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/app_runtime/source.hpp"
#include "loa/bus/queue.hpp"
#include "loa/bus/store.hpp"
#include "loa/bus/writer.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/contracts/session.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/patch.hpp"
#include "loa/session/library.hpp"

namespace loa::app_runtime {

using bus::SessionId;
using HarnessPtr = std::shared_ptr<contracts::HarnessSession>;
using PatchPtr = std::shared_ptr<const core::Patch>;

// How long a feed gathers the events that arrive while it waits, so a streamed burst is one update.
inline constexpr std::chrono::milliseconds FRAME{16};

// What happened to a session, as every app area sees it.
namespace session_event {
// The session the chat shows; `nullopt` when none is.
struct Activated {
    std::optional<SessionId> id;
};
// The DOM was replaced wholesale: started, opened from its journal, or resynced after the feed fell behind.
struct Loaded {
    SessionId id;
};
struct Patch {
    SessionId id;
    PatchPtr patch;
};
// A `<turn>` was inserted.
struct TurnStarted {
    SessionId session;
    core::NodeId turn;
};
// A turn ended `done`, `error` or `cancelled`.
struct TurnEnded {
    SessionId session;
    core::NodeId turn;
    core::TurnStatus status;
};
struct DecisionWaiting {
    SessionId session;
    core::NodeId decision;
};
struct DecisionAnswered {
    SessionId session;
    core::NodeId decision;
};
// A `<compaction>` was inserted.
struct Compaction {
    SessionId session;
    core::NodeId node;
};
// The session was closed and its harness stopped.
struct Closed {
    SessionId id;
};
} // namespace session_event

using SessionEvent =
    std::variant<session_event::Activated, session_event::Loaded, session_event::Patch, session_event::TurnStarted,
                 session_event::TurnEnded, session_event::DecisionWaiting, session_event::DecisionAnswered,
                 session_event::Compaction, session_event::Closed>;

// What a session writer's feed delivers.
namespace feed {
// The writer's DOM when the feed (re)subscribed; events follow it.
struct Synced {
    std::shared_ptr<const core::Dom> dom;
};
// The events that arrived within one frame, oldest first.
struct Events {
    std::vector<bus::Event> events;
};
// The writer closed; nothing follows.
struct Ended {};
} // namespace feed

using Feed = std::variant<feed::Synced, feed::Events, feed::Ended>;

// The DOM of `writer`, then each frame's events as one batch; resubscribes after falling behind and ends with
// `feed::Ended` once the writer closes.
class WriterFeed final : public Source<Feed> {
  public:
    WriterFeed(std::shared_ptr<bus::SessionWriter> writer, bus::Policy policy) : writer_(std::move(writer)), policy_(policy) {}

    contracts::Awaitable<std::optional<Feed>> next() override;

  private:
    std::shared_ptr<bus::SessionWriter> writer_;
    bus::Policy policy_;
    std::optional<bus::Subscription> subscription_;
    bool ended_ = false;
};

class Session {
  public:
    Session(Session&&) noexcept = default;
    Session& operator=(Session&&) noexcept = default;

    [[nodiscard]] const SessionId& id() const noexcept { return id_; }
    // The session as the UI last saw it.
    [[nodiscard]] const core::Dom& dom() const noexcept { return dom_; }
    // The session's single writer: the `PatchSink` adapters write through.
    [[nodiscard]] const std::shared_ptr<bus::SessionWriter>& writer() const noexcept { return writer_; }
    // For forks, rewinds and reads of past states.
    [[nodiscard]] const std::shared_ptr<bus::JournalWriter>& journal() const noexcept { return journal_; }
    // Null until the session is started or resumed.
    [[nodiscard]] const HarnessPtr& harness() const noexcept { return harness_; }
    // The running harness's id, else the `harness` attribute of its `<session>`.
    [[nodiscard]] std::optional<std::string_view> harness_id() const;
    // A turn runs or waits, or a prompt was sent and its turn hasn't started.
    [[nodiscard]] bool is_busy() const noexcept { return busy_; }
    [[nodiscard]] bool has_turns() const;
    // The sidebar entry, kept in step with the DOM.
    [[nodiscard]] const std::optional<contracts::SessionSummary>& summary() const noexcept { return summary_; }

    void set_busy(bool busy) noexcept { busy_ = busy; }
    // Attaches the harness that now drives the session and catches the DOM up with what it wrote while starting.
    void attach(HarnessPtr harness);
    // The next send resumes it on a fresh harness.
    HarnessPtr detach() { return std::exchange(harness_, nullptr); }

  private:
    friend class Sessions;
    Session(SessionId id, session::Live live, core::Dom dom);
    void reload(core::Dom dom);
    // Applies one feed event; `nullptr` when it carries nothing new.
    std::expected<PatchPtr, core::ApplyError> apply(bus::Event event);

    SessionId id_;
    std::shared_ptr<bus::SessionWriter> writer_;
    std::shared_ptr<bus::JournalWriter> journal_;
    core::Dom dom_;
    std::optional<contracts::SessionSummary> summary_;
    HarnessPtr harness_;
    bool busy_ = false;
};

// What `Sessions::sync` and `Sessions::apply` did.
namespace change {
struct None {};
struct Loaded {};
struct Patch {
    PatchPtr patch;
    std::optional<SessionEvent> derived;
    bool summary_changed = false;
    // The patch changed a turn's status, so the busy flag may have changed.
    bool turn_changed = false;
};
} // namespace change

using Change = std::variant<change::None, change::Loaded, change::Patch>;

// The open sessions, the active one and the harness new ones start on.
class Sessions {
  public:
    using Map = std::map<SessionId, Session, std::less<>>;

    std::optional<std::string> harness;

    [[nodiscard]] const Session* get(std::string_view id) const {
        auto it = open_.find(id);
        return it == open_.end() ? nullptr : &it->second;
    }
    [[nodiscard]] Session* get_mut(std::string_view id) { return const_cast<Session*>(std::as_const(*this).get(id)); }
    // The session the chat shows.
    [[nodiscard]] const Session* active() const { return active_ ? get(active_->as_str()) : nullptr; }
    [[nodiscard]] Session* active_mut() { return active_ ? get_mut(active_->as_str()) : nullptr; }
    [[nodiscard]] const std::optional<SessionId>& active_id() const noexcept { return active_; }
    [[nodiscard]] bool is_active(std::string_view id) const { return active_ && active_->as_str() == id; }
    // The session whose harness is starting or resuming.
    [[nodiscard]] const std::optional<SessionId>& starting() const noexcept { return starting_; }
    [[nodiscard]] const Map& iter() const noexcept { return open_; }

    void set_active(std::optional<SessionId> id) { active_ = std::move(id); }
    void set_starting(std::optional<SessionId> id) { starting_ = std::move(id); }

    // Creates a new session's journal in `library` and its writer.
    [[nodiscard]] std::expected<std::pair<SessionId, std::shared_ptr<bus::SessionWriter>>, std::string> create(
        const session::Library& library);
    // Opens a session from its journal unless it is open already.
    [[nodiscard]] std::expected<void, std::string> load(const session::Library& library, std::string_view id);
    // Closes a session's writer and releases its journal, deleting it too when `delete_`. Returns the session if
    // it was open and the error closing it.
    std::pair<std::optional<Session>, std::optional<std::string>> close(const session::Library& library,
                                                                        std::string_view id, bool delete_);
    // Replaces the runtime's copy with the writer's DOM when that is newer.
    Change sync(std::string_view id, std::shared_ptr<const core::Dom> dom);
    // Applies one event from a session's feed to the runtime's copy.
    Change apply(std::string_view id, bus::Event event);

  private:
    Map open_;
    std::optional<SessionId> active_;
    std::optional<SessionId> starting_;
};

// Summaries newest first, a note per unreadable session, and the empty sessions to delete.
struct Recents {
    std::vector<contracts::SessionSummary> summaries;
    std::vector<std::string> problems;
    std::vector<std::string> empty;
};

// Lists the library's sessions for Recents. Sessions without a turn come back in `empty` for the caller to
// delete (`Runtime::delete_empty`), unless they continue another session. Reads every journal: run it off the
// UI thread.
[[nodiscard]] Recents recents(const session::Library& library);

// The `<turn>` children of the session root, oldest first.
[[nodiscard]] std::vector<const core::Node*> dom_turns(const core::Dom& dom);

[[nodiscard]] std::optional<std::filesystem::path> session_cwd(const core::Dom& dom);

// A unique session id: creation time, process and a counter.
[[nodiscard]] std::string new_session_id();

} // namespace loa::app_runtime
