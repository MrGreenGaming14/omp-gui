#pragma once

// Commands the host writes to omp's stdin (camelCase on the wire, per `rpc.md`) and the typed
// results some of them return. Only the commands the app sends are modelled.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "../../kit.hpp"

namespace loa::harness::omp::rpc {

using Json = loa::runtime::json::Value;
template <typename T = loa::runtime::json::Value>
using RpcResult = loa::Result<T>;

// `{"type":"image","data":<base64>,"mimeType":…}`.
struct ImageContent {
    std::string data;
    std::string mime_type;
    friend bool operator==(const ImageContent&, const ImageContent&) = default;
};

enum class StreamingBehavior { Steer, FollowUp };
enum class SubagentLevel { Off, Progress, Events };
// `Delta` updates carry only the delta, which keeps token streaming cheap.
enum class MessageUpdates { Full, Delta };
enum class TodoStatus { Pending, InProgress, Completed, Abandoned };

struct TodoItem {
    std::string content;
    TodoStatus status = TodoStatus::Pending;
    friend bool operator==(const TodoItem&, const TodoItem&) = default;
};

// A tool the host serves; omp calls it back with `host_tool_call`.
struct HostToolDefinition {
    std::string name;
    std::optional<std::string> label;
    std::string description;
    Json parameters; // JSON Schema
    std::optional<bool> hidden;
    std::optional<std::string> load_mode; // `essential` or `discoverable`
    friend bool operator==(const HostToolDefinition&, const HostToolDefinition&) = default;
};

// One struct per command; `type` is its wire name. The client adds the `id`.
namespace command {
#define LOA_OMP_COMMAND(Name, wire, ...)                                                                \
    struct Name {                                                                                     \
        static constexpr std::string_view type = wire;                                                \
        __VA_ARGS__                                                                                   \
        friend bool operator==(const Name&, const Name&) = default;                                   \
    }
LOA_OMP_COMMAND(Prompt, "prompt", std::string message; std::vector<ImageContent> images;
                std::optional<StreamingBehavior> streaming_behavior;);
LOA_OMP_COMMAND(Steer, "steer", std::string message;);
LOA_OMP_COMMAND(Abort, "abort");
LOA_OMP_COMMAND(NewSession, "new_session");
// Withdraws queued user input and aborts, atomically.
LOA_OMP_COMMAND(AbortAndRestoreQueue, "abort_and_restore_queue");
LOA_OMP_COMMAND(NegotiateProtocol, "negotiate_protocol", std::uint32_t protocol_version = 0;);
LOA_OMP_COMMAND(GetState, "get_state");
LOA_OMP_COMMAND(GetEntries, "get_entries");
LOA_OMP_COMMAND(GetSubagents, "get_subagents");
LOA_OMP_COMMAND(GetSubagentMessages, "get_subagent_messages", std::string subagent_id; std::uint64_t from_byte = 0;);
LOA_OMP_COMMAND(SteerSubagent, "steer_subagent", std::string subagent_id; std::string message;);
LOA_OMP_COMMAND(SetAskDialog, "set_ask_dialog", bool enabled = false;);
LOA_OMP_COMMAND(SetHostTools, "set_host_tools", std::vector<HostToolDefinition> tools;);
LOA_OMP_COMMAND(SetSubagentSubscription, "set_subagent_subscription", SubagentLevel level = SubagentLevel::Off;);
// `events == nullopt` (written as `null`) forwards every event type.
LOA_OMP_COMMAND(SetEventFilter, "set_event_filter", std::optional<std::vector<std::string>> events;
                std::optional<MessageUpdates> message_updates;);
LOA_OMP_COMMAND(SetModel, "set_model", std::string provider; std::string model_id;);
LOA_OMP_COMMAND(GetAvailableModels, "get_available_models");
// `inherit`, `off`, `minimal`, `low`, `medium`, `high`, `xhigh` or `max`.
LOA_OMP_COMMAND(SetThinkingLevel, "set_thinking_level", std::string level;);
LOA_OMP_COMMAND(Compact, "compact", std::optional<std::string> custom_instructions;);
LOA_OMP_COMMAND(Fork, "fork", std::optional<std::string> entry_id;);
LOA_OMP_COMMAND(GetLoginProviders, "get_login_providers");
LOA_OMP_COMMAND(Login, "login", std::string provider_id;);
LOA_OMP_COMMAND(GetLogoutAccounts, "get_logout_accounts", std::string provider_id;);
LOA_OMP_COMMAND(Logout, "logout", std::string provider_id; std::int64_t credential_id = 0;);
#undef LOA_OMP_COMMAND
} // namespace command

using Command = std::variant<command::Prompt, command::Steer, command::Abort, command::NewSession,
                             command::AbortAndRestoreQueue, command::NegotiateProtocol, command::GetState,
                             command::GetEntries, command::GetSubagents, command::GetSubagentMessages,
                             command::SteerSubagent, command::SetAskDialog, command::SetHostTools,
                             command::SetSubagentSubscription, command::SetEventFilter, command::SetModel,
                             command::GetAvailableModels, command::SetThinkingLevel, command::Compact, command::Fork,
                             command::GetLoginProviders, command::Login, command::GetLogoutAccounts, command::Logout>;

// The command frame without its id: `{"type":"get_state",…}`, fields in declaration order.
[[nodiscard]] Json to_json(const Command& command);
[[nodiscard]] Json to_json(const HostToolDefinition& tool);
[[nodiscard]] Json to_json(const ImageContent& image);

struct Subagent {
    std::string id;
    std::string status;
    friend bool operator==(const Subagent&, const Subagent&) = default;
};

struct SubagentList {
    std::vector<Subagent> subagents;
    friend bool operator==(const SubagentList&, const SubagentList&) = default;
};

struct SubagentMessages {
    std::uint64_t next_byte = 0;
    bool reset = false;
    std::vector<Json> entries;
    friend bool operator==(const SubagentMessages&, const SubagentMessages&) = default;
};

// The `ready` frame omp writes before anything else.
struct Ready {
    std::optional<std::uint32_t> protocol_version; // absent on old servers (v1)
    std::optional<std::vector<std::uint32_t>> supported_protocol_versions;
    bool supports_bash_exclude_from_context = false;

