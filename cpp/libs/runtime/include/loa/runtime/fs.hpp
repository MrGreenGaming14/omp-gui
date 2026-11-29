#pragma once

// Files and directories: atomic writes, snapshots, confinement, well-known dirs, temp files,
// executable lookup and gitignore-aware listing.

#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/runtime/error.hpp"

namespace loa::runtime {

namespace json {
class Value;
}

// An OS error number as `loa::Error`: "<what>: <strerror> (os error N)", coded by errno.
[[nodiscard]] Error os_error(int err, const std::string& what);

// A file created with mode 0600 and a random `.tmpXXXXXX` name; closed and
// unlinked on destruction unless persisted.
class TempFile {
  public:
    // In `dir`, or the system temp directory when empty.
    [[nodiscard]] static std::expected<TempFile, Error> create(const std::filesystem::path& dir = {});

    TempFile(TempFile&& other) noexcept;
    TempFile& operator=(TempFile&& other) noexcept;
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    ~TempFile();

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    // The open read/write descriptor; owned by this object.
    [[nodiscard]] int fd() const noexcept { return fd_; }

    [[nodiscard]] std::expected<void, Error> write_all(std::string_view bytes);
    [[nodiscard]] std::expected<void, Error> sync();
    // Renames the file to `target` (replacing it) and closes it; nothing is removed afterwards.
    [[nodiscard]] std::expected<void, Error> persist(const std::filesystem::path& target);

  private:
    TempFile(int fd, std::filesystem::path path) noexcept : fd_(fd), path_(std::move(path)) {}
    void reset() noexcept;

    int fd_ = -1;
    std::filesystem::path path_;
};

// A directory created with mode 0700; removed recursively on destruction.
class TempDir {
  public:
    // In `dir`, or the system temp directory when empty.
    [[nodiscard]] static std::expected<TempDir, Error> create(const std::filesystem::path& dir = {});

    TempDir(TempDir&& other) noexcept;
    TempDir& operator=(TempDir&& other) noexcept;
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir();

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    explicit TempDir(std::filesystem::path path) noexcept : path_(std::move(path)) {}
    void reset() noexcept;

    std::filesystem::path path_;
};

namespace fs {
using Path = std::filesystem::path;

// Replaces `path` with `bytes` via a temp file in the same directory, fsync, rename and
// directory fsync. A symlinked `path` keeps its link; `mode` or else the existing file's
// permissions apply (a new file without `mode` gets 0600).
[[nodiscard]] std::expected<void, Error> write_atomic(const Path& path, std::string_view bytes, std::optional<unsigned> mode = {});

// `write_atomic` of `v` as pretty JSON (two-space indent, like serde_json).
[[nodiscard]] std::expected<void, Error> write_json_atomic(const Path& path, const json::Value& v);

// The file's bytes, or none when it does not exist.
[[nodiscard]] std::expected<std::optional<std::string>, Error> read_optional(const Path& path);

// Makes a rename in `dir` durable.
[[nodiscard]] std::expected<void, Error> sync_dir(const Path& dir);

// What a file held when loaded, so a save can refuse to clobber someone else's change.
class Snapshot {
  public:
    [[nodiscard]] static std::expected<Snapshot, Error> load(const Path& path);

    [[nodiscard]] const Path& path() const noexcept { return path_; }
    // The bytes seen at load or last save; none when the file was missing.
    [[nodiscard]] const std::optional<std::string>& contents() const noexcept { return original_; }

    // Writes `bytes` and returns true when the file still holds what was seen; false (no write) otherwise.
    [[nodiscard]] std::expected<bool, Error> save(std::string_view bytes);

  private:
    Snapshot(Path path, std::optional<std::string> original) : path_(std::move(path)), original_(std::move(original)) {}

