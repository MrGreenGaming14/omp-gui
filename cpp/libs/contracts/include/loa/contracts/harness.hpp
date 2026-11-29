#pragma once

// Harness value types: what a session is started with, the commands it takes, what a harness
// can do, and how its process is launched. Behaviour lives in `loa::harness`.

#include <chrono>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/contracts/tools.hpp"
#include "loa/core/dom.hpp"
#include "loa/runtime/proc.hpp"

namespace loa::contracts {

struct McpStdio {
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    friend bool operator==(const McpStdio&, const McpStdio&) = default;
};
struct McpHttp {
    std::string url;
    std::map<std::string, std::string> headers;
    friend bool operator==(const McpHttp&, const McpHttp&) = default;
};
using McpTransport = std::variant<McpStdio, McpHttp>;
struct McpServerSpec {
    std::string name;
    McpTransport transport;
    friend bool operator==(const McpServerSpec&, const McpServerSpec&) = default;
};

// Everything needed to start or attach a session.
struct SessionConfig {
    std::string session_id; // `<session id>`
    std::string node;       // owner node key, `<session node>`
    std::filesystem::path cwd;
    std::optional<std::string> project;
    std::optional<std::string> model;
    std::optional<std::string> model_role;
    std::optional<std::string> effort;
    std::optional<core::SessionMode> mode;
    // Harness-specific approval mode (omp `--approval-mode`); empty keeps the harness's.
    std::optional<std::string> approval_mode;
    // Project context, delivered as the harness supports it.
    std::optional<std::string> context;
    // Extra system instructions (omp `--append-system-prompt`; omp2 refuses them).
    std::optional<std::string> instructions;
    std::vector<McpServerSpec> mcp_servers;
    std::vector<ToolSpec> host_tools;
    std::vector<std::string> disabled_tools;
    std::map<std::string, std::string> env;
    // Executable to run instead of the one on `PATH`.
    std::optional<std::filesystem::path> executable;
    // Written on the root at start: the session this one continues (forks without native support,
    // compactions) and the parent patch it continues after.
    std::optional<std::string> parent_session;
    std::uint64_t forked_at = 0;
    // The app names the session itself (forks, rewinds), so harness titles are ignored.
    bool named = false;
};

enum class Mode { start, resume, fork };

struct Attachment {
    std::filesystem::path path;
    std::optional<std::string> mime;
    friend bool operator==(const Attachment&, const Attachment&) = default;
};

// Commands a running session takes.
struct Prompt {
    std::string text;
    std::vector<Attachment> attachments;
    std::string by; // `<message by>`
    friend bool operator==(const Prompt&, const Prompt&) = default;
};
struct Interrupt {};
// The response to a waiting `<decision>`.
struct Answer {
    core::NodeId decision;
    // Picked options, typed text, a `core::answer` constant, or one JSON form object.
    std::vector<std::string> values;
    std::optional<std::string> reason; // deny reason, reject feedback, or the edited plan
    std::string by;                    // `<decision by>`
    friend bool operator==(const Answer&, const Answer&) = default;
};
struct SetModel {
    std::string model;
    std::optional<std::string> role; // role to assign; empty sets the session's model
};
struct SetMode {
    core::SessionMode mode;
};
struct SetEffort {
    std::string effort;
};
struct Compact {
    std::optional<std::string> instructions;
};
// Message to running subagent `id` (its `<job id>`).
struct SubagentSend {
    std::string id;
    std::string text;
};
using Command = std::variant<Prompt, Interrupt, Answer, SetModel, SetMode, SetEffort, Compact, SubagentSend>;

// A model the running session can switch to.
struct HarnessModel {
    std::string id; // what `SetModel` takes
    std::string name;
    std::string provider;
    std::vector<std::string> efforts; // lowest first
    friend bool operator==(const HarnessModel&, const HarnessModel&) = default;
};

enum class SessionState { Idle, Running, Waiting, Closed };

// A subagent's conversation as its own `<session>` tree.
struct SubagentTranscript {
    core::Dom dom;
    bool addressable = false; // takes `SubagentSend` now
};

// What a harness supports; the engine answers `unsupported` for the rest.
struct Caps {
    bool interrupt = true, answer = true, set_model = false, set_mode = false, set_effort = false, compact = false,
         subagents = false, list_models = false, fork = false;
    bool plan_mode = false, advisor_rules = false, model_roles = false, queue = false, host_tools = false,
         mcp_servers = false;
};

struct Traits {
    std::span<const std::string_view> approval_modes; // first is the app default
    bool has_roles = false;
    bool server_url = false;
};

struct HarnessMeta {
    std::string_view id, label, icon, program;
    Traits traits;
};

enum class Wire { json_lines, json_rpc, http_sse };

struct Launch {
    runtime::ProcSpec proc;
    Wire wire = Wire::json_lines;
    std::optional<std::string> base_url; // http_sse: where the server listens
    std::vector<std::pair<std::string, std::string>> headers; // http_sse: sent with every request
};

enum class AvailabilityStatus { Ready, NotInstalled, Unreachable, Incompatible, Failed, Unknown };

// Whether a harness can run on this machine, for the harness picker.
struct Availability {
    static constexpr std::chrono::seconds PROBE_TIMEOUT{10};
    AvailabilityStatus status = AvailabilityStatus::Unknown;
    std::optional<std::string> detail; // reason when not ready, else version or address
    std::optional<std::filesystem::path> executable;
    std::optional<std::string> version;

    [[nodiscard]] bool is_ready() const noexcept { return status == AvailabilityStatus::Ready; }
    // `program version_args` probe: NotInstalled when not on PATH, Failed when it doesn't answer.
    [[nodiscard]] static Availability probe(const std::filesystem::path& program,
                                            const std::vector<std::string>& version_args = {"--version"});
    friend bool operator==(const Availability&, const Availability&) = default;
};

} // namespace loa::contracts
