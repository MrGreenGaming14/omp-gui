#pragma once

#include <iosfwd>
#include <string_view>

#include "loa/contracts/harness.hpp"

namespace loa::harness::codex::rollout {

// Import a Codex JSONL rollout into an empty sink; node identifies its owner.
[[nodiscard]] loa::contracts::Result<> import(std::istream& input, loa::core::PatchSink& sink, std::string_view node);
// Export a session DOM as Codex JSONL, preserving imported lines and extensions.
[[nodiscard]] loa::contracts::Result<> export_(const loa::core::Dom& dom, std::ostream& output);

struct CodexNative {
    [[nodiscard]] static loa::contracts::Result<> import(std::istream& input, loa::core::PatchSink& sink, std::string_view node) {
        return rollout::import(input, sink, node);
    }
    [[nodiscard]] static loa::contracts::Result<> export_(const loa::core::Dom& dom, std::ostream& output) {
        return rollout::export_(dom, output);
    }
};

} // namespace loa::harness::codex::rollout
