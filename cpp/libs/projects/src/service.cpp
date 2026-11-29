#include "loa/projects/service.hpp"

#include <algorithm>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <asio/use_awaitable.hpp>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <set>

#include "loa/bus/writer.hpp"
#include "loa/core/sink.hpp"
#include "loa/runtime/async_util.hpp"
#include "loa/runtime/log.hpp"

namespace loa::projects {

namespace attr = core::attr;
namespace fs = std::filesystem;
using DomPtr = std::shared_ptr<const core::Dom>;
using settings::ProjectSettings;

Decision decide(const core::Dom& dom) {
    const auto* root = dom.root();
    if (!root) return Decision::Empty;
    if (is_excluded(dom)) return Decision::Excluded;
    if (dom.children_of_kind(root->id, core::ElementKind::Turn).empty()) return Decision::Empty;
    return digest_state(dom) == settings::DigestState::Fresh ? Decision::UpToDate : Decision::Rebuild;
}

// ---- rebuilds

void Outcomes::push(RebuildOutcome outcome) {
    {
        std::scoped_lock lock(mutex_);
        queue_.push_back(std::move(outcome));
    }
    ready_.notify_all();
}

void Outcomes::finish() {
    {
        std::scoped_lock lock(mutex_);
        finished_ = true;
    }
    ready_.notify_all();
}

std::optional<RebuildOutcome> Outcomes::recv(std::chrono::milliseconds timeout) {
    std::unique_lock lock(mutex_);
    ready_.wait_for(lock, timeout, [&] { return !queue_.empty() || finished_; });
    lock.unlock();
    return try_recv();
}

std::optional<RebuildOutcome> Outcomes::try_recv() {
    std::scoped_lock lock(mutex_);
    if (queue_.empty()) return std::nullopt;
    auto out = std::move(queue_.front());
    queue_.pop_front();
    return out;
}

namespace {

using Clock = std::chrono::steady_clock;

// What the driver coroutine and its senders share.
struct Shared : std::enable_shared_from_this<Shared> {
    Shared(asio::io_context& context, Clock::duration debounce) : strand(asio::make_strand(context)), timer(strand), due(debounce) {}

    asio::strand<asio::io_context::executor_type> strand;
    // Touched only on the strand.
    asio::steady_timer timer;
    std::mutex mutex;
    runtime::KeyedDebouncer<std::string> due;
    bool open = true;
    bool stopped = false;

    // Wakes the driver to look at `due` and `open` again.
    void wake() {
        asio::post(strand, [self = shared_from_this()] { self->timer.cancel(); });
    }
};

struct Driver {
    RebuildDriver config;
    std::shared_ptr<Shared> shared;
    std::shared_ptr<Outcomes> out;

    asio::awaitable<RebuildOutcome> handle(std::string session) const {
        auto loaded = config.source->load(session);
        if (loaded && !*loaded) loaded = std::unexpected(Error::session_not_found(session));
        if (!loaded) co_return rebuild_outcome::Failed{session, loaded.error().to_string()};
        const auto dom = *loaded;
        if (auto decision = decide(*dom); decision != Decision::Rebuild) co_return rebuild_outcome::Skipped{session, decision};
        auto rebuilt = co_await rebuild(session, *dom);
        if (rebuilt) co_return rebuild_outcome::Rebuilt{session, *rebuilt};
        auto error = rebuilt.error().to_string();
        if (auto draft = mark_stale_draft(*dom))
            if (auto r = config.writer->commit(session, std::move(*draft)); !r)
                error += "; flagging the old digest stale failed: " + r.error().to_string();
        runtime::log::warn("loa_projects", "digest rebuild failed: session=" + session + " error=" + error);
        co_return rebuild_outcome::Failed{session, std::move(error)};
    }