    Path path_;
    std::optional<std::string> original_;
};

// `rel` under `root`, refusing `..`, absolute parts and symlinks that lead outside `root`
// (`ErrorCode::permission_denied`).
[[nodiscard]] std::expected<Path, Error> confine(const Path& root, const Path& rel);

// `$HOME` when set and non-empty, else the passwd entry's home directory.
[[nodiscard]] std::optional<Path> home();

// `realpath`.
[[nodiscard]] std::expected<Path, Error> canonicalize(const Path& path);

// `$XDG_DATA_HOME/<app>`, else `~/.local/share/<app>`, else `%APPDATA%\<app>`. Not created.
// Relative `XDG_DATA_HOME`/`APPDATA` values are ignored.
[[nodiscard]] std::optional<Path> data_dir(std::string_view app);

// Whether `file` is a regular file with an execute bit (Windows: exists with an extension).
[[nodiscard]] bool is_executable(const Path& file);
// `which` with the `PATH` value passed in: a bare name is searched in every non-empty entry,
// a path with separators is checked as given. `pathext` only matters on Windows.
[[nodiscard]] std::optional<Path> which_in(const Path& program, std::optional<std::string_view> path_var,
                                           std::optional<std::string_view> pathext = std::nullopt);
// `which_in` with the process `PATH` and `PATHEXT`.
[[nodiscard]] std::optional<Path> which(const Path& program);
// What `which_in(path_var or PATH)` resolves, else `program` unchanged so a spawn fails with its usual error.
[[nodiscard]] Path resolve(const Path& program, std::optional<std::string_view> path_var = std::nullopt);
// Whether the environment variable `name` is `PATH`: case-insensitive on Windows, exact elsewhere.
[[nodiscard]] bool is_path_var(std::string_view name) noexcept;
// Writes `contents` to `path` with mode 0755 through `/bin/sh`, never holding it open for writing
// in this process (children forked meanwhile would make it `ETXTBSY`).
[[nodiscard]] Result<> write_executable(const Path& path, std::string_view contents);

} // namespace fs

namespace gitignore {
using Path = std::filesystem::path;

enum class Match { none, ignore, whitelist };

// The rules of one ignore file, matched relative to `root` (the file's directory).
class Gitignore {
  public:
    Gitignore() = default;
    // Lines that fail to compile (an unclosed `[`) are skipped, as `ignore` does.
    [[nodiscard]] static Gitignore parse(Path root, std::string_view text);
    // An empty matcher when `file` is missing or unreadable.
    [[nodiscard]] static Gitignore from_file(Path root, const Path& file);

    [[nodiscard]] const Path& root() const noexcept { return root_; }
    [[nodiscard]] bool empty() const noexcept { return rules_.empty(); }

    // `path` is absolute under `root` or relative to it.
    [[nodiscard]] Match matched(const Path& path, bool is_dir) const;

    struct Rule;

  private:
    Path root_;
    std::vector<std::shared_ptr<const Rule>> rules_;
};

// The `.ignore` and `.gitignore` files of a directory and its ancestors (gitignores stop
// at the enclosing repository, the first ancestor holding `.git`, whose
// `.git/info/exclude` also applies). `.ignore` matches take precedence over gitignore ones.
class Matcher {
  public:
    // Loads the files of `dir` and every ancestor.
    [[nodiscard]] static Matcher for_dir(const Path& dir);
    // This matcher plus the files of `child`, a subdirectory of the deepest directory.
    [[nodiscard]] Matcher descend(const Path& child) const;

    [[nodiscard]] Match matched(const Path& path, bool is_dir) const;
    [[nodiscard]] bool is_ignored(const Path& path, bool is_dir) const { return matched(path, is_dir) == Match::ignore; }

  private:
    struct Level {
        Gitignore ignore;
        Gitignore git;
        bool has_git = false;
    };
    static Level load(const Path& dir);

    // Outermost first.
    std::vector<Level> levels_;
    Gitignore exclude_;
};

struct Entry {
    std::string name;
    bool is_dir = false;
    friend bool operator==(const Entry&, const Entry&) = default;
};

// The direct children of `dir` that the ignore files of `dir` and its ancestors keep,
// dotfiles included and `.git` hidden, in directory order. A symlink counts as a directory
// when it points at one.
[[nodiscard]] std::expected<std::vector<Entry>, Error> list_dir(const Path& dir);
} // namespace gitignore

} // namespace loa::runtime
