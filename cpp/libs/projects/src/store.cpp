#include <algorithm>
#include <cctype>
#include <charconv>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <system_error>
#include <unistd.h>

#include "loa/projects/projects.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/text_utf8.hpp"

namespace loa::projects {

namespace attr = core::attr;
namespace json = runtime::json;
namespace fs = std::filesystem;
using settings::ProjectSettings;

namespace {

// `e` naming the file it happened to.
Error at(const fs::path& path, std::string_view e) { return Error::port(path.string() + ": " + std::string(e)); }

// Deletes `path`; a missing file is fine. A directory is an error, as with Rust's `remove_file`.
Result<> remove_file(const fs::path& path) {
    if (::unlink(path.c_str()) != 0 && errno != ENOENT)
        return std::unexpected(at(path, std::string(std::strerror(errno)) + " (os error " + std::to_string(errno) + ")"));
    return {};
}

// serde's name for an unexpected JSON value.
std::string type_name(const json::Value& v) {
    if (v.is_null()) return "null";
    if (const auto* b = v.as_bool()) return std::string("boolean `") + (*b ? "true" : "false") + "`";
    if (const auto* s = v.as_string()) return "string \"" + *s + "\"";
    if (v.is_number()) return "number";
    return v.is_array() ? "a sequence" : "a map";
}

std::unexpected<std::string> invalid(const json::Value& v, std::string_view expected) {
    return std::unexpected("invalid type: " + type_name(v) + ", expected " + std::string(expected));
}

std::expected<std::optional<std::string>, std::string> opt_string(const json::Value& obj, std::string_view key) {
    const auto* v = obj.find(key);
    if (!v || v->is_null()) return std::nullopt;
    if (const auto* s = v->as_string()) return *s;
    return invalid(*v, "a string");
}

std::unexpected<loa::Error> link_error(const fs::path& path, const std::error_code& ec) {
    return std::unexpected(loa::Error(ErrorCode::io, path.string() + ": " + ec.message()));
}

// Calls `visit(entry, is_symlink)` for each entry of `dir`, stopping at its first error.
template <typename Visit>
std::expected<void, loa::Error> each_entry(const fs::path& dir, Visit visit) {
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) return link_error(dir, ec);
    for (; it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) return link_error(dir, ec);
        const auto status = it->symlink_status(ec);
        if (ec) return link_error(it->path(), ec);
        if (auto r = visit(*it, fs::is_symlink(status)); !r) return r;
    }
    return {};
}

// Unix links are files; Windows directory links are removed as directories.
std::expected<void, loa::Error> remove_link(const fs::path& link) {
    std::error_code ec;
    fs::remove(link, ec);
    if (ec) return link_error(link, ec);
    return {};
}

} // namespace

std::optional<SessionInfo> SessionInfo::from_dom(const core::Dom& dom) {
    const auto* root = dom.root();
    if (!root) return std::nullopt;
    auto id = root->str_attr(attr::ID);
    auto project = session_project(dom);
    if (!id || !project) return std::nullopt;
    std::optional<std::string> title;
    if (auto t = root->str_attr(attr::TITLE); t && !text::trim(*t).empty()) {
        title = std::string(text::trim(*t));
    } else {
        const auto user = core::as_str(core::Role::User);
        for (const auto& n : dom.iter()) {
            if (n.kind != core::ElementKind::Message || n.str_attr(attr::ROLE) != user) continue;
            if (auto line = runtime::text::first_line(n.text, 60); !line.empty()) title = std::move(line);
            break;
        }
    }
    return SessionInfo{std::string(*id), std::move(*project), std::string(root->str_attr(attr::NODE).value_or("")),
                       root->int_attr(attr::CREATED).value_or(0), std::move(title)};
}

std::optional<std::string> session_project(const core::Dom& dom) {
    const auto* root = dom.root();
    auto project = root ? root->str_attr(attr::PROJECT) : std::nullopt;
    if (!project || text::trim(*project).empty()) return std::nullopt;
    return std::string(text::trim(*project));
}

Result<std::vector<SessionInfo>> visible_sessions(const SessionSource& source, const Access& access, std::string_view project) {
    auto sessions = source.list(project);
    if (!sessions) return sessions;
    std::erase_if(*sessions, [&](const SessionInfo& s) { return s.project != project || !access.can_open(s); });
    std::ranges::stable_sort(*sessions, [](const SessionInfo& a, const SessionInfo& b) {
        return a.created != b.created ? a.created > b.created : a.id < b.id;
    });
    return sessions;
}

Result<std::shared_ptr<const core::Dom>> open_visible(const SessionSource& source, const Access& access,
                                                      std::string_view project, std::string_view id) {
    auto visible = visible_sessions(source, access, project);
    if (!visible) return std::unexpected(visible.error());
    if (std::ranges::none_of(*visible, [&](const SessionInfo& s) { return s.id == id; }))
        return std::unexpected(Error::session_not_found(std::string(id)));
    auto dom = source.load(id);
    if (dom && !*dom) return std::unexpected(Error::session_not_found(std::string(id)));
    return dom;
}

