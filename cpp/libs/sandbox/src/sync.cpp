// Workspaces: tar copies through the stub for copied sandboxes, and isolated checkouts whose
// changes come back as a patch. No Git command here changes the source index, HEAD or work tree.

#include <archive.h>
#include <archive_entry.h>

#include <atomic>
#include <cctype>
#include <format>
#include <map>
#include <set>

#include "loa/runtime/exec.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/proc.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/text_utf8.hpp"
#include "loa/runtime/time.hpp"
#include "proto.hpp"

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace loa::sandbox {

namespace {

#ifdef _WIN32
constexpr bool WINDOWS = true;
#else
constexpr bool WINDOWS = false;
#endif

// Archive bytes per request, well under the frame limit.
constexpr std::size_t PART = 16u << 20;
// Where the archive collects in the stub root until it is unpacked.
constexpr std::string_view ARCHIVE = ".loa-sandbox-in.tar";
const std::vector<std::string> PACK{"-cf", "-", "--exclude=./.git", "."};

std::unexpected<Error> invalid(std::string msg) { return fail(Errc::invalid_argument, "isolation: " + std::move(msg)); }

std::unexpected<Error> os(const std::error_code& ec, const fs::path& what) { return fail(Errc::io, what.string() + ": " + ec.message()); }

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// `program args` in `dir`: its stdout, or its stderr as the error.
Result<std::string> output(const fs::path& dir, std::vector<std::string> args, std::string_view input = {}, std::string program = "git") {
    auto out = runtime::run({.program = program, .args = args, .cwd = dir}, input);
    if (!out) return std::unexpected(out.error());
    if (out->status.ok()) return std::move(out->out);
    std::string joined;
    for (const auto& a : args) joined += " " + a;
    return invalid(std::format("{}{}: {}", program, joined, wire::lossy(out->err, true)));
}

// Removes a file, symlink or directory tree; a missing path is fine.
Result<> remove_entry(const fs::path& path) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec || !fs::exists(status)) return {};
    if (fs::is_directory(status)) fs::remove_all(path, ec);
    else fs::remove(path, ec);
    if (ec) return os(ec, path);
    return {};
}

// Why Windows can't hold a file called `name`, if so.
std::optional<std::string_view> windows_problem(std::string_view name) {
    if (name.find(':') != std::string_view::npos) return "contains ':' (a drive or stream)";
    for (const char ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7f || std::string_view("<>\"|?*").find(ch) != std::string_view::npos) return "contains a character Windows does not allow";
    }
    if (name.ends_with('.') || name.ends_with(' ')) return "ends with a dot or a space";
    // `CON.txt` and `CON .txt` name the device too.
    auto stem = name.substr(0, name.find('.'));
    while (stem.ends_with(' ')) stem.remove_suffix(1);
    const auto s = lower(stem);
    for (std::string_view device : {"con", "prn", "aux", "nul", "conin$", "conout$"}) {
        if (s == device) return "is a reserved device name";
    }
    if ((s.starts_with("com") || s.starts_with("lpt")) && s.size() == 4 && s[3] >= '1' && s[3] <= '9') return "is a reserved device name";
    if (lower(name) == "git~1") return "is the short name of .git";
    return std::nullopt;
}

// The checked names of an archive member's path; `./` and a trailing `/` are dropped.
Result<std::vector<std::string>> member_names(std::string_view path) {
    if (!runtime::text::valid_utf8(path)) return invalid("non-UTF8 workspace path: " + wire::lossy(path));
    while (path.ends_with('/')) path.remove_suffix(1);
    if (path.starts_with("./")) path.remove_prefix(2);
    std::vector<std::string> names;
    for (std::size_t start = 0; !path.empty() && path != "." && start <= path.size();) {
        const auto name = path.substr(start, path.find('/', start) - start);
        if (name.empty() || name == "." || name == ".." || name.find_first_of(std::string_view("\\\0", 2)) != std::string_view::npos)
            return invalid(std::format("invalid directory entry: \"{}\"", name));
        names.emplace_back(name);
        start += name.size() + 1;
    }
    return names;
}

