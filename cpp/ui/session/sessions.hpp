#pragma once

// Everything about sessions around the chat: the sidebar's sessions (read from the library at boot and
// kept in step), opening and deleting, branching (fork, fork at a turn, rewind, compaction), app plan
// mode for harnesses without one, rules and the advisor for harnesses without them, omp model roles
// (`/role`), native import and export, the Agents, Jobs and Session tree tabs, subagent windows and
// the harness's own `/` commands in the composer.

#include <map>
#include <set>
#include <string>

#include <QObject>

#include "core/workbench.hpp"
#include "loa/session/session.hpp"
#include "session/runtime.hpp"

namespace loa::ui {

class AgentsPane;
class SessionTree;

class Sessions : public QObject {
    Q_OBJECT
  public:
    explicit Sessions(Workbench& wb);

    // Shows session `id` (a peer's through `open_remote`).
    void open(const std::string& id);
    // Closes session `id` and deletes its journal.
    void remove(const std::string& id);
    void fork_active();
    void fork_at(const std::string& id, core::NodeId turn);
    void rewind(const std::string& id, core::NodeId node);
    void compact(const QString& instructions);
    void set_mode(core::SessionMode mode);
    // Switches the shown session to one of omp's model roles once it is idle.
    void role(const std::string& role);
    void show_transfer();
    void export_session(bool xml, std::optional<std::filesystem::path> path = std::nullopt);
    // Imports a native session file in the background and shows it.
    void import(const std::filesystem::path& path);

    // Peers open sessions they mirror; returns false for an id that is not theirs.
    std::function<bool(const std::string& id)> open_remote;

  private:
    void on_event(const SessionEvent& e);
    void reload_shown();
    // The mode chip from the shown session's mode, app plan mode included.
    void refresh_mode();
    // The Session tab's family tree around `id`.
    void refresh_tree(const std::string& id);
    void apply_mode(core::SessionMode mode);
    // Branches `source` at `target` (its state after some patch) into a new session titled `title`;
    // `compaction` summarizes it with the small model instead (following `instructions`).
    void spawn_branch(const std::string& source, const core::Dom& target, std::string title, const char* verb,
                      bool compaction, const std::optional<std::string>& instructions);
    void submit_plan(const SessionId& session, core::NodeId turn);
    bool answer_plan(const LiveSession& s, core::NodeId decision, const contracts::Answer& answer);
    void advise(const SessionId& session, core::NodeId turn);
    void switch_role(const std::string& id, const std::string& role);
    [[nodiscard]] contracts::Caps caps(std::string_view harness) const;
    [[nodiscard]] bool asks_first(std::string_view harness) const;
    [[nodiscard]] session::PlanGate& gate() const { return *wb_.runtime.library().plans; }
    void register_commands();

    Workbench& wb_;
    AgentsPane* agents_;
    AgentsPane* jobs_;
    SessionTree* tree_;
    // Plan mode for harnesses without one; the library's gate denies tool approvals while it is on.
    struct Plan {
        session::PermitPtr permit;
        std::optional<core::NodeId> step;
    };
    std::map<std::string, Plan, std::less<>> plans_;
    std::mutex hooks_mutex_;
    std::map<std::string, session::hooks::TurnHooks, std::less<>> hooks_;
    std::map<std::string, std::string, std::less<>> pending_roles_, role_notes_;
    std::set<std::string, std::less<>> switching_roles_;
    // Compacted successor → the session it replaces.
    std::map<std::string, std::string, std::less<>> compacted_;
};

} // namespace loa::ui