    asio::awaitable<Result<std::uint64_t>> rebuild(const std::string& session, const core::Dom& dom) const {
        std::optional<std::string> model;
        if (auto project = session_project(dom); config.settings && project) {
            auto settings = config.settings->load(*project);
            if (!settings) co_return std::unexpected(settings.error());
            model = settings->digest_model;
        }
        auto built = co_await config.digester.digest(dom, std::move(model));
        if (!built) co_return std::unexpected(built.error());
        for (auto& draft : write_drafts(dom, built->content, built->source_seq, built->model, core::now_ms()))
            if (auto r = config.writer->commit(session, std::move(draft)); !r) co_return std::unexpected(r.error());
        co_return built->source_seq;
    }

    asio::awaitable<void> run() const {
        for (;;) {
            std::optional<Clock::time_point> wake;
            {
                std::scoped_lock lock(shared->mutex);
                if (!shared->open && shared->due.empty()) break;
                // Once the last sender is gone, pending sessions run right away.
                wake = shared->open ? shared->due.next() : std::optional(Clock::now());
            }
            shared->timer.expires_at(wake.value_or(Clock::time_point::max()));
            std::error_code ec;
            co_await shared->timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            std::vector<std::string> ready;
            {
                std::scoped_lock lock(shared->mutex);
                ready = shared->due.take_due(Clock::now(), !shared->open);
            }
            for (auto& session : ready) out->push(co_await handle(std::move(session)));
        }
        {
            std::scoped_lock lock(shared->mutex);
            shared->stopped = true;
        }
        out->finish();
    }
};

} // namespace

// Dropping the last sender closes the queue.
struct RebuildSender::Handle {
    std::shared_ptr<Shared> shared;

    ~Handle() {
        {
            std::scoped_lock lock(shared->mutex);
            shared->open = false;
        }
        shared->wake();
    }
};

bool RebuildSender::send(std::string session) const {
    {
        std::scoped_lock lock(handle_->shared->mutex);
        if (handle_->shared->stopped) return false;
        handle_->shared->due.touch(std::move(session));
    }
    handle_->shared->wake();
    return true;
}

std::pair<RebuildSender, std::shared_ptr<Outcomes>> RebuildDriver::spawn(asio::io_context& context) && {
    auto shared = std::make_shared<Shared>(context, debounce);
    auto out = std::make_shared<Outcomes>();
    auto driver = std::make_shared<Driver>(Driver{std::move(*this), shared, out});
    asio::co_spawn(shared->strand, [driver]() -> asio::awaitable<void> { co_await driver->run(); }, asio::detached);
    return {RebuildSender(std::shared_ptr<RebuildSender::Handle>(new RebuildSender::Handle{shared})), out};
}

// ---- live and stored sessions

namespace {

Error port(const bus::JournalError& e) { return Error::port(bus::to_string(e)); }

bool missing(const bus::JournalError& e) {
    return std::holds_alternative<bus::journal_error::NotFound>(e) || std::holds_alternative<bus::journal_error::InvalidSessionId>(e);
}

} // namespace

struct LiveSessions::Inner {
    std::shared_ptr<bus::Bus> bus;
    bus::Store store;
    // Stored sessions by id with the journal sequence they were loaded at.
    mutable std::mutex mutex;
    mutable std::map<std::string, std::pair<std::uint64_t, DomPtr>, std::less<>> cache;

    DomPtr live(std::string_view session) const {
        auto writer = bus->get(session);
        if (!writer) return nullptr;
        return writer->with_dom([](const core::Dom& dom) { return std::make_shared<const core::Dom>(dom); });
    }

    DomPtr cached(std::string_view session, std::uint64_t seq) const {
        std::scoped_lock lock(mutex);
        auto it = cache.find(session);
        return it != cache.end() && it->second.first == seq ? it->second.second : nullptr;
    }

    void remember(std::string_view session, std::uint64_t seq, DomPtr dom) const {
        std::scoped_lock lock(mutex);
        cache.insert_or_assign(std::string(session), std::pair{seq, std::move(dom)});
    }

    // A session that went live while its journal was read is served live.
    Result<DomPtr> live_or(std::string_view session, const bus::JournalError& error) const {
        if (auto dom = live(session)) return dom;
        return std::unexpected(port(error));
    }

