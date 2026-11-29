#pragma once

// Private: Claude Code transcripts (`~/.claude/projects/<project>/<id>.jsonl` plus side directories).

#include "../kit.hpp"

namespace loa::harness::claude {

inline constexpr std::string_view HARNESS = "claude-code";

namespace native {
[[nodiscard]] Result<> import(const std::filesystem::path& path, core::PatchSink& sink);
[[nodiscard]] Result<> export_(const core::Dom& dom, const std::filesystem::path& out);
} // namespace native

} // namespace loa::harness::claude
