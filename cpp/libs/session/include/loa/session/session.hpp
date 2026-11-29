#pragma once

// Every session on this node: `Library` keeps them as journals under one root and opens them as
// writers on the bus. It forks, rewinds, compacts, imports and exports at the DOM/journal level;
// the caller starts the harness side (`harness::Engine`) with the `Branch` it returns.
// Plan mode (`PlanGate`) and turn hooks (rules files, advisor) cover harnesses that lack them.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/bus/bus.hpp"
#include "loa/contracts/account.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/core/dom.hpp"

namespace loa::session {

using Writer = std::shared_ptr<bus::SessionWriter>;
// Sends a command to the session's running harness.
using Send = std::function<Result<>(contracts::Command)>;

class PlanGate;

// Held while plan mode is on; destroying it restores normal tool permissions.
class PlanPermit {
  public:
    PlanPermit(std::shared_ptr<PlanGate> gate, std::string session) : gate_(std::move(gate)), session_(std::move(session)) {}
    PlanPermit(const PlanPermit&) = delete;
    PlanPermit& operator=(const PlanPermit&) = delete;
    ~PlanPermit();

  private:
    std::shared_ptr<PlanGate> gate_;
    std::string session_;
};
using PermitPtr = std::unique_ptr<PlanPermit>;

// Per-session read-only tool gate, enforced by denying the harness's tool approvals.
class PlanGate : public std::enable_shared_from_this<PlanGate> {
  public:
    // `session`'s harness asks before every tool that writes or executes.
    void enforce_through_approvals(std::string_view session);
    [[nodiscard]] bool enforceable(std::string_view session) const;
    [[nodiscard]] bool active(std::string_view session) const;
    // A deny for a waiting tool approval while plan mode is on.
    [[nodiscard]] std::optional<contracts::Answer> verdict(std::string_view session, const core::Node& decision) const;
    // Keeps `session` in plan mode while held; `unsupported` unless enforceable.
    [[nodiscard]] Result<PermitPtr> permit(std::string_view session);

  private:
    friend class PlanPermit;
    struct Entry {
        bool enforced = false;
        std::size_t permits = 0;
    };
    mutable std::mutex mutex_;
    std::map<std::string, Entry, std::less<>> sessions_;
};

// A new session made from another: its writer, its DOM, and how to start its harness.
struct Branch {
    Writer writer;
    core::Dom dom;
    contracts::Mode mode = contracts::Mode::start; // `fork`: journal fork; `start`: seeded with history
    // A linked fork: the source as forked, its turns copied under the new root by `copy_history`.
    core::Dom history;
};

class Library {
  public:
    // `local` owns every session this library creates or opens; peer requests pass `authorize`.
    Library(std::filesystem::path root, bus::Bus& bus, bus::NodeKey local, bus::Authorize authorize = {},
            bus::Sync sync = bus::Sync::batch);
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
    [[nodiscard]] bus::Bus& bus() const noexcept { return bus_; }

    [[nodiscard]] Result<std::vector<bus::SessionMeta>> list() const;
    [[nodiscard]] Result<Writer> create(std::string_view id) const;
    // The live session, opening it from its journal when needed.
    [[nodiscard]] Result<Writer> open(std::string_view id) const;
    [[nodiscard]] Writer live(std::string_view id) const;
    // Closes a live session (syncs and unlocks its journal); whether it was live.
    bool close(std::string_view id) const;
    // Closes and deletes a session; its forks keep working.
    [[nodiscard]] Result<> remove(std::string_view id) const;

    // The DOM now, or right after patch `seq`.
    [[nodiscard]] Result<core::Dom> load(std::string_view id, std::optional<std::uint64_t> seq = {}) const;
    // Seq of the patch inserting each top-level `<turn>` still in the session.
    [[nodiscard]] Result<std::vector<std::pair<core::NodeId, std::uint64_t>>> turn_seqs(std::string_view id) const;
    [[nodiscard]] Result<std::optional<std::uint64_t>> inserted_at(std::string_view id, core::NodeId node) const;
    // The state right before the turn holding `node` started.
    [[nodiscard]] Result<core::Dom> before_turn(std::string_view id, core::NodeId node) const;
    // The state right before the turn after `turn` started, or the current one.
    [[nodiscard]] Result<core::Dom> through_turn(std::string_view id, core::NodeId turn) const;

