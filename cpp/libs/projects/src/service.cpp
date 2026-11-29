// Sessions (live through the bus, else from the journal, cached by sequence), project files,
// `.omgui` links and the service's project operations.

#include <algorithm>
#include <charconv>
#include <clocale>
#include <cwctype>
#include <fstream>
#include <random>
#include <ranges>

#include "internal.hpp"
#include "loa/core/schema.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/text.hpp"
#include "loa/runtime/text_utf8.hpp"

namespace loa::projects {
namespace attr = core::attr;
namespace fs = std::filesystem;

// ---- text ----

namespace text {
namespace {
locale_t utf8() {
    static const locale_t loc = [] {
        locale_t l = newlocale(LC_CTYPE_MASK, "C.UTF-8", static_cast<locale_t>(nullptr));
        return l ? l : newlocale(LC_CTYPE_MASK, "en_US.UTF-8", static_cast<locale_t>(nullptr));
    }();
    return loc;
}
void encode(char32_t c, std::string& out) {
    if (c < 0x80) return out.push_back(static_cast<char>(c));
    const int n = c < 0x800 ? 1 : c < 0x10000 ? 2 : 3;
    out.push_back(static_cast<char>(((0xff00 >> (n + 1)) & 0xff) | (c >> (6 * n))));
    for (int k = n - 1; k >= 0; --k) out.push_back(static_cast<char>(0x80 | ((c >> (6 * k)) & 0x3f)));
}
} // namespace
char32_t decode(std::string_view s, std::size_t& i) {
    const auto b0 = static_cast<unsigned char>(s[i]);
    const int n = (b0 >> 5) == 0x6 ? 1 : (b0 >> 4) == 0xe ? 2 : (b0 >> 3) == 0x1e ? 3 : 0;
    if (n == 0 || i + n >= s.size()) return ++i, b0;
    char32_t c = b0 & (0x3f >> n);
    for (int k = 1; k <= n; ++k) c = (c << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3f);
    i += n + 1;
    return c;
}
bool alnum(char32_t c) {
    if (c < 0x80) return std::isalnum(static_cast<int>(c));
    return utf8() && iswalnum_l(static_cast<wint_t>(c), utf8());
}
std::string lower(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        char32_t c = decode(s, i);
        encode(c < 0x80 ? static_cast<char32_t>(std::tolower(static_cast<int>(c))) : utf8() ? towlower_l(static_cast<wint_t>(c), utf8()) : c, out);
    }
    return out;
}
std::string_view trim(std::string_view s) {
    auto b = s.find_first_not_of(" \t\r\n\f\v");
    return b == s.npos ? std::string_view() : s.substr(b, s.find_last_not_of(" \t\r\n\f\v") - b + 1);
}
std::string one_line(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        auto b = s.find_first_not_of(" \t\r\n\f\v", i);
        if (b == s.npos) break;
        auto e = std::min(s.find_first_of(" \t\r\n\f\v", b), s.size());
        out += (out.empty() ? "" : " ") + std::string(s.substr(b, e - b));
        i = e;
    }
    return out;
}
} // namespace text

std::optional<std::string> project_of(const core::Dom& dom) {
    auto p = dom.root() ? dom.root()->str_attr(attr::PROJECT) : std::nullopt;
    if (!p || text::trim(*p).empty()) return std::nullopt;
    return std::string(text::trim(*p));
}

bool is_excluded(const core::Dom& dom) { return dom.root() && dom.root()->bool_attr(attr::EXCLUDED) == true; }

