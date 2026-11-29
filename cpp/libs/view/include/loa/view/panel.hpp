#pragma once

// Right panel panes: diff, files, session tree, agents and tools.

#include <compare>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/core/value.hpp"
#include "loa/settings/app/schema.hpp"
#include "loa/view/version.hpp"

namespace loa::view::panel {

using loa::contracts::McpHttp;
using loa::contracts::McpServerSpec;
using loa::contracts::McpStdio;
using loa::contracts::McpTransport;

namespace diff_intent {
LOA_VIEW_RECORD(OpenFile, std::string path);
} // namespace diff_intent

using DiffIntent = std::variant<diff_intent::OpenFile>;

namespace files_intent {
LOA_VIEW_RECORD(Open, std::filesystem::path path);
} // namespace files_intent

using FilesIntent = std::variant<files_intent::Open>;

// A turn element (the target of rewind and fork) and the sequence that inserted it.
LOA_VIEW_RECORD(TurnInfo, loa::core::NodeId node; std::uint64_t seq = 0; std::string first_line);

// A session of a fork family: `forked_at` is the parent's sequence the fork starts after.
LOA_VIEW_RECORD(SessionInfo, std::string id; std::optional<std::string> parent; std::optional<std::uint64_t> forked_at;
                std::string title; std::vector<TurnInfo> turns);

// `Rewind` rewinds `session` to just before `turn`.
namespace session_tree_intent {
LOA_VIEW_RECORD(Rewind, std::string session; loa::core::NodeId turn);
LOA_VIEW_RECORD(Fork, std::string session; loa::core::NodeId turn);
LOA_VIEW_RECORD(Open, std::string session);
} // namespace session_tree_intent

using SessionTreeIntent = std::variant<session_tree_intent::Rewind, session_tree_intent::Fork, session_tree_intent::Open>;

// `DetachTranscript` shows a read-only copy (library session id or native session file);
// `Cancel` stops a running job, `id` being the harness's job id when known.
namespace agents_intent {
LOA_VIEW_RECORD(OpenSubagent, std::string job);
LOA_VIEW_RECORD(DetachTranscript, std::string transcript);
LOA_VIEW_RECORD(Cancel, loa::core::NodeId node; std::optional<std::string> id);
} // namespace agents_intent

using AgentsIntent = std::variant<agents_intent::OpenSubagent, agents_intent::DetachTranscript, agents_intent::Cancel>;

// Readiness of one part a tool depends on (e.g. one sandbox provider).
enum class DetailState : std::uint8_t { Ready, NotConfigured, Unavailable };

LOA_VIEW_RECORD(ToolDetail, std::string label; DetailState state = DetailState::Ready; std::string text);

LOA_VIEW_RECORD(ToolInfo, std::string name; std::string description; std::vector<ToolDetail> details);

// A harness or app tool, or an MCP tool scoped to its server.
namespace tool_id {
struct Builtin {
    std::string name;
    friend auto operator<=>(const Builtin&, const Builtin&) = default;
};
struct Mcp {
    std::string server;
    std::string tool;
    friend auto operator<=>(const Mcp&, const Mcp&) = default;
};
} // namespace tool_id

struct ToolId {
    std::variant<tool_id::Builtin, tool_id::Mcp> value;

    [[nodiscard]] static ToolId builtin(std::string name) { return {tool_id::Builtin{std::move(name)}}; }
    [[nodiscard]] static ToolId mcp(std::string server, std::string tool) {
        return {tool_id::Mcp{std::move(server), std::move(tool)}};
    }

    // The tool's own name, without its server.
    [[nodiscard]] const std::string& name() const noexcept {
        if (const auto* b = get_if<tool_id::Builtin>(&value)) return b->name;
        return std::get<tool_id::Mcp>(value).tool;
    }