// Every member name of a guest archive, checked for this host, before anything is unpacked.
Result<> check_archive(std::string_view archive) {
    std::unique_ptr<struct archive, decltype(&archive_read_free)> reader(archive_read_new(), archive_read_free);
    archive_read_support_format_tar(reader.get());
    archive_read_support_format_gnutar(reader.get());
    const auto unreadable = [&] { return fail(Errc::io, archive_error_string(reader.get()) ? archive_error_string(reader.get()) : "unreadable archive"); };
    if (archive_read_open_memory(reader.get(), archive.data(), archive.size()) != ARCHIVE_OK) return unreadable();
    std::map<std::string, std::map<std::string, std::string>> folded; // Windows: per directory, folded name -> spelling
    archive_entry* entry = nullptr;
    for (int r; (r = archive_read_next_header(reader.get(), &entry)) != ARCHIVE_EOF;) {
        if (r < ARCHIVE_WARN) return unreadable();
        const char* raw = archive_entry_pathname(entry);
        auto names = member_names(raw ? raw : "");
        if (!names) return std::unexpected(names.error());
        const auto type = archive_entry_filetype(entry);
        if (const char* link = archive_entry_hardlink(entry)) {
            if (auto target = member_names(link); !target) return std::unexpected(target.error());
        } else if (type == AE_IFLNK && WINDOWS) {
            return invalid(std::format("guest symlink {} can't be copied to Windows; replace it with a regular file or remove it", raw));
        } else if (type != AE_IFREG && type != AE_IFDIR && type != AE_IFLNK) {
            return invalid(std::format("unsupported stub entry: {}", raw));
        }
        if (!WINDOWS) continue;
        std::string dir;
        for (std::size_t depth = 0; depth < names->size(); ++depth) {
            const auto& name = (*names)[depth];
            if (auto problem = windows_problem(name)) return invalid(std::format("guest entry \"{}\" can't be copied to Windows: it {}", name, *problem));
            // The checkout's own `.git` is never replaced, whatever case the guest uses.
            if (lower(name) == ".git" && !(depth == 0 && name == ".git")) return invalid(std::format("guest entry \"{}\" would replace .git", name));
            const auto [it, added] = folded[dir].try_emplace(lower(name), name);
            if (!added && it->second != name)
                return invalid(std::format("guest entries of {} differ only in case (\"{}\"); Windows can't hold both", dir.empty() ? "." : dir, name));
            dir += (depth ? "/" : "") + name;
        }
    }
    return {};
}

// Applies an untrusted archive to `workspace` through a staging directory; `.git` never reaches it.
Result<> unpack(const fs::path& workspace, std::string_view archive) {
    if (auto r = check_archive(archive); !r) return r;
    auto staging = runtime::TempDir::create(workspace);
    if (!staging) return std::unexpected(staging.error());
    if (auto r = output(staging->path(), {"-xf", "-", "--no-same-owner"}, archive, "tar"); !r) return std::unexpected(r.error());
    std::set<std::string> kept{".git", staging->path().filename().string()};
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(staging->path(), ec)) {
        const auto name = entry.path().filename().string();
        if (name == ".git") continue;
        const auto target = workspace / name;
        if (auto r = remove_entry(target); !r) return r;
        fs::rename(entry.path(), target, ec);
        if (ec) return os(ec, target);
        kept.insert(name);
    }
    std::vector<fs::path> stale;
    for (const auto& entry : fs::directory_iterator(workspace, ec)) {
        if (!kept.contains(entry.path().filename().string())) stale.push_back(entry.path());
    }
    if (ec) return os(ec, workspace);
    for (const auto& path : stale) {
        if (auto r = remove_entry(path); !r) return r;
    }
    return {};
}

} // namespace