namespace {
std::optional<SessionInfo> info_of(const core::Dom& dom) {
    const auto* root = dom.root();
    auto id = root ? root->str_attr(attr::ID) : std::nullopt;
    auto project = project_of(dom);
    if (!id || !project) return std::nullopt;
    std::optional<std::string> title;
    if (auto t = root->str_attr(attr::TITLE); t && !text::trim(*t).empty()) title = std::string(text::trim(*t));
    else
        for (const auto& n : dom.iter())
            if (n.kind == core::ElementKind::Message && n.str_attr(attr::ROLE) == core::as_str(core::Role::User)) {
                if (auto line = runtime::text::first_line(n.text, 60); !line.empty()) title = std::move(line);
                break;
            }
    return SessionInfo{std::string(*id), std::move(*project), root->int_attr(attr::CREATED).value_or(0), std::move(title)};
}
Error journal_error(const bus::JournalError& e) { return Error(Errc::io, bus::to_string(e)); }
bool missing(const bus::JournalError& e) {
    return std::holds_alternative<bus::journal_error::NotFound>(e) || std::holds_alternative<bus::journal_error::InvalidSessionId>(e);
}
DomPtr live(const bus::Bus& bus, std::string_view session) {
    auto writer = bus.get(session);
    return writer ? writer->with_dom([](const core::Dom& d) { return std::make_shared<const core::Dom>(d); }) : nullptr;
}
std::string encode_name(std::string_view project) {
    std::string out;
    for (unsigned char b : project) {
        if (std::isalnum(b) || b == '-' || b == '_') out.push_back(static_cast<char>(b));
        else out += {'%', "0123456789ABCDEF"[b >> 4], "0123456789ABCDEF"[b & 15]};
    }
    return out;
}
std::optional<std::string> decode_name(std::string_view stem) {
    std::string out;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        if (stem[i] != '%') {
            out.push_back(stem[i]);
            continue;
        }
        unsigned char b = 0;
        if (i + 2 >= stem.size() + 0 || std::from_chars(stem.data() + i + 1, stem.data() + i + 3, b, 16).ptr != stem.data() + i + 3) return std::nullopt;
        out.push_back(static_cast<char>(b));
        i += 2;
    }
    return runtime::text::valid_utf8(out) ? std::optional(out) : std::nullopt;
}
} // namespace

Result<DomPtr> Service::Inner::load(std::string_view session) const {
    if (auto dom = live(*bus, session)) return dom;
    auto info = store.inspect(session);
    if (!info && missing(info.error())) return DomPtr{};
    if (!info) return std::unexpected(journal_error(info.error()));
    {
        std::lock_guard lock(mutex);
        if (auto it = cache.find(session); it != cache.end() && it->second.first == info->last_seq) return it->second.second;
    }
    auto read = store.read(session);
    if (!read) return std::unexpected(journal_error(read.error()));
    auto dom = std::make_shared<const core::Dom>(std::move(*read));
    std::lock_guard lock(mutex);
    cache.insert_or_assign(std::string(session), std::pair{dom->seq(), dom});
    return dom;
}

Result<std::vector<std::pair<SessionInfo, DomPtr>>> Service::Inner::all() const {
    std::vector<std::string> ids;
    for (const auto& id : bus->ids()) ids.push_back(id.str());
    auto listings = store.list();
    if (!listings) return std::unexpected(journal_error(listings.error()));
    for (const auto& l : *listings) {
        if (const auto* info = std::get_if<bus::SessionInfo>(&l)) {
            if (std::ranges::find(ids, info->id) == ids.end()) ids.push_back(info->id);
        } else {
            const auto& bad = std::get<bus::listing::Unreadable>(l);
            runtime::log::warn("loa_projects", "skipping an unreadable session journal: session=" + bad.id + " error=" + bus::to_string(bad.error));
        }
    }
    std::vector<std::pair<SessionInfo, DomPtr>> out;
    for (const auto& id : ids) {
        auto dom = load(id);
        if (!dom) runtime::log::warn("loa_projects", "skipping a session that can't be read: session=" + id + " error=" + dom.error().msg);
        else if (*dom)
            if (auto info = info_of(**dom)) out.emplace_back(std::move(*info), std::move(*dom));
    }
    return out;
}