    friend bool operator==(const ToolId&, const ToolId&) = default;
    friend auto operator<=>(const ToolId&, const ToolId&) = default;
};

enum class BuiltinGroup : std::uint8_t { Harness, App };

// `harness_note` shows instead of the harness's tools, e.g. while they load.
LOA_VIEW_RECORD(BuiltinTools, std::string harness; std::vector<ToolInfo> harness_tools; std::vector<ToolInfo> app_tools;
                std::optional<std::string> harness_note);

namespace server_status {
LOA_VIEW_RECORD(Running);
LOA_VIEW_RECORD(Starting);
LOA_VIEW_RECORD(Stopped);
LOA_VIEW_RECORD(Error, std::string message);
} // namespace server_status

using ServerStatus = std::variant<server_status::Running, server_status::Starting, server_status::Stopped,
                                  server_status::Error>;

// App hosted servers (`remote`) can't be removed and have no run controls.
enum class ServerKind : std::uint8_t { External, Surface, AppHosted };

LOA_VIEW_RECORD(McpServer, std::string name; McpTransport transport; ServerStatus status;
                ServerKind kind = ServerKind::External; std::vector<ToolInfo> tools);

LOA_VIEW_RECORD(ProjectRef, std::string id; std::string name);

enum class ImportSource : std::uint8_t { Claude, Cursor, Codex };

// `.claude`, `.cursor`, `.codex`.
[[nodiscard]] std::string_view label(ImportSource source) noexcept;

// A server definition found in another tool's config file.
LOA_VIEW_RECORD(ImportCandidate, ImportSource source = ImportSource::Claude; std::string path; McpServerSpec server);

namespace import_outcome {
LOA_VIEW_RECORD(Imported);
LOA_VIEW_RECORD(Skipped, std::string reason);
LOA_VIEW_RECORD(Failed, std::string message);
} // namespace import_outcome

using ImportOutcome = std::variant<import_outcome::Imported, import_outcome::Skipped, import_outcome::Failed>;

// An SSH host of the `remote` server: its ssh config `alias` and its config entry (with its limits).
LOA_VIEW_RECORD(RemoteHost, std::string alias; loa::settings::app::RemoteHost entry);

enum class AuditAction : std::uint8_t { Read, List, Write, Edit, Command, Terminal };

// `read`, `list`, `write`, `edit`, `command`, `terminal`.
[[nodiscard]] std::string_view label(AuditAction action) noexcept;

// `when` formatted by the app, `detail` a path or command, `outcome` `ok`, `denied`, ...
LOA_VIEW_RECORD(AuditRow, std::string when; std::string session; AuditAction action = AuditAction::Read; std::string detail;
                std::string outcome);

enum class PromptKind : std::uint8_t { HostKey, Approval };

// A question from the `remote` server waiting for the user.
LOA_VIEW_RECORD(RemotePrompt, std::uint64_t id = 0; PromptKind kind = PromptKind::HostKey; std::string title; std::string body);

enum class PromptAnswer : std::uint8_t { Trust, Reject, AllowOnce, AllowSession, Deny };

// One clause of a peer's grant that allows tools.
namespace tool_rule {
LOA_VIEW_RECORD(All);
LOA_VIEW_RECORD(AllBuiltin);
LOA_VIEW_RECORD(Server, std::string name);
LOA_VIEW_RECORD(Tool, ToolId id);
} // namespace tool_rule

struct ToolRule {
    std::variant<tool_rule::All, tool_rule::AllBuiltin, tool_rule::Server, tool_rule::Tool> value;

    [[nodiscard]] bool allows(const ToolId& tool) const noexcept;

    friend bool operator==(const ToolRule&, const ToolRule&) = default;
};

// A peer and its grant's tool clauses; anything no rule allows is denied.
struct PeerTools {
    std::string key;
    std::string name;
    std::vector<ToolRule> rules;

    [[nodiscard]] bool allows(const ToolId& tool) const noexcept;

    friend bool operator==(const PeerTools&, const PeerTools&) = default;
};

enum class ServerAction : std::uint8_t { Start, Stop, Restart, Remove };

// The app answers through the page's setters (disabled tools, imports, hosts, audit).
// `SaveHostLimits` carries the host's entry; only its limit fields are saved.
namespace tools_intent {
LOA_VIEW_RECORD(ProjectSelected, std::string project);
LOA_VIEW_RECORD(SetToolsEnabled, std::string project; std::vector<ToolId> tools; bool enabled = false);
LOA_VIEW_RECORD(Server, std::string name; ServerAction action = ServerAction::Start);
LOA_VIEW_RECORD(AddServer, McpServerSpec server);
LOA_VIEW_RECORD(AddHost, RemoteHost host);
LOA_VIEW_RECORD(SaveHostLimits, std::string host; loa::settings::app::RemoteHost limits);
LOA_VIEW_RECORD(ImportServers, std::vector<ImportCandidate> candidates);
LOA_VIEW_RECORD(AnswerPrompt, std::uint64_t id = 0; PromptAnswer answer = PromptAnswer::Reject);
LOA_VIEW_RECORD(ScanImports);
LOA_VIEW_RECORD(ImportSshHosts);
LOA_VIEW_RECORD(RemoveHost, std::string host);
LOA_VIEW_RECORD(OpenTerminal, std::string host);
LOA_VIEW_RECORD(LoadAudit, std::string host);
} // namespace tools_intent

using ToolsIntent =
    std::variant<tools_intent::ProjectSelected, tools_intent::SetToolsEnabled, tools_intent::Server,
                 tools_intent::AddServer, tools_intent::AddHost, tools_intent::SaveHostLimits,
                 tools_intent::ImportServers, tools_intent::AnswerPrompt, tools_intent::ScanImports,
                 tools_intent::ImportSshHosts, tools_intent::RemoveHost, tools_intent::OpenTerminal,
                 tools_intent::LoadAudit>;

} // namespace loa::view::panel

namespace loa::view::panel::port {

LOA_VIEW_RECORD(Entry, std::string name; bool is_dir = false);

// How the files tree reads directories.
class FileSystem {
  public:
    virtual ~FileSystem() = default;
    // The direct children of `dir`, already filtered; the tree sorts them. The error is shown under the directory.
    [[nodiscard]] virtual std::expected<std::vector<Entry>, std::string> list(const std::filesystem::path& dir) const = 0;
};

} // namespace loa::view::panel::port
