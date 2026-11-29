#include "session/sessions.hpp"

#include <QFileDialog>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "core/main_window.hpp"
#include "core/windows.hpp"
#include "kit/text.hpp"
#include "kit/widgets.hpp"
#include "loa/core/value.hpp"
#include "loa/harness/harness.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/util.hpp"
#include "loa/session/session.hpp"
#include "loa/settings/models.hpp"
#include "panel/agents_pane.hpp"
#include "panel/session_tree.hpp"
#include "session/composer.hpp"
#include "session/decisions.hpp"

namespace loa::ui {
namespace {

namespace attr = core::attr;
namespace plan = session::plan;
QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

core::SessionMode mode_of(const core::Dom& dom) {
    const auto* root = dom.root();
    const auto m = root ? root->str_attr(attr::MODE) : std::nullopt;
    return m ? core::parse<core::SessionMode>(*m).value_or(core::SessionMode::Normal) : core::SessionMode::Normal;
}

std::string title_of(const core::Dom& dom) {
    auto s = contracts::SessionSummary::from_dom(dom, false);
    return s ? s->title : "session";
}

// The harness's `/` commands from the latest list its adapter recorded (omp's `commands`, ACP's
// `availableCommands`).
std::vector<std::pair<QString, QString>> harness_commands(const core::Dom& dom) {
    const core::Node* listed = nullptr;
    for (const auto& n : dom.iter())
        if (n.kind == core::ElementKind::Ext && n.str_attr(attr::TYPE) == "available_commands_update") listed = &n;
    std::vector<std::pair<QString, QString>> out;
    auto json = listed ? runtime::json::parse(listed->text) : std::unexpected(Error(Errc::not_found, ""));
    if (!json) return out;
    const auto* list = json->find("commands") ? json->find("commands") : json->find("availableCommands");
    const auto harness = qs(listed->str_attr(attr::HARNESS).value_or("harness"));
    if (list && list->as_array())
        for (const auto& c : *list->as_array())
            if (const auto* name = c.find("name"); name && name->as_string()) {
                const auto* d = c.find("description");
                out.emplace_back(qs(*name->as_string()), harness + QStringLiteral(": ") + qs(d && d->as_string() ? *d->as_string() : ""));
            }
    return out;
}

// omp's model roles with their candidates, from its config.yml.
Result<std::vector<std::pair<std::string, std::vector<std::string>>>> model_roles(const std::filesystem::path& path) {
    auto config = settings::omp::OmpConfig::load(path);
    if (!config) return fail(Errc::io, "Can't read " + path.string() + ": " + config.error().to_string());
    auto roles = config->model_roles();
    if (!roles) return fail(Errc::parse, "Can't read the model roles in " + path.string() + ": " + roles.error().to_string());
    std::vector<std::pair<std::string, std::vector<std::string>>> out;
    for (const auto& r : *roles) {
        std::vector<std::string> c;
        for (const auto& m : r.candidates) c.push_back(m.to_string());
        out.emplace_back(r.role, std::move(c));
    }
    return out;
}

// Sends commands to a running harness from the thread pool.
session::Send send_to(HarnessPtr h) {
    return [h = std::move(h)](contracts::Command c) { return h->send(std::move(c)); };
}

struct BranchJob {
    std::shared_ptr<session::Library> library;
    const harness::Harness* row;
    bool native_fork;
    projects::Summarize summarize; // compaction only
    std::string source;
    std::uint64_t seq;
    std::optional<std::string> instructions;
    std::string title, id;
};

// Creates the branch in the library, starts its harness and titles it. Blocks: runs on the thread pool.
Result<HarnessPtr> start_branch(const BranchJob& job, contracts::SessionConfig config) {
    config.named = true;
    Result<session::Branch> branch = std::unexpected(Error(Errc::not_found, ""));
    if (job.summarize) {
        auto dom = job.library->load(job.source);
        if (!dom) return std::unexpected(dom.error());
        auto history = session::translated_history(*dom);
        if (!history) return std::unexpected(history.error());
        const auto wanted = job.instructions ? std::optional<std::string_view>(*job.instructions) : std::nullopt;
        auto summary = job.summarize(std::nullopt, session::compaction_prompt(*history, wanted), "");
        if (!summary) return std::unexpected(summary.error());
        branch = job.library->compact(job.source, summary->first, summary->second.value_or("smol"), job.id, config);
    } else {
        branch = job.library->fork(job.source, job.seq, job.id, job.native_fork, config);
    }
    if (!branch) return std::unexpected(branch.error());
    auto engine = harness::Engine::start(*job.row, std::move(config), branch->mode, *branch->writer, branch->dom);
    if (!engine) return std::unexpected(engine.error());
    if (auto root = branch->writer->with_dom([](const core::Dom& d) { return d.root() ? std::optional(d.root()->id) : std::nullopt; })) {
        // A linked fork shows the history it continues.
        if (auto copied = session::copy_history(branch->history, *branch->writer, *root); !copied) return std::unexpected(copied.error());
        (void)branch->writer->commit(core::Draft::set(*root, std::string(attr::TITLE), job.title));
    }
    return hold(std::move(*engine), branch->writer);
}

} // namespace

Sessions::Sessions(Workbench& wb) : wb_(wb) {
    wb.sessions = this;
    agents_ = new AgentsPane(core::JobKind::Subagent);
    jobs_ = new AgentsPane(core::JobKind::Shell);
    tree_ = new SessionTree;
    wb.window->add_tab(QStringLiteral("agents"), QStringLiteral("Agents"), Icon::Bot, agents_);
    wb.window->add_tab(QStringLiteral("jobs"), QStringLiteral("Jobs"), Icon::Cpu, jobs_);
    wb.window->add_tab(QStringLiteral("session"), QStringLiteral("Session"), Icon::GitFork, tree_);
    for (auto* pane : {agents_, jobs_}) {
        connect(pane, &AgentsPane::cancel, this, [this] { notify(QStringLiteral("Interrupting the turn that runs this job")), wb_.runtime.interrupt(); });
        connect(pane, &AgentsPane::openSubagent, this, [this](const QString& id, const QString& title) {
            if (const auto& s = wb_.runtime.active_id()) open_subagent_window(wb_, *s, id, title);
        });
        connect(pane, &AgentsPane::detach, this, [this](const QString& ref, const QString& title) {
            auto dom = wb_.runtime.library().load(ref.toStdString());
            if (!dom) return notify(QStringLiteral("The subagent's session %1 isn't stored here").arg(ref));
            open_transcript_window(wb_, ref, title, std::move(*dom));
        });
    }
    connect(tree_, &SessionTree::open, this, [this](const QString& s) { open(s.toStdString()); });
    connect(tree_, &SessionTree::fork, this, [this](const QString& s, core::NodeId t) { fork_at(s.toStdString(), t); });
    connect(tree_, &SessionTree::rewind, this, [this](const QString& s, core::NodeId t) { rewind(s.toStdString(), t); });
    connect(&wb.runtime, &SessionRuntime::sessionEvent, this, &Sessions::on_event);
    wb.runtime.contribute.push_back([this](contracts::SessionConfig& config, const Target& target) {
        if (asks_first(target.harness)) gate().enforce_through_approvals(config.session_id);
        if (target.caps && target.caps->advisor_rules) return;
        auto hooks = session::hooks::TurnHooks::start(config, session::hooks::rules_context(session::hooks::discover_rules(config.cwd, wb_.services.home)));
        std::lock_guard lock(hooks_mutex_);
        hooks_.insert_or_assign(config.session_id, std::move(hooks));
    });
    wb.runtime.before_send.push_back([this](const SessionId& id, contracts::Prompt& prompt) {
        if (auto it = role_notes_.find(id.as_str()); it != role_notes_.end()) {
            prompt.text = "The active model role is now `" + it->second + "`.\n\n" + prompt.text;
            role_notes_.erase(it);
        }
        const auto* s = wb_.runtime.get(id.as_str());
        if (s && !caps(s->harness_id().value_or("")).advisor_rules) {
            const auto cwd = session_cwd(s->dom).value_or(wb_.runtime.cwd());
            auto rules = session::hooks::rules_context(session::hooks::discover_rules(cwd, wb_.services.home));
            std::lock_guard lock(hooks_mutex_);
            auto it = hooks_.find(id.as_str());
            if (it == hooks_.end()) it = hooks_.emplace(id.str(), session::hooks::TurnHooks::resumed(rules)).first;
            prompt.text = it->second.before_turn(std::move(rules), prompt.text);
        }
        if (gate().active(id.as_str()) && prompt.text.find(plan::PLAN_STEP) == std::string::npos) prompt.text = plan::wrap_prompt(prompt.text);
    });
    wb.decisions->routes.push_back([this](const LiveSession& s, core::NodeId d, const contracts::Answer& a) {
        return plan::is_app_plan(s.dom, d) && answer_plan(s, d, a);
    });
    // The sidebar fills once the sessions on disk have been read.
    async(this, [&lib = wb.runtime.library()] { return load_recents(lib); }, [this](Recents r) {
        for (auto& p : wb_.runtime.delete_empty(r.empty)) r.problems.push_back(std::move(p));
        for (const auto& s : r.summaries) wb_.window->sidebar().upsert(s);
        if (!r.problems.empty()) notify(QString::fromStdString(r.problems.front()) + (r.problems.size() > 1 ? QStringLiteral(" (and more)") : QString()));
    });
    register_commands();
}

contracts::Caps Sessions::caps(std::string_view harness) const {
    const auto* h = wb_.runtime.harness(harness);
    return h ? h->caps : contracts::Caps{};
}

bool Sessions::asks_first(std::string_view harness) const {
    const auto* h = wb_.runtime.harness(harness);
    return h && !h->traits.approval_modes.empty();
}

void Sessions::open(const std::string& id) {
    if (open_remote && open_remote(id)) return;
    if (auto r = wb_.runtime.open(SessionId(id)); !r) notify(QString::fromStdString(r.error().msg));
}

void Sessions::remove(const std::string& id) {
    if (open_remote && id.find(':') != std::string::npos && !wb_.runtime.get(id))
        return notify(QStringLiteral("A peer's session is deleted on its own node; revoke or let the grant end to hide it"));
    plans_.erase(id);
    // The runtime stops the harness first, then deletes; the row goes only once the journal is gone.
    wb_.runtime.close(SessionId(id), true, [this, id](const Result<>& r) {
        if (!r) return;
        wb_.window->sidebar().remove(id);
        wb_.services.edit_config("pins", [&](settings::Config& c) { c.pinned.erase(id); });
    });
}

void Sessions::on_event(const SessionEvent& e) {
    using K = SessionEvent::Kind;
    if (!e.id) return e.kind == K::Activated ? reload_shown() : void();
    const auto id = e.id->str();
    const auto* s = wb_.runtime.get(id);
    if (s && s->summary && (e.kind == K::Summary || e.kind == K::Loaded || e.kind == K::Activated)) wb_.window->sidebar().upsert(*s->summary);
    if (e.kind == K::Busy) wb_.window->sidebar().refresh();
    if (e.kind == K::Activated) {
        // A compacted session's successor takes its place.
        if (auto it = compacted_.find(id); it != compacted_.end()) {
            wb_.runtime.close(SessionId(it->second), false);
            compacted_.erase(it);
        }
        return reload_shown();
    }
    const bool shown = wb_.runtime.active_id() == e.id;
    // The mode lives on the root: keep the mode chip on it.
    if (shown && s && e.kind == K::Patch && s->dom.root() && e.node == s->dom.root()->id) refresh_mode();
    if (shown && (e.kind == K::Patch || e.kind == K::Loaded)) {
        agents_->show_dom(&s->dom);
        jobs_->show_dom(&s->dom);
        if (e.kind == K::Loaded || (e.patch && std::holds_alternative<core::op::Insert>(e.patch->op))) wb_.composer->set_harness_commands(harness_commands(s->dom));
        if (e.patch && std::holds_alternative<core::op::Insert>(e.patch->op))
            if (const auto* node = s->dom.get(e.patch->node); node && node->kind == core::ElementKind::Job)
                wb_.window->reveal_tab(node->str_attr(attr::KIND) == "subagent" ? QStringLiteral("agents") : QStringLiteral("jobs"));
    }
    // Plan mode on a harness without one: deny tool approvals while it is on.
    if (e.kind == K::DecisionWaiting && s)
        if (const auto* decision = s->dom.get(e.node))
            if (auto deny = gate().verdict(id, *decision)) wb_.runtime.command(*e.id, "Deny the tool in plan mode", std::move(*deny));
    if (e.kind == K::TurnEnded && s) {
        if (auto it = pending_roles_.find(id); it != pending_roles_.end()) {
            auto role = std::move(it->second);
            pending_roles_.erase(it);
            switch_role(id, role);
        }
        const auto* turn = s->dom.get(e.node);
        if (shown) refresh_tree(id);
        if (turn && turn->str_attr(attr::STATUS) == "done") {
            if (gate().active(id)) submit_plan(*e.id, e.node);
            advise(*e.id, e.node);
        }
    }
    if (e.kind == K::Closed) {
        plans_.erase(id), pending_roles_.erase(id), switching_roles_.erase(id), role_notes_.erase(id);
        std::lock_guard lock(hooks_mutex_);
        hooks_.erase(id);
    }
}

void Sessions::refresh_mode() {
    const auto* s = wb_.runtime.active();
    const bool plan = s && (mode_of(s->dom) == core::SessionMode::Plan || plans_.contains(s->id.as_str()));
    PickerSpec mode{QStringLiteral("Mode"), {}, plan ? QStringLiteral("plan") : QStringLiteral("normal"), {},
                    [this](const QString& m) { set_mode(m == QStringLiteral("plan") ? core::SessionMode::Plan : core::SessionMode::Normal); }};
    if (s) mode.choices = {{QStringLiteral("normal"), QStringLiteral("Normal")}, {QStringLiteral("plan"), QStringLiteral("Plan")}};
    wb_.composer->set_picker(QStringLiteral("mode"), mode);
}

void Sessions::refresh_tree(const std::string& id) {
    async(this, [&lib = wb_.runtime.library(), id] { return read_family(lib, id); },
          [this, id](std::vector<TreeSession> fam) { tree_->show_family(fam, id); });
}

// The shown session changed: panes, composer mode and commands, plan mode, the session tree.
void Sessions::reload_shown() {
    const auto* s = wb_.runtime.active();
    agents_->show_dom(s ? &s->dom : nullptr);
    jobs_->show_dom(s ? &s->dom : nullptr);
    wb_.composer->set_harness_commands(s ? harness_commands(s->dom) : std::vector<std::pair<QString, QString>>{});
    if (!s) return refresh_mode(), tree_->show_family({}, {});
    const std::string id = s->id.str();
    const auto harness = s->harness_id().value_or("");
    if (asks_first(harness)) gate().enforce_through_approvals(id);
    if (mode_of(s->dom) == core::SessionMode::Plan && !plans_.contains(id) && !caps(harness).plan_mode) {
        if (auto permit = gate().permit(id)) plans_.insert_or_assign(id, Plan{std::move(*permit), plan::open_step(s->dom)});
        else notify(QStringLiteral("Plan mode can't be enforced here: %1").arg(qs(permit.error().to_string())));
    }
    refresh_mode();
    refresh_tree(id);
}

void Sessions::spawn_branch(const std::string& source, const core::Dom& target, std::string title, const char* verb,
                            bool compaction, const std::optional<std::string>& instructions) {
    const auto* src = wb_.runtime.get(source);
    std::optional<std::string> harness;
    if (src && src->harness_id()) harness = std::string(*src->harness_id());
    else if (const auto* root = target.root(); root && root->str_attr(attr::HARNESS)) harness = std::string(*root->str_attr(attr::HARNESS));
    if (!harness) return notify(QStringLiteral("Can't %1 a session that never started").arg(QLatin1String(verb)));
    const auto* h = wb_.runtime.harness(*harness);
    if (!h || !h->available || !h->row) return notify(QStringLiteral("Can't %1: %2 is unavailable").arg(QLatin1String(verb), qs(*harness)));
    const auto id = SessionId(std::format("loa-{}-{}", runtime::time::now_ms(), std::rand()));
    if (compaction) compacted_.insert_or_assign(id.str(), source), notify(QStringLiteral("Summarizing the session with the small model\u2026"));
    else if (src && src->busy) notify(QStringLiteral("The earlier branch keeps running; stop it from its own session if it should end"));
    auto job = std::make_shared<const BranchJob>(BranchJob{wb_.services.library, h->row, h->caps.fork,
                                                           compaction ? wb_.services.summarize : projects::Summarize{}, source,
                                                           target.seq(), instructions, std::move(title), id.str()});
    wb_.runtime.spawn(Spawn{id, *harness, [job](contracts::SessionConfig config) { return start_branch(*job, std::move(config)); }, std::nullopt});
    wb_.window->reveal_tab(QStringLiteral("session"));
}

void Sessions::fork_active() {
    const auto& id = wb_.runtime.active_id();
    if (!id) return notify(QStringLiteral("Open a session to fork it"));
    async(this, [&lib = wb_.runtime.library(), id = id->str()] { return lib.load(id); }, [this, id = id->str()](Result<core::Dom> target) {
        if (!target) return notify(QStringLiteral("Can't fork this session: %1").arg(qs(target.error().to_string())));
        spawn_branch(id, *target, "Fork of " + title_of(*target), "fork", false, std::nullopt);
    });
}

void Sessions::fork_at(const std::string& id, core::NodeId turn) {
    async(this, [&lib = wb_.runtime.library(), id, turn] { return lib.through_turn(id, turn); }, [this, id](Result<core::Dom> target) {
        if (!target) return notify(QStringLiteral("Can't fork this session: %1").arg(qs(target.error().to_string())));
        spawn_branch(id, *target, "Fork of " + title_of(*target), "fork", false, std::nullopt);
    });
}

// Continues the session from before the turn holding `node` in a new session; the original stays.
void Sessions::rewind(const std::string& id, core::NodeId node) {
    async(this, [&lib = wb_.runtime.library(), id, node] { return lib.before_turn(id, node); }, [this, id](Result<core::Dom> target) {
        if (!target) return notify(QStringLiteral("Can't rewind this session: %1").arg(qs(target.error().to_string())));
        const auto* current = wb_.runtime.get(id);
        spawn_branch(id, *target, title_of(current ? current->dom : *target) + " (rewound)", "rewind", false, std::nullopt);
    });
}

void Sessions::compact(const QString& instructions) {
    const auto* s = wb_.runtime.active();
    if (!s) return notify(QStringLiteral("Open a session to compact it"));
    if (!s->harness) return notify(QStringLiteral("Compaction needs the session running: send a message to resume it first"));
    if (s->busy) return notify(QStringLiteral("Wait for the turn to end before compacting"));
    std::optional<std::string> wanted;
    if (!instructions.isEmpty()) wanted = instructions.toStdString();
    if (caps(s->harness->harness()).compact) {
        notify(QStringLiteral("Compacting\u2026"));
        return wb_.runtime.command(s->id, "Compact", contracts::Compact{wanted});
    }
    if (!wb_.services.summarize) return notify(QStringLiteral("Compaction needs a small model call through omp, and omp isn't installed"));
    spawn_branch(s->id.str(), s->dom, title_of(s->dom) + " (compacted)", "compact", true, wanted);
}

void Sessions::set_mode(core::SessionMode mode) {
    apply_mode(mode);
    refresh_mode();
}

void Sessions::apply_mode(core::SessionMode mode) {
    const auto* s = wb_.runtime.active();
    if (!s) return;
    const auto id = s->id.str();
    const auto harness = std::string(s->harness_id().value_or(""));
    if (caps(harness).plan_mode) {
        if (!s->harness) return notify(QStringLiteral("The mode changes once the session runs: send a message first")), reload_shown();
        return wb_.runtime.command(s->id, "Set the mode", contracts::SetMode{mode});
    }
    if (mode == core::SessionMode::Plan && !plans_.contains(id)) {
        if (s->busy) return notify(QStringLiteral("Plan mode starts between turns: wait for this one to end")), reload_shown();
        if (asks_first(harness)) gate().enforce_through_approvals(id);
        auto permit = gate().permit(id);
        // `begin` commits through the writer, so it reads a copy: committing under `with_dom` would deadlock.
        auto step = permit ? plan::begin(s->writer->with_dom([](const core::Dom& d) { return d; }), *s->writer) : std::unexpected(permit.error());
        if (!step) return notify(QStringLiteral("Can't enter plan mode on %1: %2").arg(qs(harness), qs(step.error().to_string()))), reload_shown();
        plans_.insert_or_assign(id, Plan{std::move(*permit), *step});
        notify(QStringLiteral("Plan mode: tools that change files or run commands are blocked until you approve a plan"));
    } else if (mode == core::SessionMode::Normal && plans_.erase(id) > 0) {
        if (const auto* root = s->dom.root())
            if (auto r = s->writer->commit(core::Draft::set(root->id, std::string(attr::MODE), core::SessionMode::Normal)); !r)
                notify(qs(r.error().to_string()));
    }
}

void Sessions::submit_plan(const SessionId& session, core::NodeId turn) {
    auto it = plans_.find(session.as_str());
    const auto* s = wb_.runtime.get(session.as_str());
    if (it == plans_.end() || !it->second.step || !s || !s->dom.root()) return;
    auto text = plan::plan_text(s->dom, turn);
    if (!text) return;
    if (auto r = plan::submit(*s->writer, s->dom.root()->id, *it->second.step, *text); !r)
        return notify(QStringLiteral("Can't raise the plan review: %1").arg(qs(r.error().to_string())));
    it->second.step.reset();
}

bool Sessions::answer_plan(const LiveSession& s, core::NodeId decision, const contracts::Answer& reply) {
    if (!s.harness) return notify(QStringLiteral("The session isn't running: send a message to resume it, then answer the plan")), true;
    auto it = plans_.find(s.id.as_str());
    if (it == plans_.end()) return notify(QStringLiteral("This session isn't in plan mode anymore")), true;
    auto permit = std::move(it->second.permit);
    plans_.erase(it);
    const auto reason = reply.reason.value_or("");
    plan::Verdict verdict = plan::Reject{reason};
    if (!reply.values.empty() && reply.values[0] == core::answer::APPROVE) verdict = plan::Approve{};
    else if (!reply.values.empty() && reply.values[0] == core::answer::EDIT) verdict = plan::Edit{reason};
    const auto id = s.id;
    async(this,
          [h = s.harness, dom = s.dom, w = s.writer, decision, by = reply.by.empty() ? wb_.services.node_key : reply.by, verdict,
           permit = std::move(permit)]() mutable {
              return plan::answer(send_to(h), dom, *w, decision, std::move(by), std::move(verdict), std::move(permit));
          },
          [this, id](Result<plan::Outcome> r) {
              if (!r) return notify(QStringLiteral("Can't answer the plan: %1").arg(qs(r.error().to_string()))), reload_shown();
              std::string prompt;
              if (auto* e = std::get_if<plan::Execute>(&*r)) prompt = std::move(e->prompt);
              else {
                  auto& revise = std::get<plan::Revise>(*r);
                  plans_.insert_or_assign(id.str(), Plan{std::move(revise.permit), revise.step});
                  prompt = std::move(revise.prompt);
              }
              if (wb_.runtime.active_id() == id) wb_.runtime.send(contracts::Prompt{std::move(prompt), {}, wb_.services.node_key});
          });
    return true;
}

// The small model reviews each finished turn of harnesses without their own advisor.
void Sessions::advise(const SessionId& session, core::NodeId turn) {
    const auto* s = wb_.runtime.get(session.as_str());
    if (!wb_.services.summarize || !s || caps(s->harness_id().value_or("")).advisor_rules) return;
    std::optional<std::string> rules;
    {
        std::lock_guard lock(hooks_mutex_);
        if (auto it = hooks_.find(session.as_str()); it != hooks_.end() && it->second.rules()) rules = std::string(*it->second.rules());
    }
    async(this,
          [summarize = wb_.services.summarize, dom = s->dom, turn, rules]() -> Result<std::optional<std::string>> {
              auto answer = summarize(std::nullopt, session::hooks::advisor_prompt(dom, turn, rules), "");
              if (!answer) return std::unexpected(answer.error());
              return session::hooks::advisor_note(answer->first);
          },
          [this, session, turn](Result<std::optional<std::string>> r) {
        if (!r) return notify(QStringLiteral("The advisor failed: %1").arg(qs(r.error().to_string())));
        if (!*r) return;
        if (const auto* s = wb_.runtime.get(session.as_str()))
            if (auto rec = session::hooks::record_note(*s->writer, turn, **r); !rec)
                notify(QStringLiteral("Can't record the advisor's note: %1").arg(qs(rec.error().to_string())));
        std::lock_guard lock(hooks_mutex_);
        if (auto it = hooks_.find(session.as_str()); it != hooks_.end()) it->second.advise(std::move(**r));
    });
}

void Sessions::role(const std::string& role) {
    const auto* s = wb_.runtime.active();
    if (!s) return notify(QStringLiteral("Open a session to switch its model role"));
    if (!s->harness) return notify(QStringLiteral("Model roles switch a running session: send a message to resume it first"));
    if (role.empty()) return notify(QStringLiteral("Name a model role: /role <name>"));
    if (s->busy || switching_roles_.contains(s->id.as_str())) return void(pending_roles_.insert_or_assign(s->id.str(), role));
    switch_role(s->id.str(), role);
}

void Sessions::switch_role(const std::string& id, const std::string& role) {
    const auto* s = wb_.runtime.get(id);
    if (!s || !s->harness || !s->dom.root()) return notify(QStringLiteral("Can't switch to model role %1: the session no longer runs").arg(qs(role)));
    switching_roles_.insert(id);
    async(this,
          [models = wb_.services.models, h = s->harness, w = s->writer, root = s->dom.root()->id,
           role]() -> std::expected<session::RoleSelected, std::string> {
              auto files = models->files();
              if (!files) return std::unexpected(files.error().to_string());
              auto roles = model_roles(files->config());
              if (!roles) return std::unexpected(roles.error().msg);
              const auto it = std::ranges::find_if(*roles, [&](const auto& r) { return r.first == role; });
              if (it == roles->end()) {
                  std::string names;
                  for (const auto& r : *roles) names += (names.empty() ? "" : ", ") + r.first;
                  return std::unexpected("omp has no model role " + role + "; its roles: " + names);
              }
              auto selected = session::select_role(send_to(h), *w, root, role, it->second);
              if (!selected) return std::unexpected(selected.error().to_string());
              return std::move(*selected);
          },
          [this, id, role](std::expected<session::RoleSelected, std::string> r) {
              switching_roles_.erase(id);
              if (!r) notify(QStringLiteral("Can't switch the model role: %1").arg(qs(r.error())));
              else {
                  role_notes_.insert_or_assign(id, role);
                  notify(QStringLiteral("Model role %1: %2%3").arg(qs(role), qs(r->model), r->effort_error ? QStringLiteral("; ") + qs(*r->effort_error) : QString()));
              }
              if (auto it = pending_roles_.find(id); it != pending_roles_.end()) {
                  auto next = std::move(it->second);
                  pending_roles_.erase(it);
                  switch_role(id, next);
              }
          });
}

void Sessions::import(const std::filesystem::path& path) {
    const auto harness = harness::native_harness_of(path);
    if (!harness) return notify(QStringLiteral("Can't import: %1 isn't a session file of a known harness").arg(qs(path.string())));
    const auto* h = wb_.runtime.harness(*harness);
    if (!h || !h->row || !h->row->native || !h->row->native->import)
        return notify(QStringLiteral("Can't import: this app can't import %1 sessions").arg(qs(*harness)));
    const auto id = std::format("loa-{}-import", runtime::time::now_ms());
    async(this, [&lib = wb_.runtime.library(), native = *h->row->native, path, id, node = wb_.services.node_key] {
        return lib.import(native, path, id, node);
    }, [this, id](Result<session::Writer> live) {
        if (!live) return notify(QStringLiteral("Can't import: %1").arg(qs(live.error().to_string())));
        wb_.window->close_screen();
        open(id);
    });
}

void Sessions::export_session(bool xml, std::optional<std::filesystem::path> wanted) {
    const auto* s = wb_.runtime.active();
    if (!s) return notify(QStringLiteral("Open a session to export it"));
    const std::string id = s->id.str(), harness(s->harness_id().value_or(""));
    const auto path = wanted.value_or(wb_.services.data / "exports" / (id + (xml ? ".xml" : harness == "opencode" ? ".json" : ".jsonl")));
    std::optional<contracts::NativeOps> native;
    if (!xml) {
        const auto* h = wb_.runtime.harness(harness);
        if (!h || !h->row || !h->row->native || !h->row->native->export_) return notify(QStringLiteral("Can't export: %1 sessions can't be exported").arg(qs(harness)));
        native = *h->row->native;
    }
    async(this, [&lib = wb_.runtime.library(), native, id, path]() -> Result<> {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        return native ? lib.export_(*native, id, path) : lib.export_xml(id, path);
    }, [path](Result<> r) {
        notify(!r ? QStringLiteral("Can't export: %1").arg(qs(r.error().to_string())) : QStringLiteral("Exported to %1").arg(qs(path.string())));
    });
}

// The import and export screen: native sessions found on this machine (rescannable), any session file
// by path, and export of the shown session.
void Sessions::show_transfer() {
    constexpr std::size_t listed = 200;
    auto* page = new QWidget;
    auto* box = column(page, Size::xl, Size::m);
    auto* found_box = new QWidget;
    auto* found_list = new QVBoxLayout(found_box);
    found_list->setContentsMargins(0, 0, 0, 0);
    const auto import_from = [this](const std::filesystem::path& p) { import(p); };
    // The native sessions on this machine fill in once found; the page owns the scan's result.
    const auto scan = [this, found_box, found_list, import_from] {
        while (auto* item = found_list->takeAt(0)) delete item->widget(), delete item;
        found_list->addWidget(label(QStringLiteral("Looking for native sessions\u2026"), "label", "muted"));
        async(found_box, [home = wb_.services.home] { return harness::discover_native(home); },
              [found_list, import_from](std::vector<contracts::NativeSession> found) {
                  delete found_list->takeAt(0)->widget();
                  found_list->addWidget(label(found.empty() ? QStringLiteral("No native sessions found in ~/.omp, ~/.claude or ~/.codex")
                                                            : QStringLiteral("Sessions on this machine (%1)").arg(found.size()),
                                              "label", found.empty() ? "muted" : nullptr));
                  for (std::size_t i = 0; i < found.size() && i < listed; ++i) {
                      const auto& n = found[i];
                      found_list->addWidget(row_button(qs(n.title.value_or(n.path.filename().string())),
                                                       QStringLiteral("%1 · %2 · %3").arg(qs(n.harness), qs(n.project.value_or("")), format_age(n.modified)),
                                                       false, [import_from, p = n.path] { import_from(p); }));
                  }
                  if (found.size() > listed)
                      found_list->addWidget(label(QStringLiteral("%1 older sessions are not listed; import them by path.").arg(found.size() - listed), "label", "muted"));
              });
    };
    box->addWidget(section_header(QStringLiteral("Import and export sessions"),
                                  {button(QStringLiteral("Rescan"), "secondary", scan), button(QStringLiteral("Done"), "secondary", [this] { wb_.window->close_screen(); })}));
    box->addWidget(label(QStringLiteral("An omp, Claude Code or Codex JSONL session, or a file `opencode export <id>` wrote."), "label", "muted"));
    auto* path = new QLineEdit;
    path->setPlaceholderText(QStringLiteral("/path/to/session.jsonl"));
    auto* row = new QHBoxLayout;
    row->addWidget(path, 1);
    auto* go = button(QStringLiteral("Import"), "primary", [path, import_from] { import_from(path->text().trimmed().toStdString()); });
    go->setEnabled(false);
    connect(path, &QLineEdit::textChanged, go, [go](const QString& t) { go->setEnabled(!t.trimmed().isEmpty()); });
    connect(path, &QLineEdit::returnPressed, go, &QPushButton::click);
    row->addWidget(go);
    box->addLayout(row);
    box->addWidget(found_box);
    scan();
    box->addWidget(section_header(QStringLiteral("Export this session")));
    if (const auto* s = wb_.runtime.active()) {
        box->addWidget(label(QStringLiteral("%1 on %2. Leave the path empty to write into the app's exports folder.").arg(qs(s->id.as_str()), qs(s->harness_id().value_or("native"))),
                             "label", "muted"));
        auto* out = new QLineEdit;
        out->setPlaceholderText(QStringLiteral("Export path"));
        box->addWidget(out);
        auto* actions = new QHBoxLayout;
        const auto wanted = [out]() -> std::optional<std::filesystem::path> {
            return out->text().trimmed().isEmpty() ? std::nullopt : std::optional(std::filesystem::path(out->text().trimmed().toStdString()));
        };
        actions->addWidget(button(QStringLiteral("Export %1 file").arg(qs(s->harness_id().value_or("native"))), "secondary", [this, wanted] { export_session(false, wanted()); }));
        actions->addWidget(button(QStringLiteral("Export XML (debug)"), "secondary", [this, wanted] { export_session(true, wanted()); }));
        actions->addStretch(1);
        box->addLayout(actions);
    } else {
        box->addWidget(label(QStringLiteral("Open a session to export it."), "label", "muted"));
    }
    box->addStretch(1);
    wb_.window->show_screen(QStringLiteral("transfer"), scroller(page));
}

void Sessions::register_commands() {
    auto& t = wb_.commands;
    const auto session = [this] { return wb_.runtime.active() != nullptr; };
    const auto add = [&](const char* id, const char* title, const char* slash, const char* help, std::function<bool()> when,
                         std::function<void(const QString&)> run) {
        t.add({QString::fromUtf8(id), QString::fromUtf8(title), QStringLiteral("Session"), {}, QString::fromUtf8(slash), QString::fromUtf8(help),
               std::move(when), std::move(run), {}});
    };
    add("sessions.fork", "Fork session", "fork", "Fork the session into a new one", session, [this](const QString&) { fork_active(); });
    add("sessions.compact", "Compact session", "compact", "Summarize the session and continue with the summary", session,
        [this](const QString& a) { compact(a); });
    add("sessions.import", "Import native session\u2026", "import", "Import a native session", {}, [this](const QString&) { show_transfer(); });
    add("sessions.export", "Export session as native file", "export", "Export the session as a native file", session,
        [this](const QString&) { export_session(false); });
    add("sessions.export-xml", "Export session as XML (debug)", "export-xml", "Export the session as XML for debugging", session,
        [this](const QString&) { export_session(true); });
    add("sessions.delete", "Delete session", "", "", session, [this](const QString&) {
        if (const auto& id = wb_.runtime.active_id()) remove(id->str());
    });
    add("sessions.plan", "Toggle plan mode", "plan", "Plan mode: read only until you approve a plan", session, [this](const QString&) {
        const auto* s = wb_.runtime.active();
        set_mode(s && (plans_.contains(s->id.as_str()) || mode_of(s->dom) == core::SessionMode::Plan) ? core::SessionMode::Normal : core::SessionMode::Plan);
    });
    add("sessions.mode.normal", "", "normal", "Leave plan mode", session, [this](const QString&) { set_mode(core::SessionMode::Normal); });
    add("sessions.role", "", "role", "Switch to one of omp's model roles: /role <name>", session, [this](const QString& r) { role(r.toStdString()); });
}

} // namespace loa::ui