Result<> copy_in(const Client& client, const fs::path& workspace) {
    auto archive = output(workspace, PACK, {}, "tar");
    if (!archive) return std::unexpected(archive.error());
    std::string_view rest = *archive;
    for (std::size_t index = 0; !rest.empty(); ++index) {
        auto exec = ExecRequest::shell(std::format("cat {} \"$1\"", index == 0 ? ">" : ">>"), {std::string(ARCHIVE)});
        exec.stdin_data = std::string(rest.substr(0, PART));
        rest.remove_prefix(exec.stdin_data->size());
        if (auto r = client.run(std::move(exec)); !r) return std::unexpected(r.error());
    }
    if (auto r = client.run(ExecRequest::shell(R"(tar -xf "$1" && rm -f "$1")", {std::string(ARCHIVE)})); !r) return std::unexpected(r.error());
    return {};
}

Result<> copy_out(const Client& client, const fs::path& workspace) {
    ExecRequest exec{{"tar"}};
    exec.argv.insert(exec.argv.end(), PACK.begin(), PACK.end());
    auto archive = client.run(std::move(exec));
    if (!archive) return std::unexpected(archive.error());
    return unpack(workspace, *archive);
}

// ---- isolated checkouts ----

namespace {

std::atomic<std::uint64_t> NEXT{0};

Result<fs::path> toplevel(const fs::path& dir) {
    auto out = output(dir, {"rev-parse", "--show-toplevel"});
    if (!out) return std::unexpected(out.error());
    return runtime::fs::canonicalize(wire::lossy(*out, true));
}

// Replaces `dst` with a copy of `src` (a file, symlink or directory tree).
Result<> copy_entry(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    const auto status = fs::symlink_status(src, ec);
    if (ec) return os(ec, src);
    if (auto r = remove_entry(dst); !r) return r;
    fs::create_directories(dst.parent_path(), ec);
    if (fs::is_symlink(status)) fs::create_symlink(fs::read_symlink(src, ec), dst, ec);
    else if (fs::is_directory(status)) {
        fs::create_directory(dst, ec);
        for (const auto& entry : fs::directory_iterator(src, ec)) {
            if (auto r = copy_entry(entry.path(), dst / entry.path().filename()); !r) return r;
        }
    } else if (fs::is_regular_file(status)) {
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        if (!ec) fs::permissions(dst, status.permissions(), ec);
    } else {
        return invalid("unsupported workspace entry: " + src.string());
    }
    if (ec) return os(ec, dst);
    return {};
}

// Overlays the tracked and untracked source files onto the clean checkout; files Git lists but
// the source deleted are removed from it.
Result<> overlay(const fs::path& source, const fs::path& checkout) {
    auto files = output(source, {"ls-files", "--cached", "--others", "--exclude-standard", "-z"});
    if (!files) return std::unexpected(files.error());
    for (std::string_view rest = *files; !rest.empty();) {
        const auto path = rest.substr(0, rest.find('\0'));
        rest.remove_prefix(std::min(rest.size(), path.size() + 1));
        if (path.empty()) continue;
        std::error_code ec;
        const bool exists = fs::exists(fs::symlink_status(source / path, ec));
        if (auto r = exists ? copy_entry(source / path, checkout / path) : remove_entry(checkout / path); !r) return r;
    }
    return {};
}

// Makes the checkout `name` of `repo` and returns its root; an installed ovnfs is authoritative
// (its failure must not degrade to another mechanism) and never used on Windows.
Result<fs::path> make_checkout(const fs::path& repo, const std::string& name, std::string& backend) {
#if defined(LOA_SANDBOX_OVNFS) && !defined(_WIN32)
    if (runtime::exec::which("ovnfs")) {
        backend = "ovnfs";
        auto out = output(repo, {"new", "--name", name}, {}, "ovnfs");
        if (!out) return std::unexpected(out.error());
        fs::path root = wire::lossy(*out, true);
        std::error_code ec;
        if (fs::is_directory(root, ec)) return root;
        (void)output(repo, {"rm", name}, {}, "ovnfs");
        return invalid("ovnfs returned no checkout directory");
    }
#endif
    const auto dst = fs::temp_directory_path() / name;
    backend = "git worktree";
    auto made = output(repo, {"worktree", "add", "--detach", "--", dst.string(), "HEAD"});
    if (made) return dst;
    // A clone has a private Git directory, so it can be made where a linked worktree can't.
    backend = "git clone";
    if (auto cloned = output(fs::temp_directory_path(), {"clone", "--no-hardlinks", "--", repo.string(), dst.string()}); !cloned)
        return std::unexpected(cloned.error());
    return dst;
}

} // namespace