    // Branches `source` after patch `seq` into `new_id`: a journal fork when the harness forks
    // natively, else a fresh session linked to the source with its history in `config.context`.
    [[nodiscard]] Result<Branch> fork(std::string_view source, std::uint64_t seq, std::string_view new_id,
                                      bool native, contracts::SessionConfig& config) const;
    // Rewinds `id` in place: drops every patch after `seq` and reopens its writer.
    [[nodiscard]] Result<Writer> truncate(std::string_view id, std::uint64_t seq) const;
    // App-side compaction: records `summary` as a `<compaction>` covering every turn of `source`
    // and starts `new_id` linked to it, seeded with the summary.
    [[nodiscard]] Result<Branch> compact(std::string_view source, std::string_view summary, std::string_view model,
                                         std::string_view new_id, contracts::SessionConfig& config) const;

    [[nodiscard]] Result<Writer> import(const contracts::NativeOps& native, const std::filesystem::path& file,
                                        std::string_view id, std::string_view node) const;
    using StagedLoad = std::function<Result<>(const std::filesystem::path& staging, const std::filesystem::path& target,
                                              core::PatchSink& sink)>;
    // Builds an import and its assets out of sight, then exposes it in one rename.
    [[nodiscard]] Result<> import_staged(std::string_view id, std::string_view node, std::string_view project,
                                         const StagedLoad& load) const;
    // Imports a subagent's native file as a child of `parent` linked at its `<job>`; reused until
    // the file changes.
    [[nodiscard]] Result<std::string> import_child(const contracts::NativeOps& native, std::string_view parent,
                                                   core::NodeId job, const std::filesystem::path& file,
                                                   std::string_view node) const;
    [[nodiscard]] Result<> export_(const contracts::NativeOps& native, std::string_view id,
                                   const std::filesystem::path& out) const;
    [[nodiscard]] Result<> export_xml(std::string_view id, const std::filesystem::path& out) const;

    const std::shared_ptr<PlanGate> plans = std::make_shared<PlanGate>();

  private:
    [[nodiscard]] Result<Writer> attach(std::string_view id, bus::Journal journal, core::Dom dom) const;
    [[nodiscard]] Result<Writer> import_with(std::string_view id, std::string_view node,
                                             std::optional<std::string_view> project,
                                             const std::function<Result<>(core::PatchSink&)>& load) const;
    [[nodiscard]] Result<Branch> linked(std::string_view parent, std::uint64_t seq, std::string_view new_id,
                                        std::string_view history, contracts::SessionConfig& config) const;