Result<> Service::Inner::commit(std::string_view session, core::Draft draft) const {
    if (auto writer = bus->get(session)) {
        auto patch = writer->commit_at(std::move(draft), core::now_ms());
        if (!patch) return fail(Errc::internal, core::to_string(patch.error()));
        return {};
    }
    auto opened = store.open(session);
    if (!opened) return missing(opened.error()) ? fail(Errc::not_found, "no session " + std::string(session)) : std::unexpected(journal_error(opened.error()));
    auto& journal = opened->first;
    auto dom = journal.load();
    if (!dom) return std::unexpected(journal_error(dom.error()));
    auto patch = dom->commit(std::move(draft), core::now_ms());
    if (!patch) return fail(Errc::internal, core::to_string(core::CommitError{core::commit_error::Apply{patch.error()}}));
    if (auto r = journal.append_applied(*patch, *dom); !r) return std::unexpected(journal_error(r.error()));
    if (auto r = journal.sync(); !r) return std::unexpected(journal_error(r.error()));
    const auto seq = journal.last_seq();
    { auto release = std::move(opened->first); } // closes the journal and its lock before caching
    std::lock_guard lock(mutex);
    cache.insert_or_assign(std::string(session), std::pair{seq, std::make_shared<const core::Dom>(std::move(*dom))});
    return {};
}

Result<std::vector<std::pair<SessionInfo, DomPtr>>> Service::Inner::sessions_of(std::string_view project) const {
    auto sessions = all();
    if (!sessions) return sessions;
    std::erase_if(*sessions, [&](const auto& s) { return s.first.project != project; });
    std::ranges::stable_sort(*sessions, [](const auto& a, const auto& b) {
        return a.first.created != b.first.created ? a.first.created > b.first.created : a.first.id < b.first.id;
    });
    return sessions;
}

// ---- files ----

Path Service::Inner::settings_path(std::string_view project) const { return dir / (encode_name(project) + ".json"); }
Path Service::Inner::ideas_path(std::string_view project) const { return dir / (encode_name(project) + ".ideas.md"); }

Result<ProjectSettings> Service::Inner::load_settings(std::string_view project) const {
    const auto path = settings_path(project);
    auto bytes = runtime::fs::read_optional(path);
    if (!bytes) return std::unexpected(bytes.error());
    if (!*bytes) return ProjectSettings{};
    auto value = runtime::json::parse(**bytes);
    auto s = value ? settings::from_json<ProjectSettings>(*value) : std::unexpected(value.error());
    if (!s) return fail(Errc::corrupt, path.string() + ": " + s.error().msg);
    return s;
}

Result<Ideas> Service::Inner::load_ideas(std::string_view project) const {
    auto file = runtime::fs::Snapshot::load(ideas_path(project));
    if (!file) return std::unexpected(file.error());
    std::string text = file->contents().value_or("");
    if (!runtime::text::valid_utf8(text)) return fail(Errc::corrupt, ideas_path(project).string() + ": invalid utf-8 sequence");
    return Ideas{std::move(text), std::move(*file)};
}

Result<std::vector<std::string>> Service::Inner::names() const {
    std::vector<std::string> out;
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec == std::errc::no_such_file_or_directory) return out;
    for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const auto file = it->path().filename().string();
        auto name = file.ends_with(".json") ? decode_name(file.substr(0, file.size() - 5)) : std::nullopt;
        if (name && settings_path(*name).filename() == file && it->symlink_status().type() == fs::file_type::regular) out.push_back(std::move(*name));
    }
    if (ec) return fail(Errc::io, dir.string() + ": " + ec.message());
    std::ranges::sort(out);
    return out;
}

