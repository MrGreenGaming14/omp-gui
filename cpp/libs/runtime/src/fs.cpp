#include "loa/runtime/fs.hpp"

#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <ranges>
#include <regex>
#include <system_error>
#include <utility>

#include "loa/runtime/json.hpp"
#include "loa/runtime/proc.hpp"

namespace loa::runtime {

Error os_error(int err, const std::string& what) {
    Errc code = Errc::io;
    switch (err) {
    case ENOENT: code = Errc::not_found; break;
    case EEXIST: code = Errc::already_exists; break;
    case EACCES:
    case EPERM: code = Errc::permission_denied; break;
    case ETIMEDOUT: code = Errc::timeout; break;
    case EINVAL: code = Errc::invalid_argument; break;
    default: break;
    }
    std::string msg = std::string(std::strerror(err)) + " (os error " + std::to_string(err) + ")";
    return Error(code, what.empty() ? msg : what + ": " + msg);
}

namespace {

std::filesystem::path base_dir(const std::filesystem::path& dir) {
    if (!dir.empty()) return dir;
    std::error_code ec;
    auto tmp = std::filesystem::temp_directory_path(ec);
    return ec ? std::filesystem::path("/tmp") : tmp;
}

} // namespace

std::expected<TempFile, Error> TempFile::create(const std::filesystem::path& dir) {
    std::string tmpl = (base_dir(dir) / ".tmpXXXXXX").string();
    const int fd = ::mkostemp(tmpl.data(), O_CLOEXEC);
    if (fd < 0) return std::unexpected(os_error(errno, "creating a temp file in " + base_dir(dir).string()));
    return TempFile(fd, std::filesystem::path(tmpl));
}

TempFile::TempFile(TempFile&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)), path_(std::exchange(other.path_, {})) {}

TempFile& TempFile::operator=(TempFile&& other) noexcept {
    if (this != &other) {
        reset();
        fd_ = std::exchange(other.fd_, -1);
        path_ = std::exchange(other.path_, {});
    }
    return *this;
}

TempFile::~TempFile() { reset(); }

void TempFile::reset() noexcept {
    if (fd_ >= 0) ::close(fd_);
    if (!path_.empty()) ::unlink(path_.c_str());
    fd_ = -1;
    path_.clear();
}