    Result<DomPtr> load(std::string_view session) const {
        if (auto dom = live(session)) return dom;
        auto info = store.inspect(session);
        if (!info && missing(info.error())) return DomPtr{};
        if (!info) return live_or(session, info.error());
        if (auto dom = cached(session, info->last_seq)) return dom;
        auto read = store.read(session);
        if (!read) return live_or(session, read.error());
        auto dom = std::make_shared<const core::Dom>(std::move(*read));
        remember(session, dom->seq(), dom);
        return dom;
    }

    Result<std::vector<std::pair<SessionInfo, DomPtr>>> all() const {
        std::vector<std::string> ids;
        for (const auto& id : bus->ids()) ids.push_back(id.str());
        auto listings = store.list();
        if (!listings) return std::unexpected(port(listings.error()));
        for (const auto& listing : *listings) {
            if (const auto* info = std::get_if<bus::SessionInfo>(&listing)) {
                if (std::ranges::find(ids, info->id) == ids.end()) ids.push_back(info->id);
            } else {
                const auto& bad = std::get<bus::listing::Unreadable>(listing);
                runtime::log::warn("loa_projects",
                                   "skipping an unreadable session journal: session=" + bad.id + " error=" + bus::to_string(bad.error));
            }
        }
        std::vector<std::pair<SessionInfo, DomPtr>> out;
        for (const auto& id : ids) {
            auto dom = load(id);
            if (!dom)
                runtime::log::warn("loa_projects", "skipping a session that can't be read: session=" + id + " error=" + dom.error().to_string());
            else if (*dom)
                if (auto info = SessionInfo::from_dom(**dom)) out.emplace_back(std::move(*info), std::move(*dom));
        }
        return out;
    }

    Result<core::Patch> commit(std::string_view session, core::Draft draft) const {
        if (auto writer = bus->get(session)) {
            auto patch = writer->commit_at(std::move(draft), core::now_ms());
            if (!patch) return std::unexpected(Error::commit(core::to_string(patch.error())));
            return std::move(*patch);
        }
        auto opened = store.open(session);
        if (!opened && missing(opened.error())) return std::unexpected(Error::session_not_found(std::string(session)));
        if (!opened) return std::unexpected(port(opened.error()));
        auto& journal = opened->first;
        auto loaded = journal.load();
        if (!loaded) return std::unexpected(port(loaded.error()));
        auto dom = std::move(*loaded);
        auto patch = dom.commit(std::move(draft), core::now_ms());
        if (!patch) return std::unexpected(Error::commit(core::to_string(core::CommitError{core::commit_error::Apply{patch.error()}})));
        if (auto r = journal.append_applied(*patch, dom); !r) return std::unexpected(port(r.error()));
        if (auto r = journal.sync(); !r) return std::unexpected(port(r.error()));
        const auto seq = journal.last_seq();
        { auto release = std::move(opened->first); } // closes the journal and its lock before caching
        remember(session, seq, std::make_shared<const core::Dom>(std::move(dom)));
        return std::move(*patch);
    }
};

LiveSessions::LiveSessions(std::shared_ptr<bus::Bus> bus, bus::Store store)
    : inner_(std::make_shared<Inner>(std::move(bus), std::move(store))) {}

Result<std::vector<std::pair<SessionInfo, DomPtr>>> LiveSessions::all() const { return inner_->all(); }

Result<std::map<std::string, std::string>> LiveSessions::native_sessions(std::string_view harness) const {
    const auto native_id = [&](const core::Dom& dom) -> std::optional<std::string> {
        const auto* root = dom.root();
        if (!root || root->str_attr(attr::HARNESS) != harness) return std::nullopt;
        auto id = root->str_attr(attr::NATIVE_ID);
        return id ? std::optional<std::string>(std::string(*id)) : std::nullopt;
    };
    auto listings = inner_->store.list();
    if (!listings) return std::unexpected(port(listings.error()));
    std::map<std::string, std::string> imported;
    for (const auto& listing : *listings) {
        const auto* info = std::get_if<bus::SessionInfo>(&listing);
        if (!info) continue;
        std::optional<std::string> native;
        if (auto writer = inner_->bus->get(info->id)) native = writer->with_dom(native_id);
        else if (auto dom = inner_->cached(info->id, info->last_seq)) native = native_id(*dom);
        else if (auto read = inner_->store.read(info->id)) native = native_id(*read);
        if (native) imported.try_emplace(std::move(*native), info->id);
    }
    return imported;
}

Result<std::vector<SessionInfo>> LiveSessions::list(std::string_view project) const {
    auto all = inner_->all();
    if (!all) return std::unexpected(all.error());
    std::vector<SessionInfo> out;
    for (auto& [info, _] : *all)
        if (info.project == project) out.push_back(std::move(info));
    return out;
}

Result<DomPtr> LiveSessions::load(std::string_view session) const { return inner_->load(session); }

Result<core::Patch> LiveSessions::commit(std::string_view session, core::Draft draft) const {
    return inner_->commit(session, std::move(draft));
}

// ---- the service

namespace {

// Updates (or with `dirs` none, removes) the `.omgui` links in `folder` when it exists. A failure is logged:
// the listing matters more.
void update_links(std::string_view project, const fs::path& folder, const std::set<fs::path>* dirs) {
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) return;
    auto r = dirs ? links::sync(folder, *dirs) : links::remove(folder);
    if (!r)
        runtime::log::warn("loa_projects", std::string(dirs ? "can't update" : "can't remove") + " the .omgui links: project=" +
                                               std::string(project) + " folder=" + folder.string() + " error=" + r.error().to_string());
}

std::optional<std::string_view> blank_to_none(std::optional<std::string_view> name) {
    if (!name || text::trim(*name).empty()) return std::nullopt;
    return text::trim(*name);
}

} // namespace

