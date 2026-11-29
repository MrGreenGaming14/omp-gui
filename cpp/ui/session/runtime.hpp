#pragma once

// The session lifecycle without widgets: the harnesses sessions run on, the open sessions with their
// live DOM copies (fed from each session writer every frame), start/resume/send/interrupt/close,
// access modes, and the hooks features use to shape session configs and prompts. Harness calls
// block, so they run on the thread pool and report back on the GUI thread.

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <QObject>
#include <QTimer>

#include "core/workbench.hpp"
#include "loa/bus/bus.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/contracts/session.hpp"
#include "loa/core/dom.hpp"
#include "loa/harness/harness.hpp"

namespace loa::ui {

using bus::SessionId;
// A running session; it keeps the writer it writes to alive.
using HarnessPtr = std::shared_ptr<harness::Engine>;
using PatchPtr = std::shared_ptr<const core::Patch>;

struct Harness {
    std::string id, label;
    bool available = false;
    // Why it can't run, or what the probe found.
    std::optional<std::string> detail;
    std::optional<std::filesystem::path> executable;
    // `[harness.executables]`'s override.
    std::optional<std::filesystem::path> configured;
    // The latest probe's answer; `nullopt` while probing.
    std::optional<contracts::Availability> availability;
    contracts::Traits traits;
    // What its sessions support.
    contracts::Caps caps;
    std::string program;
    // The catalog row sessions start from.
    const harness::Harness* row = nullptr;
};

// The permission picker's choices: omp's approval modes.
struct AccessMode {
    std::string_view id, label, detail;
};
inline constexpr std::array<AccessMode, 4> ACCESS{{
    {"always-ask", "Ask first", "Reads run; edits and commands ask"},
    {"always-ask-cached", "Ask and remember", "Asks before file reads and writes, remembers answers"},
    {"write", "Auto-edit", "Reads and edits run; commands ask"},
    {"yolo", "Full access", "Everything runs without asking"},
}};
inline constexpr std::string_view ACCESS_DEFAULT = "always-ask";

struct LiveSession {
    SessionId id;
    std::shared_ptr<bus::SessionWriter> writer;
    // The DOM as the UI last saw it.
    core::Dom dom;
    std::optional<contracts::SessionSummary> summary;
    // Null until started or resumed.
    HarnessPtr harness;
    // A turn runs or waits, or a prompt was sent and its turn hasn't started.
    bool busy = false;
    std::optional<bus::Subscription> feed;

    // The running harness's id, else the `harness` attribute of its `<session>`.
    [[nodiscard]] std::optional<std::string_view> harness_id() const;
    [[nodiscard]] bool has_turns() const;
};

struct SessionEvent {
    enum class Kind : std::uint8_t {
        Activated,  // `id`: the session the chat shows, or none
        Loaded,     // the DOM was replaced wholesale
        Patch,      // `patch` was applied
        TurnStarted, TurnEnded, DecisionWaiting, DecisionAnswered, Compaction,
        Started,    // a harness started or resumed it
        Closed,
        Summary,    // its sidebar summary changed
        Busy,       // the running flag changed
    };
    Kind kind;
    std::optional<SessionId> id;
    core::NodeId node{};
    PatchPtr patch;
};

// What a session config contribution is for.
struct Target {
    std::string_view harness;
    const contracts::Caps* caps = nullptr;
    bool resume = false;
};

// Starts the harness of a session a feature creates in the library itself (fork, rewind,
// compaction), which then becomes active. Runs on the thread pool; wrap the engine with `hold`.
using Starter = std::function<Result<HarnessPtr>(contracts::SessionConfig)>;
struct Spawn {
    SessionId id;
    std::string harness;
    Starter start;
    std::optional<contracts::Prompt> prompt;
};

class SessionRuntime : public QObject {
    Q_OBJECT
  public:
    explicit SessionRuntime(Services& services, QObject* parent = nullptr);
    ~SessionRuntime() override;

    // ---- harnesses
    [[nodiscard]] const std::vector<Harness>& harnesses() const { return harnesses_; }
    [[nodiscard]] const Harness* harness(std::string_view id) const;
    // The harness whose model catalog and roles the models screens show (omp); empty when none.
    [[nodiscard]] std::string_view roles_harness() const;
    // The harness new sessions start on.
    [[nodiscard]] const std::optional<std::string>& next_harness() const { return next_; }
    // Routes new sessions to `id`, saved as `[harness] default`; a fresh shown session restarts on it.
    void switch_harness(const std::string& id);
    // Runs harness `id` on `executable` (`nullopt`: its default), saved in `[harness.executables]`.
    void set_executable(const std::string& id, std::optional<std::filesystem::path> executable);
    // Probes every harness's availability again.
    void probe();
    [[nodiscard]] bool probing() const { return !probing_.empty(); }

    // ---- where new sessions run
    [[nodiscard]] const std::filesystem::path& cwd() const { return cwd_; }
    void set_cwd(std::filesystem::path cwd);
    [[nodiscard]] const std::optional<std::string>& project() const { return project_; }
    void set_project(std::optional<std::string> project);
    [[nodiscard]] std::string_view access() const { return access_ ? std::string_view(*access_) : ACCESS_DEFAULT; }
    // The modes the shown (else next) session's harness offers.
    [[nodiscard]] std::vector<AccessMode> access_modes() const;
    // Saves `id`; the open session restarts on it once its turn ends.
    void set_access(const std::string& id);

