#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace loa::sandbox {

// Concrete (no wildcard, not negated) `Host` aliases of `config` and its includes (followed
// to depth 16, relative to `config`'s directory), lowercased, deduplicated, in file order.
[[nodiscard]] std::vector<std::string> ssh_aliases(const std::filesystem::path& config);

} // namespace loa::sandbox