Result<fs::path> isolated(fs::path folder) {
    const auto temp = fs::temp_directory_path();
    std::error_code ea, eb;
    const auto a = fs::canonical(folder, ea), b = fs::canonical(temp, eb);
    if (folder != temp && (ea || eb || a != b)) return folder;
    std::string templ = (folder / ".tmpXXXXXX").string();
    if (!::mkdtemp(templ.data()))
        return std::unexpected(Error::io(std::string(std::strerror(errno)) + " (os error " + std::to_string(errno) + ")"));
    return fs::path(templ);
}

std::pair<ProjectService, std::shared_ptr<Outcomes>> ProjectService::start(
    LiveSessions sessions, std::shared_ptr<const FileSettingsStore> settings, std::shared_ptr<const Access> access,
    std::shared_ptr<const Summarizers> summarizers, ServiceConfig config, asio::io_context& context) {
    auto source = std::make_shared<LiveSessions>(sessions);
    RebuildDriver driver{source, source, Digester(std::move(summarizers), config.limits), config.debounce, settings};
    auto [rebuild, outcomes] = std::move(driver).spawn(context);
    return {ProjectService(std::move(sessions), std::move(settings), std::move(access), std::move(rebuild), config.context_budget),
            std::move(outcomes)};
}

Result<std::vector<ProjectSummary>> ProjectService::projects() const {
    std::map<std::string, std::string> folders;
    // Each project with the activity of the session its `cwd` came from.
    std::map<std::string, std::pair<ProjectSummary, std::int64_t>> projects;
    auto names = settings_->names();
    if (!names) return std::unexpected(names.error());
    for (const auto& name : *names) {
        auto settings = settings_->load(name);
        if (!settings) return std::unexpected(settings.error());
        if (settings->folder) folders.insert_or_assign(name, settings->folder->string());
        projects.insert_or_assign(name, std::pair{ProjectSummary{name, std::nullopt, 0, 0}, INT64_MIN});
    }
    std::map<std::string, std::set<fs::path>> dirs;
    auto all = sessions_.all();
    if (!all) return std::unexpected(all.error());
    for (const auto& [info, dom] : *all) {
        const auto active = last_active(*dom);
        std::optional<std::string> cwd;
        if (auto c = dom->root() ? dom->root()->str_attr(attr::CWD) : std::nullopt) cwd = std::string(*c);
        if (cwd) dirs[info.project].insert(fs::path(*cwd));
        auto it = projects.try_emplace(info.project, ProjectSummary{info.project, std::nullopt, 0, active}, INT64_MIN).first;
        auto& [summary, cwd_at] = it->second;
        summary.sessions += 1;
        summary.last_active = std::max(summary.last_active, active);
        if (cwd && active >= cwd_at) {
            summary.cwd = std::move(cwd);
            cwd_at = active;
        }
    }
    for (const auto& [name, folder] : folders) update_links(name, fs::path(folder), &dirs[name]);
    std::vector<ProjectSummary> out;
    for (auto& [name, entry] : projects) {
        if (auto f = folders.find(name); f != folders.end()) entry.first.cwd = f->second;
        out.push_back(std::move(entry.first));
    }
    std::ranges::stable_sort(out, [](const ProjectSummary& a, const ProjectSummary& b) {
        return a.last_active != b.last_active ? a.last_active > b.last_active : a.name < b.name;
    });
    return out;
}