std::string_view checkout_backend() {
#if defined(LOA_SANDBOX_OVNFS) && !defined(_WIN32)
    if (runtime::exec::which("ovnfs")) return "ovnfs";
#endif
    return "git worktree";
}

Result<std::unique_ptr<Checkout>> Checkout::create(const fs::path& workspace) {
    auto source = runtime::fs::canonicalize(workspace);
    if (!source) return std::unexpected(source.error());
    auto repo = toplevel(*source);
    if (!repo) return std::unexpected(repo.error());
    const auto relative = source->lexically_relative(*repo);
    if (relative.empty() || *relative.begin() == "..") return invalid("prefix not found");
    auto c = std::make_unique<Checkout>();
    c->repo = *repo;
    c->name = std::format("loa-sandbox-{}-{:x}-{}", ::getpid(), runtime::time::now_ms(), NEXT.fetch_add(1));
    auto root = make_checkout(c->repo, c->name, c->backend);
    if (!root) return std::unexpected(root.error());
    c->root = *root;
    c->dir = relative == "." ? *root : *root / relative;
    if (auto r = overlay(c->repo, c->root); !r) return std::unexpected(r.error());
    if (auto r = output(c->root, {"add", "-A", "--", "."}); !r) return std::unexpected(r.error());
    auto tree = output(c->root, {"write-tree"});
    if (!tree) return std::unexpected(tree.error());
    c->baseline = wire::lossy(*tree, true);
    return c;
}

Checkout::~Checkout() {
    std::error_code ec;
    if (root.empty() || !fs::exists(root, ec)) return;
    if (backend == "ovnfs") (void)output(repo, {"rm", name}, {}, "ovnfs");
    else if (backend == "git worktree") (void)output(repo, {"worktree", "remove", "--force", "--", root.string()});
    else fs::remove_all(root, ec);
}

Result<std::string> Checkout::patch() const {
    if (auto added = output(root, {"add", "-A", "--", "."}); !added) return std::unexpected(added.error());
    return output(root, {"diff", "--cached", "--binary", "--no-ext-diff", baseline, "--"});
}

Result<> apply_patch(const fs::path& workspace, std::string_view patch) {
    auto root = toplevel(workspace);
    if (!root) return std::unexpected(root.error());
    if (auto r = output(*root, {"apply", "--check", "--binary", "-"}, patch); !r) return std::unexpected(r.error());
    if (auto r = output(*root, {"apply", "--binary", "-"}, patch); !r) return std::unexpected(r.error());
    return {};
}

std::vector<PatchFile> patch_files(std::string_view patch) {
    std::vector<PatchFile> files;
    bool in_hunk = false;
    while (!patch.empty()) {
        auto line = patch.substr(0, patch.find('\n'));
        patch.remove_prefix(std::min(patch.size(), line.size() + 1));
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.starts_with("diff --git ")) {
            // `a/<path> b/<path>`; the new name is what the change produces.
            const auto header = line.substr(11);
            const auto split = header.rfind(" b/");
            files.push_back(PatchFile{std::string(split == std::string_view::npos ? header : header.substr(split + 3))});
            in_hunk = false;
        } else if (!files.empty()) {
            auto& file = files.back();
            if (line.starts_with("@@")) in_hunk = true;
            else if (line == "GIT binary patch" || (line.starts_with("Binary files ") && line.ends_with(" differ"))) file.binary = true;
            else if (in_hunk && line.starts_with('+')) ++file.added;
            else if (in_hunk && line.starts_with('-')) ++file.removed;
        }
    }
    return files;
}

} // namespace loa::sandbox
