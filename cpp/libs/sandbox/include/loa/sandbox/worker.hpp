#pragma once

// The worker session of a `sandbox_task`. It runs on the host through a harness `Adapter`, so
// its model calls, API keys and journal never leave the host; it gets no file or exec tools of
// its own and no MCP servers, only the `sandbox_*` tools, each one request to the stub.

#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "loa/contracts/tools.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/sink.hpp"
#include "loa/sandbox/client.hpp"

namespace loa::sandbox {

struct SandboxTaskArgs;

// Tools of the harness itself that act on the host, switched off for a worker.
inline constexpr std::array<std::string_view, 19> HOST_TOOLS_TO_DISABLE{
    "bash", "read", "write", "edit", "grep", "find", "glob", "ast_grep", "ast_edit", "eval",
    "lsp",  "debug", "browser", "computer", "task", "fetch", "notebook", "ssh", "ask"};

// Where a worker's session is journaled (the app backs it with the session library).
class WorkerJournal {
  public:
    virtual ~WorkerJournal() = default;
    // The sink of a new, empty session.
    [[nodiscard]] virtual Result<std::shared_ptr<core::PatchSink>> open(std::string_view session_id) const = 0;
};

// The text of the last assistant message that isn't thinking.
[[nodiscard]] std::optional<std::string> final_message(const core::Dom& dom);

// `sandbox_bash`, `sandbox_read`, `sandbox_write` and `sandbox_list`, answered by the stub behind `client`.
[[nodiscard]] std::shared_ptr<contracts::ToolSet> sandbox_tools(const std::shared_ptr<const StubClient>& client);

// Runs the worker session `session_id` to the end of its first turn and returns its final
// message. The worker keeps `templ`'s host side settings, gets `tools` in place of host tools
// and MCP servers, runs its harness in the empty `harness_cwd`, and answers its own pending
// approvals `allow_once`.
[[nodiscard]] contracts::Awaitable<Result<std::optional<std::string>>> run_worker(
    const contracts::Adapter& adapter, const contracts::SessionConfig& templ, const WorkerJournal& journal,
    std::shared_ptr<contracts::ToolSet> tools, std::string session_id, std::filesystem::path harness_cwd,
    SandboxTaskArgs args);

} // namespace loa::sandbox