Result<std::optional<fs::path>> ProjectService::create(std::string_view raw_name, const ProjectSettings& settings) const {
    const auto name = text::trim(raw_name);
    if (name.empty()) return std::unexpected(Error::empty_name());
    auto names = settings_->names();
    if (!names) return std::unexpected(names.error());
    if (std::ranges::find(*names, name) != names->end()) return std::unexpected(Error::project_exists(std::string(name)));
    auto stored = settings;
    if (stored.folder) {
        auto folder = isolated(*stored.folder);
        if (!folder) return std::unexpected(folder.error());
        stored.folder = std::move(*folder);
    }
    if (auto r = settings_->save(name, stored); !r) return std::unexpected(r.error());
    return stored.folder;
}

Result<fs::path> ProjectService::set_folder(std::string_view project, fs::path folder) const {
    auto settings = settings_->load(project);
    if (!settings) return std::unexpected(settings.error());
    if (settings->folder == folder) return folder;
    auto isolated_folder = isolated(std::move(folder));
    if (!isolated_folder) return std::unexpected(isolated_folder.error());
    auto old = std::exchange(settings->folder, *isolated_folder);
    if (auto r = settings_->save(project, *settings); !r) return std::unexpected(r.error());
    if (old) update_links(project, *old, nullptr);
    return *isolated_folder;
}

Result<std::size_t> ProjectService::remove(std::string_view project) const {
    auto settings = settings_->load(project);
    if (!settings) return std::unexpected(settings.error());
    std::size_t moved = 0;
    auto all = sessions_.all();
    if (!all) return std::unexpected(all.error());
    for (const auto& [info, dom] : *all) {
        if (info.project != project || !dom->root()) continue;
        if (auto r = sessions_.commit(info.id, core::Draft::clear(dom->root()->id, std::string(attr::PROJECT))); !r)
            return std::unexpected(r.error());
        ++moved;
    }
    if (auto r = settings_->remove(project); !r) return std::unexpected(r.error());
    if (settings->folder) update_links(project, *settings->folder, nullptr);
    return moved;
}

Result<> ProjectService::move_session(std::string_view session, std::optional<std::string_view> raw_project) const {
    const auto project = blank_to_none(raw_project);
    auto dom = sessions_.load(session);
    if (!dom) return std::unexpected(dom.error());
    if (!*dom || !(*dom)->root()) return std::unexpected(Error::session_not_found(std::string(session)));
    const auto* root = (*dom)->root();
    if (blank_to_none(root->str_attr(attr::PROJECT)) == project) return {};
    auto draft = project ? core::Draft::set(root->id, std::string(attr::PROJECT), *project)
                         : core::Draft::clear(root->id, std::string(attr::PROJECT));
    if (auto r = sessions_.commit(session, std::move(draft)); !r) return std::unexpected(r.error());
    return {};
}