std::string encode_name(std::string_view project) {
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string out;
    for (const char ch : project) {
        const auto b = static_cast<unsigned char>(ch);
        if ((b >= '0' && b <= '9') || (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || b == '-' || b == '_') {
            out.push_back(ch);
        } else {
            out += {'%', HEX[b >> 4], HEX[b & 0xf]};
        }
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
        unsigned char byte = 0;
        if (i + 2 >= stem.size()) return std::nullopt;
        const auto hex = stem.substr(i + 1, 2);
        // `from_chars` would take a sign; escapes are two hex digits.
        if (!std::isxdigit(static_cast<unsigned char>(hex[0])) || !std::isxdigit(static_cast<unsigned char>(hex[1]))) return std::nullopt;
        std::from_chars(hex.data(), hex.data() + 2, byte, 16);
        out.push_back(static_cast<char>(byte));
        i += 2;
    }
    if (!runtime::text::valid_utf8(out)) return std::nullopt;
    return out;
}

json::Value settings_to_json(const ProjectSettings& s) {
    json::Array pinned;
    for (const auto& file : s.pinned) {
        json::Object f{{"path", file.path}};
        if (file.note) f.emplace_back("note", *file.note);
        pinned.emplace_back(std::move(f));
    }
    json::Object out{{"instructions", s.instructions}, {"pinned", std::move(pinned)}};
    if (s.digest_model) out.emplace_back("digest_model", *s.digest_model);
    if (s.folder) out.emplace_back("folder", s.folder->string());
    if (s.ideas_in_context) out.emplace_back("ideas_in_context", true);
    return out;
}

std::expected<ProjectSettings, std::string> settings_from_json(const json::Value& v) {
    if (!v.is_object()) return invalid(v, "struct ProjectSettings");
    ProjectSettings s;
    if (const auto* i = v.find("instructions")) {
        if (!i->as_string()) return invalid(*i, "a string");
        s.instructions = *i->as_string();
    }
    if (const auto* p = v.find("pinned")) {
        if (!p->as_array()) return invalid(*p, "a sequence");
        for (const auto& item : *p->as_array()) {
            if (!item.is_object()) return invalid(item, "struct PinnedFile");
            const auto* path = item.find("path");
            if (!path) return std::unexpected("missing field `path`");
            if (!path->as_string()) return invalid(*path, "a string");
            auto note = opt_string(item, "note");
            if (!note) return std::unexpected(note.error());
            s.pinned.push_back(settings::PinnedFile{*path->as_string(), std::move(*note)});
        }
    }
    auto model = opt_string(v, "digest_model");
    if (!model) return std::unexpected(model.error());
    s.digest_model = std::move(*model);
    auto folder = opt_string(v, "folder");
    if (!folder) return std::unexpected(folder.error());
    if (*folder) s.folder = fs::path(**folder);
    if (const auto* b = v.find("ideas_in_context")) {
        if (!b->as_bool()) return invalid(*b, "a boolean");
        s.ideas_in_context = *b->as_bool();
    }
    return s;
}

fs::path FileSettingsStore::path(std::string_view project) const { return dir_ / (encode_name(project) + ".json"); }

fs::path FileSettingsStore::ideas_path(std::string_view project) const { return dir_ / (encode_name(project) + ".ideas.md"); }

Result<ProjectSettings> FileSettingsStore::load(std::string_view project) const {
    const auto file = path(project);
    auto bytes = runtime::fs::read_optional(file);
    if (!bytes) return std::unexpected(Error::io(bytes.error().to_string()));
    if (!*bytes) return ProjectSettings{};
    auto value = json::parse(**bytes);
    if (!value) return std::unexpected(at(file, value.error().message()));
    auto settings = settings_from_json(*value);
    if (!settings) return std::unexpected(at(file, settings.error()));
    return std::move(*settings);
}

Result<> FileSettingsStore::save(std::string_view project, const ProjectSettings& settings) const {
    const auto file = path(project);
    if (auto r = runtime::fs::write_atomic(file, json::dump_pretty(settings_to_json(settings))); !r)
        return std::unexpected(at(file, r.error().to_string()));
    return {};
}

Result<std::vector<std::string>> FileSettingsStore::names() const {
    std::vector<std::string> names;
    std::error_code ec;
    fs::directory_iterator it(dir_, ec);
    if (ec == std::errc::no_such_file_or_directory) return names;
    if (ec) return std::unexpected(Error::io(ec.message()));
    for (; it != fs::directory_iterator(); it.increment(ec)) {
        if (ec) return std::unexpected(Error::io(ec.message()));
        const auto file = it->path().filename().string();
        if (!file.ends_with(".json")) continue;
        auto name = decode_name(std::string_view(file).substr(0, file.size() - 5));
        // Only the file `path` writes for a name counts, so strays are skipped.
        if (!name || path(*name).filename() != it->path().filename()) continue;
        const auto status = it->symlink_status(ec);
        if (ec) return std::unexpected(Error::io(ec.message()));
        if (status.type() == fs::file_type::regular) names.push_back(std::move(*name));
    }
    std::ranges::sort(names);
    return names;
}

// The notes go first: should that fail, the project is left whole.
Result<> FileSettingsStore::remove(std::string_view project) const {
    if (auto r = remove_file(ideas_path(project)); !r) return r;
    return remove_file(path(project));
}

Result<settings::Ideas> FileSettingsStore::load_ideas(std::string_view project) const {
    const auto file = ideas_path(project);
    auto snapshot = runtime::fs::Snapshot::load(file);
    if (!snapshot) return std::unexpected(at(file, snapshot.error().to_string()));
    std::string text = snapshot->contents().value_or("");
    if (!runtime::text::valid_utf8(text)) return std::unexpected(at(file, "invalid utf-8 sequence"));
    return settings::Ideas{std::move(text), std::move(*snapshot)};
}

Result<runtime::fs::Snapshot> FileSettingsStore::save_ideas(std::string_view project, runtime::fs::Snapshot seen,
                                                            std::string_view text) const {
    const auto file = ideas_path(project);
    if (seen.path() != file)
        return std::unexpected(Error::port(seen.path().string() + " isn't the ideas notes file of " + std::string(project)));
    auto saved = seen.save(text);
    if (!saved) return std::unexpected(at(file, saved.error().to_string()));
    if (!*saved) return std::unexpected(Error::changed_on_disk(file));
    return seen;
}

bool is_excluded(const core::Dom& dom) {
    const auto* root = dom.root();
    return root && root->bool_attr(attr::EXCLUDED) == true;
}

std::optional<core::Draft> exclude_draft(const core::Dom& dom, bool excluded) {
    const auto* root = dom.root();
    if (!root || is_excluded(dom) == excluded) return std::nullopt;
    return excluded ? core::Draft::set(root->id, std::string(attr::EXCLUDED), true)
                    : core::Draft::clear(root->id, std::string(attr::EXCLUDED));
}

namespace links {

std::expected<void, loa::Error> sync(const fs::path& folder, const std::set<fs::path>& dirs) {
    const auto links = folder / LINKS_DIR;
    std::error_code ec;
    std::set<fs::path> wanted;
    for (const auto& dir : dirs)
        if (dir != folder && fs::is_directory(dir, ec)) wanted.insert(dir);
    std::set<std::string> taken;
    if (fs::is_directory(links, ec)) {
        // Anything that isn't a link stays, and so does a link to a wanted directory.
        auto r = each_entry(links, [&](const fs::directory_entry& entry, bool link) -> std::expected<void, loa::Error> {
            if (link) {
                const auto target = fs::read_symlink(entry.path(), ec);
                if (ec) return link_error(entry.path(), ec);
                if (wanted.erase(target) == 0) return remove_link(entry.path());
            }
            taken.insert(entry.path().filename().string());
            return {};
        });
        if (!r) return r;
    }
    if (wanted.empty() && std::ranges::all_of(taken, [](const std::string& name) { return name == GITIGNORE; }))
        return links::remove(folder);
    fs::create_directories(links, ec);
    if (ec) return link_error(links, ec);
    const auto ignore = links / GITIGNORE;
    if (!fs::exists(ignore, ec)) {
        std::ofstream out(ignore, std::ios::binary | std::ios::trunc);
        out << "*\n";
        if (!out) return link_error(ignore, std::make_error_code(std::errc::io_error));
        taken.insert(std::string(GITIGNORE));
    }
    for (const auto& dir : wanted) {
        const auto file = dir.filename().string();
        const std::string base = file.empty() ? "root" : file;
        std::string name = base;
        for (int n = 2; taken.contains(name); ++n) name = base + "-" + std::to_string(n);
        fs::create_directory_symlink(dir, links / name, ec);
        if (ec) return link_error(links / name, ec);
        taken.insert(std::move(name));
    }
    return {};
}

std::expected<void, loa::Error> remove(const fs::path& folder) {
    const auto links = folder / LINKS_DIR;
    std::error_code ec;
    if (!fs::is_directory(links, ec)) return {};
    auto r = each_entry(links, [](const fs::directory_entry& entry, bool link) -> std::expected<void, loa::Error> {
        if (link || entry.path().filename() == GITIGNORE) return remove_link(entry.path());
        return {};
    });
    if (!r) return r;
    fs::remove(links, ec);
    // Something of the user's is still in it.
    if (ec && ec != std::errc::directory_not_empty) return link_error(links, ec);
    return {};
}

} // namespace links

} // namespace loa::projects