    std::filesystem::path root_;
    bus::Bus& bus_;
    bus::NodeKey local_;
    bus::Authorize authorize_;
    bus::Sync sync_;
};

// The visible history as text (compactions replace the turns they cover), to seed a session.
[[nodiscard]] Result<std::string> translated_history(const core::Dom& dom);
// Copies the children of `from`'s root (turns, compactions, …) under `to_root` in `to`, so a linked
// fork shows the history it continues.
[[nodiscard]] Result<> copy_history(const core::Dom& from, core::PatchSink& to, core::NodeId to_root);
// The visible text of one `<turn>`: messages (no thinking) and tool calls with input and result.
[[nodiscard]] std::string turn_transcript(const core::Dom& dom, core::NodeId turn);
// What the small model is asked when the app compacts a session.
[[nodiscard]] std::string compaction_prompt(std::string_view history, std::optional<std::string_view> instructions);

struct RoleSelected {
    std::string model;
    std::optional<std::string> effort_error; // why the thinking level wasn't applied
    friend bool operator==(const RoleSelected&, const RoleSelected&) = default;
};
// Switches to `role`, trying `candidates` (model selectors) in order, and records it on `root`.
[[nodiscard]] Result<RoleSelected> select_role(const Send& send, core::PatchSink& sink, core::NodeId root,
                                               std::string role, std::vector<std::string> candidates);

namespace plan {

inline constexpr std::string_view PLAN_STEP =
    "[Plan mode] Tools that change files or run commands are blocked until the user approves a plan. Investigate "
    "with read-only tools only, then answer with a concise numbered plan for the user to review. Do not make any "
    "changes yet.";
inline constexpr std::string_view DENY_REASON = "Plan mode is read-only: write a plan for the user to review instead.";

// The user's text followed by the plan step.
[[nodiscard]] std::string wrap_prompt(std::string_view text);
// Sets the session's `mode` to plan and adds the in-progress plan `<todo>`; returns it.
[[nodiscard]] Result<core::NodeId> begin(const core::Dom& dom, core::PatchSink& sink);
// Completes `step` and adds a waiting `<decision kind="plan">` under the session.
[[nodiscard]] Result<core::NodeId> submit(core::PatchSink& sink, core::NodeId session, core::NodeId step,
                                          std::string_view plan);
// A plan review the app raised (directly under `<session>`).
[[nodiscard]] bool is_app_plan(const core::Dom& dom, core::NodeId decision);
// The last assistant text of `turn`.
[[nodiscard]] std::optional<std::string_view> plan_text(const core::Dom& dom, core::NodeId turn);
// The in-progress plan `<todo>`.
[[nodiscard]] std::optional<core::NodeId> open_step(const core::Dom& dom);

struct Approve {};
struct Edit {
    std::string plan;
};
struct Reject {
    std::string feedback;
};
using Verdict = std::variant<Approve, Edit, Reject>;

// Plan mode is over: send `prompt` to carry out the plan.
struct Execute {
    std::string prompt;
};
// Still in plan mode: send `prompt` for a revised plan; `step` is the new plan step.
struct Revise {
    std::string prompt;
    PermitPtr permit;
    core::NodeId step;
};
using Outcome = std::variant<Execute, Revise>;

// Records the answer on an app plan review; on approval leaves plan mode (`SetMode` through `send`,
// ignoring `unsupported`) and releases `permit`.
[[nodiscard]] Result<Outcome> answer(const Send& send, const core::Dom& dom, core::PatchSink& sink,
                                     core::NodeId decision, std::string by, Verdict verdict, PermitPtr permit);

} // namespace plan

namespace hooks {

inline constexpr std::string_view ADVISOR = "advisor"; // `by` of advisor notes

// An omp rule file: `~/.omp/agent/rules/*.md` or the project's `.omp/rules/*.md` (project wins).
struct Rule {
    std::string name; // file stem
    std::filesystem::path path;
    std::optional<std::string> description;
    bool always = false; // `alwaysApply: true` or no front matter: included whole
    std::string body;
    friend bool operator==(const Rule&, const Rule&) = default;
};

[[nodiscard]] std::vector<Rule> discover_rules(const std::filesystem::path& cwd, const std::filesystem::path& home);
[[nodiscard]] std::optional<std::string> rules_context(const std::vector<Rule>& rules);

// Per-session hook state: the rules the agent has and the advisor note not sent yet.
class TurnHooks {
  public:
    // A starting session: `rules` go into `config.context`.
    [[nodiscard]] static TurnHooks start(contracts::SessionConfig& config, std::optional<std::string> rules);
    // A resumed session whose context already carries `rules`.
    [[nodiscard]] static TurnHooks resumed(std::optional<std::string> rules);
    // The text to send for `text`: changed rules and the pending advisor note go first.
    [[nodiscard]] std::string before_turn(std::optional<std::string> rules, std::string_view text);
    void advise(std::string note) { note_ = std::move(note); }
    [[nodiscard]] const std::optional<std::string>& pending_note() const { return note_; }
    [[nodiscard]] const std::optional<std::string>& rules() const { return rules_; }

  private:
    std::optional<std::string> rules_, note_;
};

// What the advisor model is asked about `turn`.
[[nodiscard]] std::string advisor_prompt(const core::Dom& dom, core::NodeId turn, std::optional<std::string_view> rules);
// The note in the advisor's `answer`, or `nullopt` for "OK".
[[nodiscard]] std::optional<std::string> advisor_note(std::string_view answer);
// Records an advisor note at the end of `turn`.
[[nodiscard]] Result<core::NodeId> record_note(core::PatchSink& sink, core::NodeId turn, std::string_view note);

} // namespace hooks

} // namespace loa::session
