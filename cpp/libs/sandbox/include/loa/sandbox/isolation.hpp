#pragma once

// Isolated checkouts and their changes relative to the opening snapshot. A checkout is a `git
// worktree`, a clone where worktrees can't be made, or (with `LOA_SANDBOX_OVNFS`) an installed
// ovnfs. No Git command here changes the source index, HEAD or working tree.

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/sandbox/channel.hpp"

namespace loa::sandbox {

struct CheckoutBackend;

// The isolation `IsolatedCheckout::create` uses on this machine.
[[nodiscard]] std::string_view backend_name();

// An isolated checkout, removed when destroyed.
class IsolatedCheckout {
  public:
    [[nodiscard]] static Result<IsolatedCheckout> create(const std::filesystem::path& workspace);

    IsolatedCheckout(IsolatedCheckout&& other) noexcept
        : repo_(std::move(other.repo_)), name_(std::move(other.name_)), root_(std::move(other.root_)), path_(std::move(other.path_)),
          baseline_(std::move(other.baseline_)), backend_(std::exchange(other.backend_, nullptr)) {}
    IsolatedCheckout& operator=(IsolatedCheckout&&) = delete;
    ~IsolatedCheckout();

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    // A binary capable unified Git patch of unstaged, staged and new files since it was made.
    [[nodiscard]] Result<std::string> patch() const;

  private:
    IsolatedCheckout() = default;
    [[nodiscard]] Result<std::string> stage(const std::vector<std::string>& args) const;

    std::filesystem::path repo_;
    std::string name_;
    std::filesystem::path root_;
    std::filesystem::path path_;
    std::string baseline_;
    const CheckoutBackend* backend_ = nullptr;
};

// Applies a patch from `IsolatedCheckout::patch` to the repository that holds `workspace`,
// checking the whole patch first so one that doesn't apply cleanly changes nothing.
[[nodiscard]] Result<> apply_patch(const std::filesystem::path& workspace, std::string_view patch);

struct PatchFile {
    std::string path;
    std::size_t added = 0;
    std::size_t removed = 0;
    bool binary = false;
    friend bool operator==(const PatchFile&, const PatchFile&) = default;
};

// The files of a unified Git patch with their added and removed line counts.
[[nodiscard]] std::vector<PatchFile> patch_files(std::string_view patch);

namespace detail {
// Removes a file, symlink or directory tree; a missing path is fine.
[[nodiscard]] Result<> remove_entry(const std::filesystem::path& path);
} // namespace detail

} // namespace loa::sandbox
