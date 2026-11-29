#pragma once

// Copies workspaces through the stub as tar archives when the provider mounts no host directory.
// Git administration files stay on the host. Every member name of an archive from the guest is
// checked before anything is unpacked, so an archive the host can't take changes nothing.

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/sandbox/channel.hpp"

namespace loa::sandbox {

class StubClient;

namespace sync {

// Uploads all but the Git data to an empty stub root (the guest needs `sh`, `cat` and `tar`). Blocking.
[[nodiscard]] Result<> copy_in(const StubClient& client, const std::filesystem::path& workspace);
// Replaces `workspace`, but for its Git data, with the stub root. Blocking.
[[nodiscard]] Result<> copy_out(const StubClient& client, const std::filesystem::path& workspace);

namespace detail {
// The names no platform takes as a single path component.
[[nodiscard]] Result<> check_name(std::string_view name);
// Why Windows can't hold a file called `name`, if so.
[[nodiscard]] std::optional<std::string_view> windows_name_problem(std::string_view name);
// The checks on one guest directory entry that apply on this host.
[[nodiscard]] Result<> check_guest_name(std::string_view name, bool top);
// Names differing only in case; checked on Windows only.
[[nodiscard]] Result<> check_collisions(const std::vector<std::string>& names, std::string_view dir);
// The checked names of an archive member's path; `./` and a trailing `/` are dropped.
[[nodiscard]] Result<std::vector<std::string>> member_names(std::string_view path);
[[nodiscard]] Result<> check_archive(std::string_view archive);
// Applies an untrusted archive to `workspace` through a staging directory; `.git` never reaches it.
[[nodiscard]] Result<> unpack(const std::filesystem::path& workspace, std::string_view archive);
// The host's tar in `dir` with `input` on its stdin; its stdout.
[[nodiscard]] Result<std::string> tar(const std::filesystem::path& dir, const std::vector<std::string>& args, std::string_view input);
} // namespace detail

} // namespace sync
} // namespace loa::sandbox