    // Protocol versions omp accepts. Servers that predate negotiation speak v1 only.
    [[nodiscard]] std::vector<std::uint32_t> offered_versions() const;
    friend bool operator==(const Ready&, const Ready&) = default;
};

// `data` of a `prompt` response; `agent_invoked == false`: no `prompt_result` follows.
struct PromptAck {
    std::optional<bool> agent_invoked;
    friend bool operator==(const PromptAck&, const PromptAck&) = default;
};

struct ModelInfo {
    std::string id;
    std::string name;
    std::string provider;
    bool reasoning = false;
    loa::runtime::json::Object extra; // everything else omp reports, in wire order

    [[nodiscard]] std::string selector() const { return provider + "/" + id; }
    friend bool operator==(const ModelInfo&, const ModelInfo&) = default;
};

struct ModelList {
    std::vector<ModelInfo> models;
    friend bool operator==(const ModelList&, const ModelList&) = default;
};

struct CompactionResult {
    std::string summary;
    std::optional<std::int64_t> tokens_before;
    loa::runtime::json::Object extra;
    friend bool operator==(const CompactionResult&, const CompactionResult&) = default;
};

// `data` of `get_state`. Fields the client doesn't name stay in `extra`.
struct SessionState {
    std::optional<ModelInfo> model;
    std::optional<std::string> thinking_level;
    bool is_streaming = false;
    std::optional<std::string> session_file;
    std::string session_id;
    loa::runtime::json::Object extra;
    friend bool operator==(const SessionState&, const SessionState&) = default;
};

struct CancellationResult {
    bool cancelled = false;
    friend bool operator==(const CancellationResult&, const CancellationResult&) = default;
};

// Decodes a response `data` (or another frame) as `T`, as serde would; failures are `RpcError::Json`.
template <typename T>
[[nodiscard]] RpcResult<T> decode_as(const Json& data);

template <> RpcResult<Json> decode_as<Json>(const Json& data);
template <> RpcResult<SubagentList> decode_as<SubagentList>(const Json& data);
template <> RpcResult<SubagentMessages> decode_as<SubagentMessages>(const Json& data);
template <> RpcResult<Ready> decode_as<Ready>(const Json& data);
template <> RpcResult<PromptAck> decode_as<PromptAck>(const Json& data);
template <> RpcResult<ModelInfo> decode_as<ModelInfo>(const Json& data);
template <> RpcResult<ModelList> decode_as<ModelList>(const Json& data);
template <> RpcResult<CompactionResult> decode_as<CompactionResult>(const Json& data);
template <> RpcResult<SessionState> decode_as<SessionState>(const Json& data);
template <> RpcResult<CancellationResult> decode_as<CancellationResult>(const Json& data);

} // namespace loa::harness::omp::rpc