namespace {
// Makes `<folder>/.omgui` hold one link (named after its directory, `-2`... on a clash) to each
// existing dir except `folder`; other links go, anything else stays; `dirs` null removes them.
void sync_links(std::string_view project, const Path& folder, const std::set<Path>* dirs) {
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) return;
    const auto links = folder / LINKS_DIR;
    std::set<Path> wanted;
    for (const auto& d : dirs ? *dirs : std::set<Path>{})
        if (d != folder && fs::is_directory(d, ec)) wanted.insert(d);
    std::set<std::string> taken;
    for (fs::directory_iterator it(links, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const bool link = it->is_symlink(ec);
        if (link && wanted.erase(fs::read_symlink(it->path(), ec)) == 0) fs::remove(it->path(), ec);
        else if (!link && it->path().filename() == ".gitignore" && !dirs) fs::remove(it->path(), ec);
        else taken.insert(it->path().filename().string());
    }
    ec.clear();
    if (wanted.empty() && std::ranges::all_of(taken, [](const auto& n) { return n == ".gitignore"; })) {
        fs::remove(links / ".gitignore", ec);
        fs::remove(links, ec);
        return;
    }
    fs::create_directories(links, ec);
    if (!fs::exists(links / ".gitignore", ec)) std::ofstream(links / ".gitignore") << "*\n", taken.insert(".gitignore");
    for (const auto& d : wanted) {
        const std::string base = d.filename().empty() ? "root" : d.filename().string();
        std::string name = base;
        for (int n = 2; taken.contains(name); ++n) name = base + "-" + std::to_string(n);
        fs::create_directory_symlink(d, links / name, ec);
        if (ec) runtime::log::warn("loa_projects", "can't update the .omgui links: project=" + std::string(project) + " error=" + ec.message());
        taken.insert(std::move(name));
    }
}

// `folder`, or a new directory inside it when it is the system temp dir itself.
Result<Path> isolated(Path folder) {
    std::error_code ea, eb;
    const auto temp = fs::temp_directory_path();
    if (folder != temp && (fs::canonical(folder, ea) != fs::canonical(temp, eb) || ea || eb)) return folder;
    for (int attempt = 0; attempt < 100; ++attempt) {
        auto dir = folder / (".tmp" + std::to_string(std::random_device{}() % 1000000));
        if (fs::create_directory(dir, ea)) return dir;
    }
    return fail(Errc::io, "cannot create a directory in " + folder.string());
}

std::optional<std::string> blank_to_none(std::optional<std::string_view> name) {
    if (!name || text::trim(*name).empty()) return std::nullopt;
    return std::string(text::trim(*name));
}
} // namespace

// ---- Service ----

Service::Service(std::shared_ptr<bus::Bus> bus, bus::Store store, Path dir, Summarize summarize, ServiceConfig config,
                 std::function<void(const RebuildOutcome&)> on_rebuilt)
    : inner_(std::make_shared<Inner>(std::move(bus), std::move(store), std::move(dir), std::move(summarize), config, std::move(on_rebuilt))) {
    inner_->worker = std::jthread([inner = inner_.get()](std::stop_token stop) { inner->run(stop); });
}

Service::~Service() {
    {
        std::lock_guard lock(inner_->mutex);
        inner_->stopping = true;
    }
    inner_->wake.notify_all();
    inner_->worker.join();
}

void Service::notify(std::string_view session) const {
    {
        std::lock_guard lock(inner_->mutex);
        inner_->due.insert_or_assign(std::string(session), std::chrono::steady_clock::now() + inner_->config.debounce);
    }
    inner_->wake.notify_all();
}