    // ---- sessions
    [[nodiscard]] const std::map<SessionId, LiveSession, std::less<>>& sessions() const { return open_; }
    [[nodiscard]] const LiveSession* get(std::string_view id) const;
    [[nodiscard]] const LiveSession* active() const;
    [[nodiscard]] const std::optional<SessionId>& active_id() const { return active_; }
    [[nodiscard]] const std::optional<SessionId>& starting() const { return starting_; }
    // Busy and driven by a live or starting harness.
    [[nodiscard]] bool running(std::string_view id) const;
    [[nodiscard]] session::Library& library() const { return *services_.library; }
    // Deletes the journals of `empty` sessions unless opened since; a note per one that failed.
    std::vector<std::string> delete_empty(const std::vector<std::string>& empty) const;

    // Starts a session on the next harness; `prompt` goes out once it runs.
    void start(std::optional<contracts::Prompt> prompt = std::nullopt);
    // Shows session `id`, loading it from its journal when needed.
    Result<> open(const SessionId& id);
    // Shows the center without a session.
    void show_none();
    // Sends to the shown session, resuming it on a fresh harness when none runs it.
    void send(contracts::Prompt prompt);
    void interrupt();
    // Closes session `id` and stops its harness; `remove` deletes its journal too once the harness
    // is down, then calls `removed` with the outcome.
    void close(const SessionId& id, bool remove = false, std::function<void(const Result<>&)> removed = {});
    void spawn(Spawn spawn);
    // Runs `call` on session `id`'s harness on the thread pool; a failure becomes a notice naming `what`.
    void call(const SessionId& id, const char* what, std::function<Result<>(harness::Engine&)> call,
              std::function<void(bool ok)> done = {});
    // Sends `command` to session `id`'s harness through `call`.
    void command(const SessionId& id, const char* what, contracts::Command command, std::function<void(bool ok)> done = {});
    // Stops every harness (app shutdown).
    void shutdown();

    // Features shape every session started or resumed, and every prompt sent to a running harness.
    // Host tools go into `config.host_tools`.
    std::vector<std::function<void(contracts::SessionConfig&, const Target&)>> contribute;
    std::vector<std::function<void(const SessionId&, contracts::Prompt&)>> before_send;

  Q_SIGNALS:
    void sessionEvent(const loa::ui::SessionEvent& event);
    void notice(const QString& text);
    // A prompt that could not go out, back to the composer.
    void promptReturned(const QString& text);
    void harnessesChanged();
    void cwdChanged();

  private:
    void emit_event(SessionEvent::Kind kind, std::optional<SessionId> id, core::NodeId node = {}, PatchPtr patch = {});
    void add(const harness::Harness& row, std::optional<std::filesystem::path> executable);
    void pick_next();
    Result<LiveSession*> load(std::string_view id);
    void attach(LiveSession& s, HarnessPtr harness);
    void reload(LiveSession& s, core::Dom dom);
    void launch(SessionId id, std::string harness, bool resume, std::optional<contracts::Prompt> prompt, Starter start);
    [[nodiscard]] contracts::SessionConfig base_config(const SessionId& id, std::string_view harness, const core::Dom* dom) const;
    void started(const SessionId& id, Result<HarnessPtr> harness, bool resume, std::optional<contracts::Prompt> prompt);
    void continue_in_new_session(contracts::Prompt prompt);
    void give_back(const QString& why, const std::optional<contracts::Prompt>& prompt);
    void pump();
    void feed(LiveSession& s);
    void set_busy(LiveSession& s, bool busy);
    void release(HarnessPtr harness, std::function<void()> done = {});
    void restart();

    Services& services_;
    std::vector<Harness> harnesses_;
    std::vector<std::string> probing_;
    std::optional<std::string> next_;
    std::filesystem::path cwd_;
    std::optional<std::string> project_;
    std::optional<std::string> access_;
    bool restart_for_access_ = false;
    std::map<SessionId, LiveSession, std::less<>> open_;
    // Sessions whose harness is stopping for a restart, and the prompt each waits to send.
    std::set<std::string, std::less<>> releasing_;
    std::map<std::string, contracts::Prompt, std::less<>> held_;
    std::optional<SessionId> active_, starting_;
    QTimer frame_;
};

// `engine` as a `HarnessPtr` that keeps `writer` (its sink) alive.
[[nodiscard]] HarnessPtr hold(std::unique_ptr<harness::Engine> engine, std::shared_ptr<bus::SessionWriter> writer);

// The `<turn>` children of the session root, oldest first.
[[nodiscard]] std::vector<const core::Node*> dom_turns(const core::Dom& dom);
[[nodiscard]] std::optional<std::filesystem::path> session_cwd(const core::Dom& dom);
// The top bar status of the latest turn unless it finished normally ("Running", "Error", …).
[[nodiscard]] std::optional<std::string_view> turn_status(const core::Dom& dom);

// The library's sessions, newest first, with a note per unreadable one; sessions without a turn
// (unless they continue another) are listed to delete. Reads every journal: run it off the GUI thread.
struct Recents {
    std::vector<contracts::SessionSummary> summaries;
    std::vector<std::string> problems;
    // Sessions without a turn that continue no other, for `SessionRuntime::delete_empty`.
    std::vector<std::string> empty;
};
[[nodiscard]] Recents load_recents(const session::Library& library);

} // namespace loa::ui
