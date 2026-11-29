#pragma once

// OpenCode's `opencode export` JSON document: import feeds the same mapper as live events;
// export restores native fields kept on the DOM as x-oc attributes and ext elements.

#include <filesystem>
#include <vector>

#include "../kit.hpp"
#include "loa/runtime/json.hpp"

namespace loa::harness::opencode {

[[nodiscard]] loa::Result<loa::runtime::json::Value> export_value(const loa::core::Dom& dom);

[[nodiscard]] Result<> import(const std::filesystem::path& path, core::PatchSink& sink);
[[nodiscard]] Result<> export_(const core::Dom& dom, const std::filesystem::path& out);

} // namespace loa::harness::opencode