Result<std::vector<ProjectSummary>> Service::projects() const {
    std::map<std::string, std::pair<ProjectSummary, std::int64_t>> projects; // summary, when its cwd was seen
    std::map<std::string, Path> folders;
    auto names = inner_->names();
    if (!names) return std::unexpected(names.error());
    for (const auto& name : *names) {
        auto s = inner_->load_settings(name);
        if (!s) return std::unexpected(s.error());
        if (s->folder) folders[name] = *s->folder;
        projects.try_emplace(name, ProjectSummary{name}, INT64_MIN);
    }
    std::map<std::string, std::set<Path>> dirs;
    auto all = inner_->all();
    if (!all) return std::unexpected(all.error());
    for (const auto& [info, dom] : *all) {
        const auto active = last_active(*dom);
        auto cwd = dom->root()->str_attr(attr::CWD);
        if (cwd) dirs[info.project].insert(Path(*cwd));
        auto& [summary, seen] = projects.try_emplace(info.project, ProjectSummary{info.project, {}, 0, active}, INT64_MIN).first->second;
        summary.sessions += 1;
        summary.last_active = std::max(summary.last_active, active);
        if (cwd && active >= seen) summary.cwd = std::string(*cwd), seen = active;
    }
    std::vector<ProjectSummary> out;
    for (auto& [name, entry] : projects) {
        if (auto f = folders.find(name); f != folders.end()) sync_links(name, f->second, &dirs[name]), entry.first.cwd = f->second.string();
        out.push_back(std::move(entry.first));
    }
    std::ranges::stable_sort(out, [](const auto& a, const auto& b) { return std::tie(b.last_active, a.name) < std::tie(a.last_active, b.name); });
    return out;
}

Result<std::optional<Path>> Service::create(std::string_view raw, const ProjectSettings& settings) const {
    const std::string name(text::trim(raw));
    if (name.empty()) return fail(Errc::invalid_argument, "a project needs a name");
    auto names = inner_->names();
    if (!names) return std::unexpected(names.error());
    if (std::ranges::find(*names, name) != names->end()) return fail(Errc::already_exists, "a project named " + name + " already exists");
    auto stored = settings;
    if (stored.folder) {
        auto folder = isolated(*stored.folder);
        if (!folder) return std::unexpected(folder.error());
        stored.folder = *folder;
    }
    if (auto r = save_settings(name, stored, std::nullopt); !r) return std::unexpected(r.error());
    return stored.folder;
}

Result<Path> Service::set_folder(std::string_view project, Path folder) const {
    auto s = inner_->load_settings(project);
    if (!s) return std::unexpected(s.error());
    if (s->folder == folder) return folder;
    auto next = isolated(std::move(folder));
    if (!next) return std::unexpected(next.error());
    auto old = std::exchange(s->folder, *next);
    if (auto r = save_settings(project, *s, std::nullopt); !r) return std::unexpected(r.error());
    if (old) sync_links(project, *old, nullptr);
    return *next;
}

Result<std::size_t> Service::remove(std::string_view project) const {
    auto s = inner_->load_settings(project);
    auto sessions = s ? inner_->sessions_of(project) : std::unexpected(s.error());
    if (!sessions) return std::unexpected(sessions.error());
    for (const auto& [info, dom] : *sessions)
        if (auto r = inner_->commit(info.id, core::Draft::clear(dom->root()->id, std::string(attr::PROJECT))); !r) return std::unexpected(r.error());
    std::error_code ec;
    for (const auto& p : {inner_->ideas_path(project), inner_->settings_path(project)})
        if (fs::remove(p, ec); ec) return fail(Errc::io, p.string() + ": " + ec.message());
    if (s->folder) sync_links(project, *s->folder, nullptr);
    return sessions->size();
}

Result<> Service::move_session(std::string_view session, std::optional<std::string_view> raw) const {
    const auto project = blank_to_none(raw);
    auto dom = inner_->load(session);
    if (!dom) return std::unexpected(dom.error());
    if (!*dom || !(*dom)->root()) return fail(Errc::not_found, "no session " + std::string(session));
    const auto* root = (*dom)->root();
    if (blank_to_none(root->str_attr(attr::PROJECT)) == project) return {};
    return inner_->commit(session, project ? core::Draft::set(root->id, std::string(attr::PROJECT), *project)
                                           : core::Draft::clear(root->id, std::string(attr::PROJECT)));
}

Result<ProjectSettings> Service::settings(std::string_view project) const { return inner_->load_settings(project); }

