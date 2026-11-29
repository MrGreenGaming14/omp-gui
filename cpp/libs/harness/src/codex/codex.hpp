#pragma once

// Private: Codex rollout files (`~/.codex/sessions/YYYY/MM/DD/rollout-*.jsonl`).

#include <iosfwd>

#include "../kit.hpp"

namespace loa::harness::codex {

inline constexpr std::string_view HARNESS = "codex";

namespace rollout {
// Imports a rollout into an empty sink; `node` identifies its owner.
[[nodiscard]] Result<> import(std::istream& input, core::PatchSink& sink, std::string_view node);
// Exports a session as a rollout, keeping imported lines and extensions.
[[nodiscard]] Result<> export_(const core::Dom& dom, std::ostream& output);
} // namespace rollout

} // namespace loa::harness::codex
