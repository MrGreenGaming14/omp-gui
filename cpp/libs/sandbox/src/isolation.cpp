#include "loa/sandbox/isolation.hpp"

#include <unistd.h>

#include <atomic>
#include <format>
#include <system_error>

#include "loa/runtime/exec.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/time.hpp"
#include "process.hpp"

namespace loa::sandbox {

namespace fs = std::filesystem;

// Makes the checkout `name` of `repo` (returning its root) and removes it.
struct CheckoutBackend {
    std::string_view name;
    Result<fs::path> (*create)(const fs::path& repo, std::string_view name);
    Result<> (*remove)(const fs::path& repo, std::string_view name, const fs::path& checkout);
};

namespace {

std::atomic<std::uint64_t> NEXT{0};

Result<> io(const std::error_code& ec, std::string_view what) {
    if (!ec) return {};
    return std::unexpected(error::os(what, ec.value()));
}

// Runs `program args` in `dir` and returns its stdout, or fails with its stderr.
Result<std::string> output(const fs::path& dir, std::vector<std::string> args, std::string program = "git") {
    const detail::Spawn spec{program, std::move(args), dir};
    auto out = detail::run(spec);
    if (!out) return std::unexpected(out.error());
    if (!out->success()) {
        std::string joined;
        for (const auto& a : spec.args) joined += (joined.empty() ? "" : " ") + a;
        return std::unexpected(error::isolation(std::format("{} {}: {}", program, joined, detail::lossy_trim(out->err))));
    }
    return std::move(out->out);
}

Result<fs::path> toplevel(const fs::path& dir) {
    auto out = output(dir, {"rev-parse", "--show-toplevel"});
    if (!out) return std::unexpected(out.error());
    while (!out->empty() && std::string_view(" \t\r\n").find(out->back()) != std::string_view::npos) out->pop_back();
    return runtime::fs::canonicalize(*out);
}

Result<fs::path> worktree_create(const fs::path& repo, std::string_view name) {
    auto dst = fs::temp_directory_path() / name;
    if (auto out = output(repo, {"worktree", "add", "--detach", "--", dst.string(), "HEAD"}); !out) return std::unexpected(out.error());
    return dst;
}

Result<> worktree_remove(const fs::path& repo, std::string_view, const fs::path& checkout) {
    if (auto out = output(repo, {"worktree", "remove", "--force", "--", checkout.string()}); !out) return std::unexpected(out.error());
    return {};
}

// A clone has a private Git directory, so it can be made where a linked worktree can't.
Result<fs::path> clone_create(const fs::path& repo, std::string_view name) {
    auto dst = fs::temp_directory_path() / name;
    auto out = output(fs::temp_directory_path(), {"clone", "--no-hardlinks", "--", repo.string(), dst.string()});
    if (!out) return std::unexpected(out.error());
    return dst;
}

Result<> clone_remove(const fs::path&, std::string_view, const fs::path& checkout) {
    std::error_code ec;
    fs::remove_all(checkout, ec);
    return io(ec, checkout.string());
}

constexpr CheckoutBackend WORKTREE{"git worktree", worktree_create, worktree_remove};
constexpr CheckoutBackend CLONE{"git clone", clone_create, clone_remove};

#ifdef LOA_SANDBOX_OVNFS
Result<> ovnfs_remove(const fs::path& repo, std::string_view name, const fs::path&) {
    if (auto out = output(repo, {"rm", std::string(name)}, "ovnfs"); !out) return std::unexpected(out.error());
    return {};
}

Result<fs::path> ovnfs_create(const fs::path& repo, std::string_view name) {
    auto out = output(repo, {"new", "--name", std::string(name)}, "ovnfs");
    if (!out) return std::unexpected(out.error());
    fs::path root = detail::lossy_trim(*out);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        (void)ovnfs_remove(repo, name, root);
        return std::unexpected(error::isolation("ovnfs returned no checkout directory"));
    }
    return root;
}

constexpr CheckoutBackend OVNFS{"ovnfs", ovnfs_create, ovnfs_remove};
#endif

// The backends to try, in order. An installed ovnfs is authoritative: its failure must not
// silently degrade to another isolation mechanism. ovnfs is a Linux filesystem: Windows always
// isolates with a worktree.
std::vector<const CheckoutBackend*> backends() {
#if defined(LOA_SANDBOX_OVNFS) && !defined(_WIN32)
    if (runtime::exec::which("ovnfs")) return {&OVNFS};
#endif
    return {&WORKTREE, &CLONE};
}

// Replaces `dst` with a copy of `src` (a file, symlink or directory tree).
Result<> copy_entry(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    const auto status = fs::symlink_status(src, ec);
    if (auto r = io(ec, src.string()); !r) return r;
    if (auto r = detail::remove_entry(dst); !r) return r;
    if (dst.has_parent_path()) {
        fs::create_directories(dst.parent_path(), ec);
        if (auto r = io(ec, dst.parent_path().string()); !r) return r;
    }
    if (fs::is_symlink(status)) {
        const auto target = fs::read_symlink(src, ec);
        if (auto r = io(ec, src.string()); !r) return r;
        fs::create_symlink(target, dst, ec);
        return io(ec, dst.string());
    }
    if (fs::is_directory(status)) {
        fs::create_directory(dst, ec);
        if (auto r = io(ec, dst.string()); !r) return r;
        for (const auto& entry : fs::directory_iterator(src, ec)) {
            if (auto r = copy_entry(entry.path(), dst / entry.path().filename()); !r) return r;
        }
        return io(ec, src.string());
    }
    if (!fs::is_regular_file(status)) return std::unexpected(error::isolation("unsupported workspace entry: " + src.string()));
    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (auto r = io(ec, dst.string()); !r) return r;
    fs::permissions(dst, status.permissions(), ec);
    return io(ec, dst.string());
}

// Overlays the tracked and untracked source files onto the clean checkout; files Git lists but
// the source deleted are removed from it.
Result<> overlay(const fs::path& source, const fs::path& checkout) {
    auto files = output(source, {"ls-files", "--cached", "--others", "--exclude-standard", "-z"});
    if (!files) return std::unexpected(files.error());
    std::string_view rest = *files;
    while (!rest.empty()) {
        const auto end = rest.find('\0');
        const auto path = rest.substr(0, end);
        rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
        if (path.empty()) continue;
        std::error_code ec;
        const bool exists = fs::exists(fs::symlink_status(source / path, ec));
        if (auto r = exists ? copy_entry(source / path, checkout / path) : detail::remove_entry(checkout / path); !r) return r;
    }
    return {};
}

} // namespace