std::expected<void, Error> TempFile::write_all(std::string_view bytes) {
    while (!bytes.empty()) {
        const auto n = ::write(fd_, bytes.data(), bytes.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(os_error(errno, "writing " + path_.string()));
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return {};
}

std::expected<void, Error> TempFile::sync() {
    if (::fsync(fd_) != 0) return std::unexpected(os_error(errno, "syncing " + path_.string()));
    return {};
}

std::expected<void, Error> TempFile::persist(const std::filesystem::path& target) {
    if (::rename(path_.c_str(), target.c_str()) != 0)
        return std::unexpected(os_error(errno, "renaming " + path_.string() + " to " + target.string()));
    ::close(fd_);
    fd_ = -1;
    path_.clear();
    return {};
}

std::expected<TempDir, Error> TempDir::create(const std::filesystem::path& dir) {
    std::string tmpl = (base_dir(dir) / ".tmpXXXXXX").string();
    if (::mkdtemp(tmpl.data()) == nullptr)
        return std::unexpected(os_error(errno, "creating a temp dir in " + base_dir(dir).string()));
    return TempDir(std::filesystem::path(tmpl));
}

TempDir::TempDir(TempDir&& other) noexcept : path_(std::exchange(other.path_, {})) {}

TempDir& TempDir::operator=(TempDir&& other) noexcept {
    if (this != &other) {
        reset();
        path_ = std::exchange(other.path_, {});
    }
    return *this;
}

TempDir::~TempDir() { reset(); }

void TempDir::reset() noexcept {
    if (path_.empty()) return;
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
    path_.clear();
}

namespace fs {

namespace {

std::optional<std::string_view> env_view(const char* key) {
    const char* v = std::getenv(key);
    return v == nullptr ? std::nullopt : std::optional<std::string_view>(v);
}

std::optional<Path> first_executable(const Path& base, [[maybe_unused]] std::optional<std::string_view> pathext,
                                     [[maybe_unused]] bool searched) {
#ifdef _WIN32
    const bool has_ext = base.has_extension();
    if (has_ext && is_executable(base)) return base;
    if (searched || !has_ext) {
        std::string exts(pathext.value_or(""));
        if (exts.find_first_not_of(" \t") == std::string::npos) exts = ".COM;.EXE;.BAT;.CMD";
        for (auto part : exts | std::views::split(';')) {
            std::string ext(part.begin(), part.end());
            ext.erase(0, ext.find_first_not_of(" \t"));
            ext.erase(ext.find_last_not_of(" \t") + 1);
            if (ext.empty()) continue;
            std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            auto name = base.native();
            if (!ext.starts_with('.')) name += L".";
            name += Path(ext).native();
            Path candidate(name);
            if (is_executable(candidate)) return candidate;
        }
    }
    return std::nullopt;
#else
    if (is_executable(base)) return base;
    return std::nullopt;
#endif
}

} // namespace

std::expected<void, Error> write_atomic(const Path& path, std::string_view bytes, std::optional<unsigned> mode) {
    struct stat st {};
    const bool linked = ::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
    Path target = path;
    if (linked) {
        auto real = canonicalize(path);
        if (!real) return std::unexpected(real.error());
        target = *real;
    }
    const Path dir = target.has_parent_path() ? target.parent_path() : Path(".");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return std::unexpected(os_error(ec.value(), "creating " + dir.string()));
    auto tmp = TempFile::create(dir);
    if (!tmp) return std::unexpected(tmp.error());
    if (auto r = tmp->write_all(bytes); !r) return r;
    std::optional<mode_t> perms = mode;
    if (!perms && ::stat(target.c_str(), &st) == 0) perms = st.st_mode & 07777;
    if (perms && ::fchmod(tmp->fd(), *perms) != 0) return std::unexpected(os_error(errno, "setting permissions of " + tmp->path().string()));
    if (auto r = tmp->sync(); !r) return r;
    if (auto r = tmp->persist(target); !r) return r;
    return sync_dir(dir);
}

std::expected<void, Error> write_json_atomic(const Path& path, const json::Value& v) {
    return write_atomic(path, json::dump_pretty(v));
}

std::expected<std::optional<std::string>, Error> read_optional(const Path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return std::optional<std::string>();
        return std::unexpected(os_error(errno, "reading " + path.string()));
    }
    std::string out;
    char buf[65536];
    for (;;) {
        const auto n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err = errno;
            ::close(fd);
            return std::unexpected(os_error(err, "reading " + path.string()));
        }
        if (n == 0) break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return std::optional<std::string>(std::move(out));
}

std::expected<void, Error> sync_dir(const Path& dir) {
    const int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::unexpected(os_error(errno, "opening " + dir.string()));
    const int rc = ::fsync(fd);
    const int err = errno;
    ::close(fd);
    if (rc != 0) return std::unexpected(os_error(err, "syncing " + dir.string()));
    return {};
}

std::expected<Snapshot, Error> Snapshot::load(const Path& path) {
    auto original = read_optional(path);
    if (!original) return std::unexpected(original.error());
    return Snapshot(path, std::move(*original));
}

std::expected<bool, Error> Snapshot::save(std::string_view bytes) {
    auto current = read_optional(path_);
    if (!current) return std::unexpected(current.error());
    if (*current != original_) return false;
    if (auto r = write_atomic(path_, bytes); !r) return std::unexpected(r.error());
    original_ = std::string(bytes);
    return true;
}

std::expected<Path, Error> confine(const Path& root_in, const Path& rel) {
    const auto escape = [&] { return Error(Errc::permission_denied, rel.string() + " is outside " + root_in.string()); };
    auto root = canonicalize(root_in);
    if (!root) return std::unexpected(root.error());
    Path joined = *root;
    for (const auto& part : rel) {
        const auto s = part.native();
        if (s.empty() || s == ".") continue;
        if (s == ".." || part.has_root_directory() || part.has_root_name()) return std::unexpected(escape());
        joined /= part;
    }
    std::vector<Path> missing;
    Path existing = joined;
    Path real;
    for (;;) {
        auto r = canonicalize(existing);
        if (r) {
            real = std::move(*r);
            break;
        }
        if (r.error().code != Errc::not_found) return std::unexpected(r.error());
        struct stat st {};
        // A dangling symlink could point anywhere.
        if (::lstat(existing.c_str(), &st) == 0) return std::unexpected(escape());
        missing.push_back(existing.filename());
        if (!existing.has_relative_path()) return std::unexpected(escape());
        existing = existing.parent_path();
    }
    // Component-wise `starts_with`, as Rust's `Path::starts_with`.
    auto [ri, ro] = std::mismatch(real.begin(), real.end(), root->begin(), root->end());
    if (ro != root->end()) return std::unexpected(escape());
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) real /= *it;
    return real;
}

std::optional<Path> home() {
    if (const char* h = std::getenv("HOME"); h != nullptr && *h != '\0') return Path(h);
    std::vector<char> buf(16384);
    passwd pw{};
    passwd* found = nullptr;
    if (::getpwuid_r(::getuid(), &pw, buf.data(), buf.size(), &found) == 0 && found != nullptr && found->pw_dir != nullptr)
        return Path(found->pw_dir);
    return std::nullopt;
}

std::expected<Path, Error> canonicalize(const Path& path) {
    char* real = ::realpath(path.c_str(), nullptr);
    if (real == nullptr) return std::unexpected(os_error(errno, path.string()));
    Path out(real);
    std::free(real);
    return out;
}

namespace {

std::optional<Path> env_dir(const char* key) {
    const char* v = std::getenv(key);
    if (v == nullptr) return std::nullopt;
    Path p(v);
    if (!p.is_absolute()) return std::nullopt;
    return p;
}

} // namespace

std::optional<Path> data_dir(std::string_view app) {
    if (auto xdg = env_dir("XDG_DATA_HOME")) return *xdg / app;
    if (auto h = home()) return *h / ".local" / "share" / app;
    if (auto appdata = env_dir("APPDATA")) return *appdata / app;
    return std::nullopt;
}

bool is_executable(const Path& file) {
    struct stat st {};
    return ::stat(file.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0;
}

std::optional<Path> which_in(const Path& program, std::optional<std::string_view> path_var, std::optional<std::string_view> pathext) {
    if (program.empty()) return std::nullopt;
    const auto parts = std::distance(program.begin(), program.end());
    if (parts > 1 || program.has_root_directory()) return first_executable(program, pathext, false);
    if (!path_var) return std::nullopt;
#ifdef _WIN32
    constexpr char sep = ';';
#else
    constexpr char sep = ':';
#endif
    for (auto part : *path_var | std::views::split(sep)) {
        std::string_view dir(part.begin(), part.end());
        if (dir.empty()) continue;
        if (auto found = first_executable(Path(dir) / program, pathext, true)) return found;
    }
    return std::nullopt;
}

std::optional<Path> which(const Path& program) { return which_in(program, env_view("PATH"), env_view("PATHEXT")); }

Path resolve(const Path& program, std::optional<std::string_view> path_var) {
    auto found = which_in(program, path_var ? path_var : env_view("PATH"), env_view("PATHEXT"));
    return found ? *found : program;
}

bool is_path_var(std::string_view name) noexcept {
#ifdef _WIN32
    return name.size() == 4 && std::ranges::equal(name, std::string_view("PATH"),
                                                   [](char a, char b) { return std::toupper(a) == b; });
#else
    return name == "PATH";
#endif
}

Result<> write_executable(const Path& path, std::string_view contents) {
    auto sh = Process::spawn({.program = "/bin/sh",
                              .args = {"-c", R"(cat > "$1" && chmod 755 "$1")", "sh", path.string()},
                              .in = Stdio::pipe, .out = Stdio::null, .err = Stdio::null});
    if (!sh) return std::unexpected(sh.error());
    auto wrote = sh->write(contents);
    sh->close_in();
    auto exit = sh->wait();
    if (!exit) return std::unexpected(exit.error());
    if (!wrote) return fail(wrote.error().code, "writing " + path.string() + ": " + wrote.error().msg);
    if (!exit->ok()) return fail(Errc::io, "writing " + path.string() + " failed: " + exit->to_string());
    return {};
}

} // namespace fs

namespace gitignore {

namespace stdfs = std::filesystem;

struct Gitignore::Rule {
    std::regex re;
    bool whitelist = false;
    bool only_dir = false;
};

namespace {

void escape_into(std::string& re, char c) {
    if (std::string_view(R"(\^$.|?*+()[]{})").find(c) != std::string_view::npos) re += '\\';
    re += c;
}

// globset's translation with `literal_separator(true)` and `backslash_escape(true)`:
// `*`/`?` stay within a component; `**` spans components only as a whole component.
std::optional<std::string> glob_to_regex(std::string_view g) {
    std::string re = "^";
    std::size_t i = 0;
    while (i < g.size()) {
        const char c = g[i];
        if (c == '*' && i + 1 < g.size() && g[i + 1] == '*') {
            const bool at_start = i == 0 || g[i - 1] == '/';
            const bool at_end = i + 2 == g.size() || g[i + 2] == '/';
            if (at_start && at_end) {
                if (i == 0 && i + 2 == g.size()) {
                    re += ".*";
                    i += 2;
                } else if (i == 0) {
                    re += "(?:.*/)?"; // `**/` prefix
                    i += 3;
                } else if (i + 2 == g.size()) {
                    re += ".*"; // `/**` suffix; the `/` is already in `re`
                    i += 2;
                } else {
                    re += "(?:.*/)?"; // `/**/` infix; the leading `/` is already in `re`
                    i += 3;
                }
                continue;
            }
            re += "[^/]*[^/]*";
            i += 2;
            continue;
        }
        if (c == '*') {
            re += "[^/]*";
        } else if (c == '?') {
            re += "[^/]";
        } else if (c == '\\') {
            if (i + 1 < g.size()) escape_into(re, g[++i]);
            else escape_into(re, '\\');
        } else if (c == '[') {
            std::size_t j = i + 1;
            bool negated = false;
            if (j < g.size() && (g[j] == '!' || g[j] == '^')) {
                negated = true;
                ++j;
            }
            std::string cls;
            bool first = true;
            for (; j < g.size() && (first || g[j] != ']'); ++j, first = false) {
                if (g[j] == '-' && !first && j + 1 < g.size() && g[j + 1] != ']') {
                    cls += '-';
                } else {
                    if (std::string_view(R"(\]^[-)").find(g[j]) != std::string_view::npos) cls += '\\';
                    cls += g[j];
                }
            }
            if (j >= g.size()) return std::nullopt; // unclosed class
            re += negated ? "[^/" + cls + "]" : "[" + cls + "]";
            i = j;
        } else {
            escape_into(re, c);
        }
        ++i;
    }
    re += "$";
    return re;
}

// The `/`-joined path of `path` relative to `root`, or `path` itself when not under it.
std::string candidate_of(const Path& root, const Path& path) {
    Path rel = path;
    if (path.is_absolute() && !root.empty()) {
        auto [ri, pi] = std::mismatch(root.begin(), root.end(), path.begin(), path.end());
        if (ri == root.end() || (ri->empty() && std::next(ri) == root.end())) {
            rel.clear();
            for (; pi != path.end(); ++pi) rel /= *pi;
        }
    }
    std::string out = rel.generic_string();
    while (out.starts_with("./")) out.erase(0, 2);
    return out;
}

} // namespace

Gitignore Gitignore::parse(Path root, std::string_view text) {
    Gitignore gi;
    gi.root_ = std::move(root);
    std::size_t pos = 0;
    while (pos <= text.size()) {
        auto nl = text.find('\n', pos);
        auto line = text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        pos = nl == std::string_view::npos ? text.size() + 1 : nl + 1;
        if (line.starts_with('#')) continue;
        if (!line.ends_with("\\ ")) {
            while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.remove_suffix(1);
        }
        if (line.empty()) continue;
        Rule rule;
        bool absolute = false;
        if (line.starts_with("\\!") || line.starts_with("\\#")) {
            line.remove_prefix(1);
            absolute = line.starts_with('/');
        } else {
            if (line.starts_with('!')) {
                rule.whitelist = true;
                line.remove_prefix(1);
            }
            if (line.starts_with('/')) {
                line.remove_prefix(1);
                absolute = true;
            }
        }
        if (line.ends_with('/')) {
            rule.only_dir = true;
            line.remove_suffix(1);
            if (line.ends_with('\\')) line.remove_suffix(1);
        }
        std::string actual(line);
        if (!absolute && actual.find('/') == std::string::npos && !(actual.starts_with("**/") || actual == "**"))
            actual = "**/" + actual;
        if (actual.ends_with("/**")) actual += "/*";
        auto re = glob_to_regex(actual);
        if (!re) continue;
        try {
            rule.re = std::regex(*re, std::regex::ECMAScript | std::regex::optimize);
        } catch (const std::regex_error&) {
            continue;
        }
        gi.rules_.push_back(std::make_shared<const Rule>(std::move(rule)));
    }
    return gi;
}

Gitignore Gitignore::from_file(Path root, const Path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        Gitignore gi;
        gi.root_ = std::move(root);
        return gi;
    }
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    return parse(std::move(root), text);
}

Match Gitignore::matched(const Path& path, bool is_dir) const {
    if (rules_.empty()) return Match::none;
    const auto candidate = candidate_of(root_, path);
    for (auto it = rules_.rbegin(); it != rules_.rend(); ++it) {
        const auto& rule = **it;
        if (rule.only_dir && !is_dir) continue;
        if (std::regex_match(candidate, rule.re)) return rule.whitelist ? Match::whitelist : Match::ignore;
    }
    return Match::none;
}

Matcher::Level Matcher::load(const Path& dir) {
    std::error_code ec;
    return {Gitignore::from_file(dir, dir / ".ignore"), Gitignore::from_file(dir, dir / ".gitignore"),
            stdfs::exists(dir / ".git", ec)};
}

Matcher Matcher::for_dir(const Path& dir_in) {
    std::error_code ec;
    auto dir = stdfs::absolute(dir_in, ec);
    if (ec) dir = dir_in;
    dir = dir.lexically_normal();
    if (!dir.has_filename() && dir.has_relative_path()) dir = dir.parent_path();
    std::vector<Path> chain;
    for (auto p = dir;; p = p.parent_path()) {
        chain.push_back(p);
        if (!p.has_relative_path()) break;
    }
    Matcher m;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) m.levels_.push_back(load(*it));
    // The innermost repository's `.git/info/exclude`.
    for (const auto& p : chain)
        if (stdfs::exists(p / ".git", ec)) {
            m.exclude_ = Gitignore::from_file(p, p / ".git" / "info" / "exclude");
            break;
        }
    return m;
}