Result<settings::ProjectOverview> ProjectService::overview(std::string_view project) const {
    auto settings = settings_->load(project);
    if (!settings) return std::unexpected(settings.error());
    auto loaded = settings_->load_ideas(project);
    std::expected<settings::Ideas, std::string> ideas =
        loaded ? std::expected<settings::Ideas, std::string>(std::move(*loaded)) : std::unexpected(loaded.error().to_string());
    std::vector<settings::SessionRow> sessions;
    std::optional<std::pair<std::int64_t, std::string>> cwd;
    auto visible = visible_sessions(sessions_, *access_, project);
    if (!visible) return std::unexpected(visible.error());
    for (const auto& info : *visible) {
        auto dom = sessions_.load(info.id);
        if (!dom) return std::unexpected(dom.error());
        if (!*dom) continue;
        const auto* root = (*dom)->root();
        auto digest = digest_of(**dom);
        settings::SessionRow row;
        row.id = info.id;
        row.title = info.title;
        if (auto h = root ? root->str_attr(attr::HARNESS) : std::nullopt) row.harness = std::string(*h);
        row.created = info.created;
        row.last_active = last_active(**dom);
        row.turns = root ? (*dom)->children_of_kind(root->id, core::ElementKind::Turn).size() : 0;
        row.excluded = is_excluded(**dom);
        row.digest_state = digest_state(**dom);
        if (digest) {
            row.digest_model = digest->model;
            row.digest = std::move(digest->content);
        }
        if (auto dir = root ? root->str_attr(attr::CWD) : std::nullopt; dir && (!cwd || row.last_active >= cwd->first))
            cwd = std::pair{row.last_active, std::string(*dir)};
        sessions.push_back(std::move(row));
    }
    std::ranges::stable_sort(sessions, [](const settings::SessionRow& a, const settings::SessionRow& b) {
        return a.last_active != b.last_active ? a.last_active > b.last_active : a.id < b.id;
    });
    std::optional<std::string> folder;
    if (settings->folder) folder = settings->folder->string();
    else if (cwd) folder = std::move(cwd->second);
    return settings::ProjectOverview{std::string(project), std::move(folder), std::move(*settings), std::move(ideas), std::move(sessions)};
}

Result<std::optional<runtime::fs::Snapshot>> ProjectService::save_settings(
    std::string_view project, const ProjectSettings& settings,
    std::optional<std::pair<runtime::fs::Snapshot, std::string_view>> ideas) const {
    if (auto r = settings_->save(project, settings); !r) return std::unexpected(r.error());
    if (!ideas) return std::optional<runtime::fs::Snapshot>{};
    auto saved = settings_->save_ideas(project, std::move(ideas->first), ideas->second);
    if (!saved) return std::unexpected(saved.error());
    return std::optional<runtime::fs::Snapshot>(std::move(*saved));
}

Result<bool> ProjectService::set_excluded(std::string_view session, bool excluded) const {
    auto dom = sessions_.load(session);
    if (!dom) return std::unexpected(dom.error());
    if (!*dom) return std::unexpected(Error::session_not_found(std::string(session)));
    auto draft = exclude_draft(**dom, excluded);
    if (!draft) return false;
    if (auto r = sessions_.commit(session, std::move(*draft)); !r) return std::unexpected(r.error());
    if (!excluded) notify(session);
    return true;
}

Result<std::optional<std::string>> ProjectService::context(std::string_view project, std::optional<std::string_view> session,
                                                           std::string_view query) const {
    auto packed = build_context(sessions_, *access_, *settings_, ContextRequest{project, session, query, context_budget_, core::now_ms()});
    if (!packed) return std::unexpected(packed.error());
    if (packed->digests.empty() && text::trim(packed->settings.instructions).empty() && packed->settings.pinned.empty() && !packed->ideas)
        return std::optional<std::string>{};
    return std::optional<std::string>(render_markdown(*packed));
}

std::pair<std::vector<contracts::HostToolSpec>, std::shared_ptr<const contracts::HostTools>> ProjectService::host_tools() const {
    auto tools = tool_set(std::make_shared<LiveSessions>(sessions_), access_);
    auto specs = tools->specs();
    return {std::move(specs), std::move(tools)};
}

} // namespace loa::projects
