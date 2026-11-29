#include "session/runtime.hpp"

#include <algorithm>
#include <atomic>
#include <format>

#include "core/async.hpp"
#include "loa/core/schema.hpp"
#include "loa/core/value.hpp"
#include "loa/runtime/util.hpp"

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace loa::ui {
namespace {

// Undelivered patches a session feed may hold before it resubscribes.
constexpr std::size_t FEED_CAPACITY = 4096;
// Feeds are drained once a frame, so a streamed burst is one update.
constexpr std::chrono::milliseconds FRAME{16};

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

std::optional<core::TurnStatus> status_of(const core::Node& n) {
    const auto s = n.str_attr(core::attr::STATUS);
    return s ? core::parse<core::TurnStatus>(*s) : std::nullopt;
}

bool dom_busy(const core::Dom& dom) {
    return std::ranges::any_of(dom_turns(dom), [](const core::Node* turn) {
        const auto s = status_of(*turn);
        return s == core::TurnStatus::Running || s == core::TurnStatus::Waiting;
    });
}

// The event `patch` (applied to `dom`) stands for, besides itself.
std::optional<SessionEvent::Kind> derive(const core::Dom& dom, const core::Patch& patch) {
    using K = SessionEvent::Kind;
    const core::Node* node = dom.get(patch.node);
    if (!node) return std::nullopt;
    const bool insert = std::holds_alternative<core::op::Insert>(patch.op);
    const auto* set = std::get_if<core::op::Set>(&patch.op);
    if (insert && node->kind == core::ElementKind::Turn) return K::TurnStarted;
    if (insert && node->kind == core::ElementKind::Compaction) return K::Compaction;
    if (!(insert || (set && set->name == core::attr::STATUS))) return std::nullopt;
    const auto status = node->str_attr(core::attr::STATUS);
    if (node->kind == core::ElementKind::Decision) {
        const auto d = status ? core::parse<core::DecisionStatus>(*status) : std::nullopt;
        if (d == core::DecisionStatus::Waiting) return K::DecisionWaiting;
        if (d == core::DecisionStatus::Answered) return K::DecisionAnswered;
    } else if (set && node->kind == core::ElementKind::Turn) {
        const auto t = status_of(*node);
        if (t && *t != core::TurnStatus::Running && *t != core::TurnStatus::Waiting) return K::TurnEnded;
    }
    return std::nullopt;
}

std::string new_session_id() {
    static std::atomic<std::uint64_t> counter{0};
#if defined(_WIN32)
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    return std::format("loa-{}-{}-{}", runtime::time::now_ms(), pid, counter++);
}

// Starts (`dom` null) or resumes a session of `row` writing to `writer`.
Result<HarnessPtr> launched(const harness::Harness& row, contracts::SessionConfig config,
                            std::shared_ptr<bus::SessionWriter> writer, std::shared_ptr<const core::Dom> dom) {
    auto engine = dom ? harness::Engine::start(row, std::move(config), contracts::Mode::resume, *writer, *dom)
                      : harness::Engine::start(row, std::move(config), contracts::Mode::start, *writer);
    if (!engine) return std::unexpected(std::move(engine.error()));
    return hold(std::move(*engine), std::move(writer));
}

// The availability of `row` run on `executable` (blocking).
contracts::Availability availability(const harness::Harness& row, std::optional<std::filesystem::path> executable) {
    if (!row.account) return {};
    const auto ops = row.account(std::move(executable));
    return ops.availability ? ops.availability() : contracts::Availability{};
}

} // namespace

std::optional<std::string_view> LiveSession::harness_id() const {
    if (harness) return harness->harness();
    const core::Node* root = dom.root();
    return root ? root->str_attr(core::attr::HARNESS) : std::nullopt;
}

bool LiveSession::has_turns() const { return !dom_turns(dom).empty(); }

SessionRuntime::SessionRuntime(Services& services, QObject* parent) : QObject(parent), services_(services), cwd_(services.workspace) {
    const auto config = services.read_config();
    if (config.active_project && std::filesystem::is_directory(config.active_project->cwd)) {
        project_ = config.active_project->name;
        cwd_ = config.active_project->cwd;
    }
    access_ = config.harness.approval_mode;
    for (const auto& row : harness::catalog()) {
        const auto it = config.harness.executables.find(std::string(row.meta.id));
        add(row, it == config.harness.executables.end() ? std::nullopt : std::optional(it->second));
    }
    if (const auto* h = harness(config.harness.default_); h && h->available) next_ = h->id;
    else pick_next();
    frame_.setInterval(FRAME);
    connect(&frame_, &QTimer::timeout, this, &SessionRuntime::pump);
    probe();
}

SessionRuntime::~SessionRuntime() = default;

// ---- harnesses ----------------------------------------------------------------------------------

void SessionRuntime::add(const harness::Harness& row, std::optional<std::filesystem::path> executable) {
    std::optional<std::filesystem::path> program = executable;
    if (!program) {
        const auto text = row.meta.program;
        if (auto first = text.substr(0, text.find_first_of(" \t")); !first.empty()) program = std::string(first);
    }
    if (row.meta.traits.server_url) program.reset();
    const auto found = program ? runtime::fs::which(*program) : std::nullopt;
    Harness h{std::string(row.meta.id), std::string(row.meta.label), found.has_value(), std::string("checking…"), found,
              executable, std::nullopt, row.meta.traits, row.dialect ? row.dialect().caps : contracts::Caps{},
              std::string(row.meta.program), &row};
    auto it = std::ranges::find(harnesses_, h.id, &Harness::id);
    if (it != harnesses_.end()) *it = std::move(h);
    else harnesses_.push_back(std::move(h));
}

const Harness* SessionRuntime::harness(std::string_view id) const {
    const auto it = std::ranges::find(harnesses_, id, &Harness::id);
    return it == harnesses_.end() ? nullptr : &*it;
}

std::string_view SessionRuntime::roles_harness() const {
    const auto it = std::ranges::find_if(harnesses_, [](const Harness& h) { return h.traits.has_roles; });
    return it == harnesses_.end() ? std::string_view() : std::string_view(it->id);
}

// The first harness with model roles (omp) that can run, else the first that can.
void SessionRuntime::pick_next() {
    auto it = std::ranges::find_if(harnesses_, [](const Harness& h) { return h.available && h.traits.has_roles; });
    if (it == harnesses_.end()) it = std::ranges::find_if(harnesses_, &Harness::available);
    next_ = it == harnesses_.end() ? std::nullopt : std::optional(it->id);
}

void SessionRuntime::probe() {
    for (const auto& h : harnesses_) {
        if (std::ranges::find(probing_, h.id) == probing_.end()) probing_.push_back(h.id);
        async(this, [row = h.row, exe = h.configured] { return availability(*row, exe); },
              [this, id = h.id, configured = h.configured](contracts::Availability a) {
            auto it = std::ranges::find(harnesses_, id, &Harness::id);
            // A probe of an executable replaced meanwhile is stale.
            if (it == harnesses_.end() || it->configured != configured) return;
            std::erase(probing_, id);
            if (a.status != contracts::AvailabilityStatus::Unknown) {
                it->available = a.is_ready();
                it->executable = a.executable;
            }
            it->detail = a.detail;
            it->availability = std::move(a);
            const auto* next = next_ ? harness(*next_) : nullptr;
            if (!active() && !starting_ && !(next && next->available)) {
                const auto config = services_.read_config();
                const auto* dflt = harness(config.harness.default_);
                if (dflt && dflt->available) next_ = dflt->id;
                else pick_next();
            }
            Q_EMIT harnessesChanged();
        });
    }
    Q_EMIT harnessesChanged();
}

void SessionRuntime::switch_harness(const std::string& id) {
    const auto* h = harness(id);
    if (!h || !h->available) return Q_EMIT notice(QStringLiteral("%1 is unavailable").arg(qs(h ? h->label : id)));
    if (starting_) return Q_EMIT notice(QStringLiteral("A session is already starting"));
    next_ = id;
    services_.edit_config("harness settings", [&](settings::Config& c) { c.harness.default_ = id; });
    Q_EMIT harnessesChanged();
    const auto* shown = active();
    if (shown && shown->harness_id() == std::optional<std::string_view>(id)) return;
    // A session that never ran a turn is replaced, not kept beside the new one.
    if (shown && !shown->busy && !shown->has_turns()) close(shown->id, true);
    start();
}

void SessionRuntime::set_executable(const std::string& id, std::optional<std::filesystem::path> executable) {
    if (!services_.edit_config("harness settings", [&](settings::Config& c) {
            if (executable) c.harness.executables.insert_or_assign(id, *executable);
            else c.harness.executables.erase(id);
        }))
        return;
    if (const auto* row = harness::find(id)) add(*row, executable);
    probe();
}

// ---- folder, project, access -----------------------------------------------------------------------

void SessionRuntime::set_cwd(std::filesystem::path cwd) {
    if (cwd == cwd_) return;
    cwd_ = std::move(cwd);
    Q_EMIT cwdChanged();
}

void SessionRuntime::set_project(std::optional<std::string> project) { project_ = std::move(project); }

std::vector<AccessMode> SessionRuntime::access_modes() const {
    std::optional<std::string_view> id;
    if (const auto* s = active()) id = s->harness_id();
    if (!id && next_) id = *next_;
    std::vector<AccessMode> out;
    if (const auto* h = id ? harness(*id) : nullptr)
        for (const auto& mode : ACCESS)
            if (std::ranges::find(h->traits.approval_modes, mode.id) != h->traits.approval_modes.end()) out.push_back(mode);
    return out;
}

void SessionRuntime::set_access(const std::string& id) {
    if (id == access()) return;
    services_.edit_config("settings", [&](settings::Config& c) { c.harness.approval_mode = id; });
    const auto mode = std::ranges::find(ACCESS, id, &AccessMode::id);
    const auto label = qs(mode == ACCESS.end() ? std::string_view(id) : mode->label);
    access_ = id;
    // The access chip shows the new mode now.
    Q_EMIT harnessesChanged();
    const auto* shown = active();
    if (shown && shown->harness && shown->busy) {
        restart_for_access_ = true;
        return Q_EMIT notice(QStringLiteral("%1: applies once this turn ends").arg(label));
    }
    Q_EMIT notice(QStringLiteral("%1: applies from your next message").arg(label));
    if (shown && shown->harness) restart();
}

// The shown session's harness stops; the next send resumes it on the current access mode once the
// old one is down, so two harness processes never run one session.
void SessionRuntime::restart() {
    restart_for_access_ = false;
    if (!active_) return;
    auto& s = open_.at(*active_);
    if (auto h = std::exchange(s.harness, nullptr)) {
        releasing_.insert(s.id.str());
        release(std::move(h), [this, id = s.id] {
            releasing_.erase(id.str());
            auto it = held_.find(id.as_str());
            if (it == held_.end()) return;
            auto prompt = std::move(it->second);
            held_.erase(it);
            if (active_ == id) send(std::move(prompt));
            else give_back(QStringLiteral("The session was left before its harness restarted"), prompt);
        });
    }
}

// ---- sessions -----------------------------------------------------------------------------------

const LiveSession* SessionRuntime::get(std::string_view id) const {
    const auto it = open_.find(id);
    return it == open_.end() ? nullptr : &it->second;
}

const LiveSession* SessionRuntime::active() const { return active_ ? get(active_->as_str()) : nullptr; }

bool SessionRuntime::running(std::string_view id) const {
    const auto* s = get(id);
    return s && s->busy && (s->harness || (starting_ && starting_->as_str() == id));
}

void SessionRuntime::emit_event(SessionEvent::Kind kind, std::optional<SessionId> id, core::NodeId node, PatchPtr patch) {
    Q_EMIT sessionEvent(SessionEvent{kind, std::move(id), node, std::move(patch)});
}

void SessionRuntime::reload(LiveSession& s, core::Dom dom) {
    s.dom = std::move(dom);
    s.busy = dom_busy(s.dom);
    s.summary = contracts::SessionSummary::from_dom(s.dom, false);
}

Result<LiveSession*> SessionRuntime::load(std::string_view id) {
    if (auto it = open_.find(id); it != open_.end()) return &it->second;
    auto writer = services_.library->open(id);
    if (!writer) return fail(Errc::io, std::format("Can't open session {}: {}", id, writer.error().to_string()));
    LiveSession s{SessionId(id), std::move(*writer), {}, {}, {}, false, {}};
    auto [dom, sub] = s.writer->subscribe(bus::Policy::coalescing(FEED_CAPACITY));
    s.feed.emplace(std::move(sub));
    reload(s, std::move(dom));
    auto& placed = open_.insert_or_assign(SessionId(id), std::move(s)).first->second;
    frame_.start();
    return &placed;
}

Result<> SessionRuntime::open(const SessionId& id) {
    if (active_ == id) return {};
    auto loaded = load(id.as_str());
    if (!loaded) return std::unexpected(loaded.error());
    active_ = id;
    emit_event(SessionEvent::Kind::Activated, id);
    return {};
}

void SessionRuntime::show_none() {
    if (!active_) return;
    active_.reset();
    emit_event(SessionEvent::Kind::Activated, std::nullopt);
}

void SessionRuntime::give_back(const QString& why, const std::optional<contracts::Prompt>& prompt) {
    Q_EMIT notice(why);
    if (prompt) Q_EMIT promptReturned(qs(prompt->text));
}

contracts::SessionConfig SessionRuntime::base_config(const SessionId& id, std::string_view harness_id, const core::Dom* dom) const {
    const core::Node* root = dom ? dom->root() : nullptr;
    const auto attr = [&](std::string_view name) { return root ? root->str_attr(name) : std::nullopt; };
    contracts::SessionConfig config;
    config.session_id = id.str();
    config.node = services_.node_key;
    const auto cwd = attr(core::attr::CWD);
    config.cwd = cwd ? std::filesystem::path(*cwd) : cwd_;
    const auto project = attr(core::attr::PROJECT);
    config.project = project ? std::optional(std::string(*project)) : project_;
    const auto mode = attr(core::attr::MODE);
    config.mode = mode ? core::parse<core::SessionMode>(*mode).value_or(core::SessionMode::Normal) : core::SessionMode::Normal;
    if (const auto* h = harness(harness_id)) config.executable = h->executable;
    config.approval_mode = access_;
    return config;
}

void SessionRuntime::start(std::optional<contracts::Prompt> prompt) {
    if (starting_) return give_back(QStringLiteral("A session is already starting"), prompt);
    if (!next_) return give_back(QStringLiteral("No harness is available on this machine"), prompt);
    const auto* h = harness(*next_);
    if (!h || !h->available) return give_back(QStringLiteral("%1 is unavailable").arg(qs(*next_)), prompt);
    const auto id = SessionId(new_session_id());
    auto writer = services_.library->create(id.as_str());
    if (!writer) return give_back(QStringLiteral("Can't create session %1: %2").arg(qs(id.as_str()), qs(writer.error().to_string())), prompt);
    LiveSession s{id, std::move(*writer), {}, {}, {}, false, {}};
    auto [dom, sub] = s.writer->subscribe(bus::Policy::coalescing(FEED_CAPACITY));
    s.feed.emplace(std::move(sub));
    reload(s, std::move(dom));
    open_.insert_or_assign(id, std::move(s));
    frame_.start();
    launch(id, h->id, false, std::move(prompt), [row = h->row, writer = open_.at(id).writer](contracts::SessionConfig c) {
        return launched(*row, std::move(c), writer, nullptr);
    });
}

// Resumes the shown session on a fresh harness, sending `prompt` once it runs.
void SessionRuntime::send(contracts::Prompt prompt) {
    if (!active_) return start(std::move(prompt));
    auto& s = open_.at(*active_);
    if (s.harness) {
        for (const auto& hook : before_send) hook(s.id, prompt);
        set_busy(s, true);
        command(s.id, "Send", std::move(prompt));
        return;
    }
    if (starting_) return give_back(QStringLiteral("A session is already starting"), prompt);
    if (releasing_.contains(s.id.as_str())) {
        // The old harness is still stopping: the prompt goes out once it is down.
        if (held_.contains(s.id.as_str())) return give_back(QStringLiteral("The session is restarting; send again in a moment"), prompt);
        held_.insert_or_assign(s.id.str(), std::move(prompt));
        return;
    }
    const auto id = s.harness_id();
    const auto* h = id ? harness(*id) : nullptr;
    if (!h || !h->available) {
        Q_EMIT notice(QStringLiteral("This session's harness isn't available here; continuing in a new session"));
        return continue_in_new_session(std::move(prompt));
    }
    auto dom = std::make_shared<const core::Dom>(s.dom);
    next_ = h->id;
    launch(s.id, h->id, true, std::move(prompt), [row = h->row, dom, writer = s.writer](contracts::SessionConfig c) {
        return launched(*row, std::move(c), writer, dom);
    });
}

void SessionRuntime::spawn(Spawn sp) {
    if (starting_) return Q_EMIT notice(QStringLiteral("A session is already starting"));
    launch(sp.id, sp.harness, false, std::move(sp.prompt), std::move(sp.start));
}

void SessionRuntime::launch(SessionId id, std::string harness_id, bool resume, std::optional<contracts::Prompt> prompt, Starter start) {
    starting_ = id;
    const auto* s = get(id.as_str());
    auto config = base_config(id, harness_id, s ? &s->dom : nullptr);
    contracts::Caps caps{};
    if (const auto* h = harness(harness_id)) caps = h->caps;
    const Target target{harness_id, &caps, resume};
    for (const auto& c : contribute) c(config, target);
    emit_event(SessionEvent::Kind::Busy, id);
    async(this, [start = std::move(start), config = std::move(config)]() mutable { return start(std::move(config)); },
          [this, id, resume, prompt = std::move(prompt)](Result<HarnessPtr> r) mutable { started(id, std::move(r), resume, std::move(prompt)); });
}

void SessionRuntime::started(const SessionId& id, Result<HarnessPtr> h, bool resume, std::optional<contracts::Prompt> prompt) {
    if (starting_ == id) starting_.reset();
    auto it = open_.find(id.as_str());
    if (it == open_.end() && h && !resume) {
        // A spawn wrote its own journal: load it now.
        if (auto loaded = load(id.as_str()); loaded) it = open_.find(id.as_str());
    }
    if (it == open_.end()) {
        // Closed or discarded while starting.
        if (h) release(std::move(*h));
        return emit_event(SessionEvent::Kind::Busy, id);
    }
    if (h) {
        attach(it->second, std::move(*h));
        active_ = id;
        emit_event(SessionEvent::Kind::Activated, id);
        emit_event(SessionEvent::Kind::Started, id);
        if (prompt) send(std::move(*prompt));
        return;
    }
    if (!resume) {
        // Nothing ran: drop the journal it was given.
        open_.erase(it);
        (void)services_.library->remove(id.as_str());
        if (active_ == id) active_.reset(), emit_event(SessionEvent::Kind::Activated, std::nullopt);
        emit_event(SessionEvent::Kind::Closed, id);
        return give_back(qs(h.error().msg), prompt);
    }
    emit_event(SessionEvent::Kind::Busy, id);
    if (h.error().code == Errc::unsupported) {
        Q_EMIT notice(QStringLiteral("Can't resume this session (%1); continuing in a new session").arg(qs(h.error().msg)));
        if (prompt) continue_in_new_session(std::move(*prompt));
    } else if (h.error().code == Errc::not_found) {
        // The harness no longer has the session's own file.
        Q_EMIT notice(QStringLiteral("This session's harness history is gone; continuing in a new session"));
        if (prompt) continue_in_new_session(std::move(*prompt));
    } else {
        give_back(qs(h.error().msg), prompt);
    }
}

void SessionRuntime::continue_in_new_session(contracts::Prompt prompt) {
    if (const auto* s = active())
        if (auto folder = session_cwd(s->dom); folder && std::filesystem::is_directory(*folder)) set_cwd(*folder);
    show_none();
    start(std::move(prompt));
}

void SessionRuntime::attach(LiveSession& s, HarnessPtr h) {
    s.harness = std::move(h);
    reload(s, s.writer->with_dom([](const core::Dom& dom) { return dom; }));
    emit_event(SessionEvent::Kind::Loaded, s.id);
}

void SessionRuntime::interrupt() {
    const auto* s = active();
    if (!s || !s->busy || !s->harness) return;
    command(s->id, "Interrupt", contracts::Interrupt{});
}

void SessionRuntime::call(const SessionId& id, const char* what, std::function<Result<>(harness::Engine&)> fn,
                          std::function<void(bool)> done) {
    const auto* s = get(id.as_str());
    if (!s || !s->harness) {
        if (done) done(false);
        return Q_EMIT notice(QStringLiteral("%1: no harness runs this session").arg(QLatin1String(what)));
    }
    async(this, [h = s->harness, fn = std::move(fn)] { return fn(*h); }, [this, id, what, done](Result<> r) {
        if (done) done(r.has_value());
        if (r) return;
        Q_EMIT notice(QStringLiteral("%1 failed: %2").arg(QLatin1String(what), qs(r.error().msg)));
        // A failed send ends the turn it was for.
        auto it = open_.find(id.as_str());
        if (it != open_.end() && it->second.busy && std::string_view(what) == "Send") set_busy(it->second, false);
    });
}

void SessionRuntime::command(const SessionId& id, const char* what, contracts::Command cmd, std::function<void(bool)> done) {
    call(id, what, [cmd = std::move(cmd)](harness::Engine& h) { return h.send(cmd); }, std::move(done));
}

// Stops `h` off the GUI thread; the engine (and the writer it holds) goes with the last reference.
void SessionRuntime::release(HarnessPtr h, std::function<void()> done) {
    async(this, [h = std::move(h)]() mutable {
        h->shutdown();
        h.reset();
    }, [done = std::move(done)] {
        if (done) done();
    });
}

void SessionRuntime::close(const SessionId& id, bool remove, std::function<void(const Result<>&)> removed) {
    auto it = open_.find(id.as_str());
    const bool was_active = active_ == id;
    if (starting_ == id) starting_.reset();
    std::optional<LiveSession> s;
    if (it != open_.end()) s.emplace(std::move(it->second)), open_.erase(it);
    if (auto held = held_.find(id.as_str()); held != held_.end()) held_.erase(held);
    if (!remove) (void)services_.library->close(id.as_str());
    if (was_active) active_.reset(), emit_event(SessionEvent::Kind::Activated, std::nullopt);
    if (s) emit_event(SessionEvent::Kind::Closed, id);
    HarnessPtr harness = s ? std::exchange(s->harness, nullptr) : nullptr;
    s.reset(); // drops this copy of the writer and its feed
    if (!remove) {
        if (harness) release(std::move(harness));
        return;
    }
    // The journal is deleted once the harness, and the writer it holds, are gone.
    auto drop = [this, id, removed = std::move(removed)] {
        auto r = services_.library->remove(id.as_str());
        if (!r) Q_EMIT notice(QStringLiteral("Can't delete session %1: %2").arg(qs(id.as_str()), qs(r.error().to_string())));
        if (removed) removed(r);
    };
    if (harness) release(std::move(harness), std::move(drop));
    else drop();
}

void SessionRuntime::shutdown() {
    frame_.stop();
    for (auto& [id, s] : open_)
        if (s.harness) release(std::exchange(s.harness, nullptr));
}

std::vector<std::string> SessionRuntime::delete_empty(const std::vector<std::string>& empty) const {
    std::vector<std::string> problems;
    for (const auto& id : empty)
        if (!get(id))
            if (auto removed = services_.library->remove(id); !removed)
                problems.push_back(std::format("Can't delete empty session {}: {}", id, removed.error().to_string()));
    return problems;
}

// ---- feeds --------------------------------------------------------------------------------------

void SessionRuntime::pump() {
    std::vector<SessionId> ids;
    for (const auto& [id, s] : open_) ids.push_back(id);
    for (const auto& id : ids)
        if (auto it = open_.find(id.as_str()); it != open_.end()) feed(it->second);
}

void SessionRuntime::set_busy(LiveSession& s, bool busy) {
    if (s.busy == busy) return;
    s.busy = busy;
    if (!busy && restart_for_access_ && active_ == s.id) restart();
    emit_event(SessionEvent::Kind::Busy, s.id);
}

// Applies what session `s`'s writer published since the last frame.
void SessionRuntime::feed(LiveSession& s) {
    if (!s.feed) return;
    const SessionId id = s.id;
    for (int guard = 0; guard < 4096; ++guard) {
        auto event = s.feed->try_recv();
        if (!event) {
            if (s.feed->ended()) s.feed.reset();
            return;
        }
        if (std::holds_alternative<bus::event::Lagged>(*event)) {
            // Fell behind: resubscribe from the writer's DOM.
            auto [dom, sub] = s.writer->subscribe(bus::Policy::coalescing(FEED_CAPACITY));
            s.feed.emplace(std::move(sub));
            const bool was = s.busy;
            reload(s, std::move(dom));
            emit_event(SessionEvent::Kind::Loaded, id);
            if (was != s.busy) s.busy = was, set_busy(s, !was);
            continue;
        }
        PatchPtr patch;
        if (auto* p = std::get_if<bus::event::Patch>(&*event)) patch = p->patch;
        else if (auto* a = std::get_if<bus::Appends>(&*event))
            patch = std::make_shared<core::Patch>(core::Patch{a->first_seq, a->node, a->ts, core::op::Append{a->text}});
        if (!patch || patch->seq <= s.dom.seq()) continue;
        if (auto applied = bus::apply_to(std::move(*event), s.dom); !applied || !*applied) {
            reload(s, s.writer->with_dom([](const core::Dom& dom) { return dom; }));
            emit_event(SessionEvent::Kind::Loaded, id);
            continue;
        }
        const bool summary = s.summary ? s.summary->apply(s.dom, *patch)
                                       : (s.summary = contracts::SessionSummary::from_dom(s.dom, false)).has_value();
        const auto derived = derive(s.dom, *patch);
        emit_event(SessionEvent::Kind::Patch, id, patch->node, patch);
        if (summary) emit_event(SessionEvent::Kind::Summary, id);
        if (derived) emit_event(*derived, id, patch->node, patch);
        if (open_.find(id.as_str()) == open_.end()) return; // closed by a listener
        if (!std::holds_alternative<core::op::Append>(patch->op)) set_busy(s, dom_busy(s.dom));
    }
}

// ---- free functions -----------------------------------------------------------------------------

std::vector<const core::Node*> dom_turns(const core::Dom& dom) {
    const core::Node* root = dom.root();
    return root ? dom.children_of_kind(root->id, core::ElementKind::Turn) : std::vector<const core::Node*>{};
}

std::optional<std::filesystem::path> session_cwd(const core::Dom& dom) {
    const core::Node* root = dom.root();
    const auto cwd = root ? root->str_attr(core::attr::CWD) : std::nullopt;
    return cwd ? std::optional(std::filesystem::path(*cwd)) : std::nullopt;
}

std::optional<std::string_view> turn_status(const core::Dom& dom) {
    const auto turns = dom_turns(dom);
    const auto status = turns.empty() ? std::nullopt : status_of(*turns.back());
    if (!status) return std::nullopt;
    switch (*status) {
    case core::TurnStatus::Running: return "Running";
    case core::TurnStatus::Waiting: return "Waiting";
    case core::TurnStatus::Cancelled: return "Interrupted";
    case core::TurnStatus::Error: return "Error";
    case core::TurnStatus::Done: return std::nullopt;
    }
    return std::nullopt;
}

Recents load_recents(const session::Library& library) {
    Recents out;
    auto listings = library.list();
    if (!listings) {
        out.problems.push_back(std::format("Can't list sessions: {}", listings.error().to_string()));
        return out;
    }
    for (const auto& meta : *listings) {
        if (!meta.error.empty()) {
            out.problems.push_back(std::format("Session {} can't be read: {}", meta.id, meta.error));
            continue;
        }
        auto dom = library.load(meta.id);
        if (!dom) {
            out.problems.push_back(std::format("Session {} can't be read: {}", meta.id, dom.error().to_string()));
            continue;
        }
        auto summary = contracts::SessionSummary::from_dom(*dom, false);
        const core::Node* root = dom->root();
        const bool keeps = !dom_turns(*dom).empty() || (root && root->attr(core::attr::PARENT_SESSION));
        if (summary && keeps) out.summaries.push_back(std::move(*summary));
        else out.empty.push_back(meta.id);
    }
    std::ranges::stable_sort(out.summaries, std::greater<>{}, &contracts::SessionSummary::updated);
    return out;
}

HarnessPtr hold(std::unique_ptr<harness::Engine> engine, std::shared_ptr<bus::SessionWriter> writer) {
    return HarnessPtr(engine.release(), [writer = std::move(writer)](harness::Engine* e) { delete e; });
}

} // namespace loa::ui