Result<ProjectOverview> Service::overview(std::string_view project) const {
    auto s = inner_->load_settings(project);
    auto sessions = s ? inner_->sessions_of(project) : std::unexpected(s.error());
    if (!sessions) return std::unexpected(sessions.error());
    ProjectOverview out{std::string(project), s->folder ? std::optional(s->folder->string()) : std::nullopt, *s, inner_->load_ideas(project), {}};
    std::optional<std::int64_t> cwd_at;
    for (const auto& [info, dom] : *sessions) {
        const auto* root = dom->root();
        SessionRow row{info.id, info.title, {}, info.created, last_active(*dom), dom->children_of_kind(root->id, core::ElementKind::Turn).size(),
                       is_excluded(*dom), digest_state(*dom)};
        if (auto h = root->str_attr(attr::HARNESS)) row.harness = std::string(*h);
        if (auto d = digest_of(*dom)) row.digest = std::move(d->content), row.digest_model = std::move(d->model);
        if (auto cwd = root->str_attr(attr::CWD); cwd && !s->folder && (!cwd_at || row.last_active >= *cwd_at)) out.cwd = std::string(*cwd), cwd_at = row.last_active;
        out.sessions.push_back(std::move(row));
    }
    std::ranges::stable_sort(out.sessions, [](const auto& a, const auto& b) { return std::tie(b.last_active, a.id) < std::tie(a.last_active, b.id); });
    return out;
}

Result<std::optional<runtime::fs::Snapshot>> Service::save_settings(std::string_view project, const ProjectSettings& s,
                                                                    std::optional<std::pair<runtime::fs::Snapshot, std::string>> ideas) const {
    std::error_code ec;
    fs::create_directories(inner_->dir, ec);
    if (auto r = runtime::fs::write_json_atomic(inner_->settings_path(project), settings::to_json(s)); !r) return std::unexpected(r.error());
    if (!ideas) return std::optional<runtime::fs::Snapshot>();
    if (ideas->first.path() != inner_->ideas_path(project)) return fail(Errc::invalid_argument, ideas->first.path().string() + " isn't the ideas notes of " + std::string(project));
    auto saved = ideas->first.save(ideas->second);
    if (!saved) return std::unexpected(saved.error());
    if (!*saved) return fail(Errc::conflict, ideas->first.path().string() + " changed on disk since it was loaded");
    return std::optional(std::move(ideas->first));
}

Result<bool> Service::set_excluded(std::string_view session, bool excluded) const {
    auto dom = inner_->load(session);
    if (!dom) return std::unexpected(dom.error());
    if (!*dom || !(*dom)->root()) return fail(Errc::not_found, "no session " + std::string(session));
    if (is_excluded(**dom) == excluded) return false;
    const auto id = (*dom)->root()->id;
    if (auto r = inner_->commit(session, excluded ? core::Draft::set(id, std::string(attr::EXCLUDED), true) : core::Draft::clear(id, std::string(attr::EXCLUDED))); !r)
        return std::unexpected(r.error());
    if (!excluded) notify(session);
    return true;
}

Result<std::optional<std::string>> Service::context(std::string_view project, std::optional<std::string_view> session, std::string_view query) const {
    auto md = inner_->context(project, session, query);
    if (!md) return std::unexpected(md.error());
    return md->empty() ? std::nullopt : std::optional(std::move(*md));
}

Result<std::map<std::string, std::string>> Service::native_sessions(std::string_view harness) const {
    auto listings = inner_->store.list();
    if (!listings) return std::unexpected(journal_error(listings.error()));
    std::map<std::string, std::string> out;
    for (const auto& l : *listings) {
        const auto* info = std::get_if<bus::SessionInfo>(&l);
        auto dom = info ? inner_->load(info->id) : Result<DomPtr>(DomPtr{});
        const auto* root = dom && *dom ? (*dom)->root() : nullptr;
        if (root && root->str_attr(attr::HARNESS) == harness)
            if (auto id = root->str_attr(attr::NATIVE_ID)) out.try_emplace(std::string(*id), info->id);
    }
    return out;
}

} // namespace loa::projects
