#pragma once

// Frames omp writes to stdout: session events, UI requests and host tool calls.

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "loa/harness/omp/rpc/command.hpp"

#define LOA_OMP_EQ(T) friend bool operator==(const T&, const T&) = default

namespace loa::harness::omp::rpc {

struct HostToolCall {
    std::string id;
    std::string tool_call_id;
    std::string tool_name;
    Json arguments;
    LOA_OMP_EQ(HostToolCall);
};

template <> RpcResult<HostToolCall> decode_as<HostToolCall>(const Json& data);

// A streaming step of an assistant message (`assistantMessageEvent`).
namespace assistant {
struct TextStart { std::uint32_t content_index = 0; LOA_OMP_EQ(TextStart); };
struct TextDelta { std::uint32_t content_index = 0; std::string delta; LOA_OMP_EQ(TextDelta); };
struct TextEnd { std::uint32_t content_index = 0; std::string content; LOA_OMP_EQ(TextEnd); };
struct ThinkingStart { std::uint32_t content_index = 0; LOA_OMP_EQ(ThinkingStart); };
struct ThinkingDelta { std::uint32_t content_index = 0; std::string delta; LOA_OMP_EQ(ThinkingDelta); };
struct ThinkingEnd { std::uint32_t content_index = 0; std::string content; LOA_OMP_EQ(ThinkingEnd); };
// `block` is the tool call shell in `delta` projection mode; `partial` the accumulated message in `full` mode.
struct ToolcallStart {
    std::uint32_t content_index = 0;
    std::optional<Json> block;
    std::optional<Json> partial;
    LOA_OMP_EQ(ToolcallStart);
};
struct ToolcallDelta { std::uint32_t content_index = 0; std::string delta; LOA_OMP_EQ(ToolcallDelta); };
struct ToolcallEnd { std::uint32_t content_index = 0; Json tool_call; LOA_OMP_EQ(ToolcallEnd); };
struct Done { std::string reason; LOA_OMP_EQ(Done); };
struct Error { std::string reason; LOA_OMP_EQ(Error); };
struct Other { LOA_OMP_EQ(Other); };
} // namespace assistant

using AssistantEvent = std::variant<assistant::TextStart, assistant::TextDelta, assistant::TextEnd,
                                    assistant::ThinkingStart, assistant::ThinkingDelta, assistant::ThinkingEnd,
                                    assistant::ToolcallStart, assistant::ToolcallDelta, assistant::ToolcallEnd,
                                    assistant::Done, assistant::Error, assistant::Other>;

enum class PromptStatus { Completed, Aborted, Error };

struct PromptError {
    std::string message;
    std::optional<std::string> provider;
    std::optional<std::string> model;
    bool retryable = false;
    std::optional<std::string> code;
    LOA_OMP_EQ(PromptError);
};

enum class SubagentStatus { Started, Completed, Failed, Aborted };

struct SubagentLifecycle {
    std::string id;
    std::string agent;
    std::optional<std::string> description;
    SubagentStatus status = SubagentStatus::Started;
    std::optional<std::string> session_file;
    LOA_OMP_EQ(SubagentLifecycle);
};

struct SubagentProgress {
    std::optional<std::int64_t> index;
    std::string agent;
    std::string task;
    std::optional<std::string> parent_tool_call_id;
    Json progress;
    std::optional<std::string> session_file;
    LOA_OMP_EQ(SubagentProgress);
};

// Session events tagged by their `type`; `SubagentLifecycle` and `SubagentProgress` (the
// `payload` of their frames) are alternatives of `Event` as well.
namespace event {
struct AgentStart { LOA_OMP_EQ(AgentStart); };
struct TurnStart { LOA_OMP_EQ(TurnStart); };
struct MessageStart { Json message; std::optional<std::string> message_id; LOA_OMP_EQ(MessageStart); };
struct MessageUpdate {
    std::string role; // of the accumulated `message`
    AssistantEvent event;
    std::optional<std::string> message_id;
    LOA_OMP_EQ(MessageUpdate);
};
struct MessageEnd { Json message; std::optional<std::string> message_id; LOA_OMP_EQ(MessageEnd); };
struct ToolExecutionStart {
    std::string tool_call_id;
    std::string tool_name;
    std::optional<Json> args;
    std::optional<std::string> intent;
    LOA_OMP_EQ(ToolExecutionStart);
};
struct ToolExecutionUpdate {
    std::string tool_call_id;
    std::string tool_name;
    std::optional<Json> args;
    std::optional<Json> partial_result;
    LOA_OMP_EQ(ToolExecutionUpdate);
};
struct ToolExecutionEnd {
    std::string tool_call_id;
    std::string tool_name;
    std::optional<Json> result;
    bool is_error = false;
    LOA_OMP_EQ(ToolExecutionEnd);
};
// `auto_compaction_end` or `manual_compaction_end`.
struct CompactionEnd {
    std::optional<CompactionResult> result;
    bool aborted = false;
    bool skipped = false;
    std::optional<std::string> error_message;
    LOA_OMP_EQ(CompactionEnd);
};
struct ThinkingLevelChanged { std::optional<std::string> thinking_level; LOA_OMP_EQ(ThinkingLevelChanged); };
struct TodoReminder { std::vector<TodoItem> todos; LOA_OMP_EQ(TodoReminder); };
struct TodoAutoClear { LOA_OMP_EQ(TodoAutoClear); };
struct Notice {
    std::string level;
    std::string message;
    std::optional<std::string> source;
    LOA_OMP_EQ(Notice);
};
struct PromptResult {
    std::optional<std::string> id;
    bool agent_invoked = false;
    PromptStatus status = PromptStatus::Completed;
    std::optional<PromptError> error;
    bool session_settled = false;
    LOA_OMP_EQ(PromptResult);
};
struct SessionSettled { LOA_OMP_EQ(SessionSettled); };
struct ConfigUpdate {
    std::optional<ModelInfo> model;
    std::optional<std::string> thinking_level;
    LOA_OMP_EQ(ConfigUpdate);
};
struct SessionInfoUpdate { std::optional<std::string> title; std::string session_id; LOA_OMP_EQ(SessionInfoUpdate); };
// A frame this client doesn't model, or whose shape doesn't match (so a newer omp never stops the client), raw.
struct Unknown { Json frame; LOA_OMP_EQ(Unknown); };
} // namespace event

using Event = std::variant<event::AgentStart, event::TurnStart, event::MessageStart, event::MessageUpdate,
                           event::MessageEnd, event::ToolExecutionStart, event::ToolExecutionUpdate,
                           event::ToolExecutionEnd, event::CompactionEnd, event::ThinkingLevelChanged,
                           event::TodoReminder, event::TodoAutoClear, event::Notice, event::PromptResult,
                           event::SessionSettled, SubagentLifecycle, SubagentProgress, event::ConfigUpdate,
                           event::SessionInfoUpdate, event::Unknown>;

[[nodiscard]] Event event_from_json(Json frame);

struct AskOption {
    std::string label;
    std::optional<std::string> description;
    LOA_OMP_EQ(AskOption);
};

struct AskQuestion {
    std::string id;
    std::string question;
    std::optional<std::string> header;
    std::vector<AskOption> options;
    bool multi = false;
    std::optional<std::uint32_t> recommended;
    LOA_OMP_EQ(AskQuestion);
};

// An `extension_ui_request`, tagged by `method`. Dialogs (`select`, `confirm`, `input`,
// `editor`, `ask`) wait for a `UiResponse`; the rest are fire and forget.
namespace ui {
struct Select {
    std::string id;
    std::string title;
    std::vector<std::string> options;
    std::optional<std::uint64_t> timeout;
    LOA_OMP_EQ(Select);
};
struct Confirm {
    std::string id;
    std::string title;
    std::string message;
    std::optional<std::uint64_t> timeout;
    LOA_OMP_EQ(Confirm);
};
struct Input {
    std::string id;
    std::string title;
    std::optional<std::string> placeholder;
    std::optional<std::uint64_t> timeout;
    bool secret = false;
    LOA_OMP_EQ(Input);
};
struct Editor { std::string id; std::string title; std::optional<std::string> prefill; LOA_OMP_EQ(Editor); };
struct Ask {
    std::string id;
    std::vector<AskQuestion> questions;
    std::optional<std::uint64_t> timeout;
    LOA_OMP_EQ(Ask);
};
// omp closed the dialog `target_id` itself (timeout or abort).
struct Cancel { std::string id; std::string target_id; LOA_OMP_EQ(Cancel); };
struct Notify { std::string id; std::string message; std::optional<std::string> notify_type; LOA_OMP_EQ(Notify); };
struct SetTitle { std::string id; std::string title; LOA_OMP_EQ(SetTitle); };
struct OpenUrl {
    std::string id;
    std::string url;
    std::optional<std::string> launch_url;
    std::optional<std::string> instructions;
    LOA_OMP_EQ(OpenUrl);
};
} // namespace ui

using UiRequest = std::variant<ui::Select, ui::Confirm, ui::Input, ui::Editor, ui::Ask, ui::Cancel, ui::Notify,
                               ui::SetTitle, ui::OpenUrl>;

[[nodiscard]] const std::string& ui_id(const UiRequest& request);
// Whether omp waits for an answer.
[[nodiscard]] bool is_dialog(const UiRequest& request);

template <> RpcResult<UiRequest> decode_as<UiRequest>(const Json& data);

// An event or UI request frame; a UI request this client doesn't model stays an `event::Unknown`.
using Frame = std::variant<Event, UiRequest>;
[[nodiscard]] Frame frame_from_json(Json frame);

} // namespace loa::harness::omp::rpc