Result<> detail::remove_entry(const fs::path& path) {
    std::error_code ec;
    const auto status = fs::symlink_status(path, ec);
    if (ec || !fs::exists(status)) return {};
    if (fs::is_directory(status)) fs::remove_all(path, ec);
    else fs::remove(path, ec);
    return io(ec, path.string());
}

std::string_view backend_name() { return backends().front()->name; }

IsolatedCheckout::~IsolatedCheckout() {
    std::error_code ec;
    if (backend_ && fs::exists(root_, ec)) (void)backend_->remove(repo_, name_, root_);
}

Result<IsolatedCheckout> IsolatedCheckout::create(const fs::path& workspace) {
    auto source = runtime::fs::canonicalize(workspace);
    if (!source) return std::unexpected(source.error());
    auto repo = toplevel(*source);
    if (!repo) return std::unexpected(repo.error());
    const auto relative = source->lexically_relative(*repo);
    if (relative.empty() || *relative.begin() == "..") return std::unexpected(error::isolation("prefix not found"));
    const auto name = std::format("loa-sandbox-{}-{:x}-{}", ::getpid(), runtime::time::now_ms(), NEXT.fetch_add(1));
    loa::Error failure = error::isolation("no checkout backend");
    for (const auto* backend : backends()) {
        auto root = backend->create(*repo, name);
        if (!root) {
            failure = root.error();
            continue;
        }
        IsolatedCheckout checkout;
        checkout.path_ = relative == "." ? *root : *root / relative;
        checkout.root_ = *root;
        checkout.repo_ = *repo;
        checkout.name_ = name;
        checkout.backend_ = backend;
        if (auto r = overlay(checkout.repo_, checkout.root_); !r) return std::unexpected(r.error());
        auto tree = checkout.stage({"write-tree"});
        if (!tree) return std::unexpected(tree.error());
        checkout.baseline_ = detail::lossy_trim(*tree);
        return checkout;
    }
    return std::unexpected(failure);
}

Result<std::string> IsolatedCheckout::stage(const std::vector<std::string>& args) const {
    if (auto added = output(root_, {"add", "-A", "--", "."}); !added) return std::unexpected(added.error());
    return output(root_, args);
}

Result<std::string> IsolatedCheckout::patch() const { return stage({"diff", "--cached", "--binary", "--no-ext-diff", baseline_, "--"}); }

Result<> apply_patch(const fs::path& workspace, std::string_view patch) {
    auto root = toplevel(workspace);
    if (!root) return std::unexpected(root.error());
    for (const bool check : {true, false}) {
        std::vector<std::string> args{"apply"};
        if (check) args.emplace_back("--check");
        args.insert(args.end(), {"--binary", "-"});
        auto out = detail::run(detail::Spawn{"git", std::move(args), *root}, patch);
        if (!out) return std::unexpected(out.error());
        if (!out->success()) return std::unexpected(error::isolation("git apply: " + detail::lossy_trim(out->err)));
    }
    return {};
}

std::vector<PatchFile> patch_files(std::string_view patch) {
    std::vector<PatchFile> files;
    bool in_hunk = false;
    while (!patch.empty()) {
        // Rust `str::lines`: split on `\n`, dropping a trailing `\r`.
        const auto end = patch.find('\n');
        auto line = patch.substr(0, end);
        patch.remove_prefix(end == std::string_view::npos ? patch.size() : end + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.starts_with("diff --git ")) {
            // `a/<path> b/<path>`; the new name is what the change produces.
            auto header = line.substr(11);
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