Matcher Matcher::descend(const Path& child) const {
    Matcher m = *this;
    m.levels_.push_back(load(child));
    if (m.levels_.back().has_git) m.exclude_ = Gitignore::from_file(child, child / ".git" / "info" / "exclude");
    return m;
}

Match Matcher::matched(const Path& path, bool is_dir) const {
    Match m_ignore = Match::none, m_git = Match::none;
    bool saw_git = false;
    for (auto it = levels_.rbegin(); it != levels_.rend(); ++it) {
        if (m_ignore == Match::none) m_ignore = it->ignore.matched(path, is_dir);
        if (!saw_git && m_git == Match::none) m_git = it->git.matched(path, is_dir);
        saw_git = saw_git || it->has_git;
    }
    if (m_ignore != Match::none) return m_ignore;
    if (m_git != Match::none) return m_git;
    return exclude_.matched(path, is_dir);
}

std::expected<std::vector<Entry>, Error> list_dir(const Path& dir) {
    std::error_code ec;
    stdfs::directory_iterator it(dir, ec);
    if (ec) return std::unexpected(os_error(ec.value(), dir.string()));
    const auto matcher = Matcher::for_dir(dir);
    std::vector<Entry> out;
    for (stdfs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) break;
        const auto& entry = *it;
        auto name = entry.path().filename().string();
        if (name == ".git") continue;
        std::error_code type_ec;
        const bool is_dir = entry.is_symlink(type_ec) ? stdfs::is_directory(entry.path(), type_ec) : entry.is_directory(type_ec);
        if (matcher.is_ignored(stdfs::absolute(entry.path(), type_ec), is_dir)) continue;
        out.push_back({std::move(name), is_dir});
    }
    return out;
}

} // namespace gitignore

} // namespace loa::runtime
