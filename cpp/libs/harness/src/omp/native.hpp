#pragma once

// omp's JSONL session files. Import maps the active path (leaf = last entry, walked up by
// `parentId`) onto the DOM and keeps every entry's exact line, so export reproduces the file:
// elements standing for an entry carry the line in `x-omp-entry` and its position in
// `x-omp-line`, `<ext harness="omp">` holds other lines as text, entries off the active path
// become `<ext type="branch">`. Old files are migrated to version 3 like omp does; malformed
// lines are skipped. DOM content added after an import is appended as new entries.

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../kit.hpp"

namespace loa::harness::omp::native {

// Root attribute naming the native file a session resumes from.
inline constexpr std::string_view X_SESSION_FILE = "x-omp-session-file";

// Reads an omp session file into the empty `sink`; `node` owns the session.
[[nodiscard]] loa::Result<> import(const std::filesystem::path& path, loa::core::PatchSink& sink,
                                              std::string_view node);
[[nodiscard]] loa::Result<> import_str(std::string_view text, loa::core::PatchSink& sink,
                                                  std::string_view node);
[[nodiscard]] loa::Result<std::string> export_string(const loa::core::Dom& dom);

// Text of a message `content`: the string, or the text blocks joined by newlines.
[[nodiscard]] std::string content_text(const loa::runtime::json::Value* content);

// Sessions under `~/.omp/agent/sessions/<project>/*.jsonl`, titled by a leading `title` line.
[[nodiscard]] std::vector<contracts::NativeSession> discover(const std::filesystem::path& home);
[[nodiscard]] Result<> export_file(const core::Dom& dom, const std::filesystem::path& out);

} // namespace loa::harness::omp::native
