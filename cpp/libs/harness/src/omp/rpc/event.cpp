#include "loa/harness/omp/rpc/event.hpp"

#include <type_traits>
#include <utility>

#include "de.hpp"

namespace loa::harness::omp::rpc {

using namespace detail;

// Field types found by `detail::get` through ADL.

bool get(const Json& v, AssistantEvent& out) {
    using namespace assistant;
    std::string type;
    std::uint32_t index = 0;
    std::string text;
    if (!req(v, "type", type)) return false;
    auto indexed = [&](std::string_view key) { return req(v, "contentIndex", index) && req(v, key, text); };
    if (type == "text_start" || type == "thinking_start") {
        if (!req(v, "contentIndex", index)) return false;
        out = type == "text_start" ? AssistantEvent(TextStart{index}) : ThinkingStart{index};
    } else if (type == "text_delta" || type == "thinking_delta" || type == "toolcall_delta") {
        if (!indexed("delta")) return false;
        if (type == "text_delta") out = TextDelta{index, std::move(text)};
        else if (type == "thinking_delta") out = ThinkingDelta{index, std::move(text)};
        else out = ToolcallDelta{index, std::move(text)};
    } else if (type == "text_end" || type == "thinking_end") {
        if (!indexed("content")) return false;
        out = type == "text_end" ? AssistantEvent(TextEnd{index, std::move(text)}) : ThinkingEnd{index, std::move(text)};
    } else if (type == "toolcall_start") {
        ToolcallStart step;
        if (!req(v, "contentIndex", step.content_index) || !req(v, "block", step.block) || !req(v, "partial", step.partial)) return false;
        out = std::move(step);
    } else if (type == "toolcall_end") {
        ToolcallEnd step;
        const auto* call = v.find("toolCall");
        if (!req(v, "contentIndex", step.content_index) || !call) return false;
        step.tool_call = *call;
        out = std::move(step);
    } else if (type == "done" || type == "error") {
        if (!req(v, "reason", text)) return false;
        out = type == "done" ? AssistantEvent(Done{std::move(text)}) : Error{std::move(text)};
    } else {
        out = Other{};
    }
    return true;
}

bool get(const Json& v, TodoItem& out) {
    return req(v, "content", out.content) && name_of(v, "status", {"pending", "in_progress", "completed", "abandoned"}, out.status);
}

bool get(const Json& v, SubagentLifecycle& out) {
    return v.is_object() && req(v, "id", out.id) && req(v, "agent", out.agent) && req(v, "description", out.description) &&
           name_of(v, "status", {"started", "completed", "failed", "aborted"}, out.status) && req(v, "sessionFile", out.session_file);
}

bool get(const Json& v, SubagentProgress& out) {
    return v.is_object() && req(v, "index", out.index) && req(v, "agent", out.agent) && def(v, "task", out.task) &&
           req(v, "parentToolCallId", out.parent_tool_call_id) && def(v, "progress", out.progress) &&
           req(v, "sessionFile", out.session_file);
}

bool get(const Json& v, PromptError& out) {
    return v.is_object() && req(v, "message", out.message) && req(v, "provider", out.provider) && req(v, "model", out.model) &&
           def(v, "retryable", out.retryable) && req(v, "code", out.code);
}

bool get(const Json& v, AskOption& out) { return req(v, "label", out.label) && req(v, "description", out.description); }

bool get(const Json& v, AskQuestion& out) {
    return req(v, "id", out.id) && req(v, "question", out.question) && req(v, "header", out.header) &&
           def(v, "multi", out.multi) && req(v, "recommended", out.recommended) && def(v, "options", out.options);
}

// Decodes through `decode_as<T>`, which owns the shape of these.
template <typename T> bool decoded(const Json& v, std::optional<T>& out) {
    if (v.is_null()) return out.reset(), true;
    auto parsed = decode_as<T>(v);
    if (parsed) out = std::move(*parsed);
    return parsed.has_value();
}
template <typename T> bool decoded(const Json& obj, std::string_view key, std::optional<T>& out) {
    const auto* v = obj.find(key);
    return !v || decoded(*v, out);
}

template <> RpcResult<HostToolCall> decode_as<HostToolCall>(const Json& data) {
    HostToolCall out;
    if (!data.is_object() || !req(data, "id", out.id) || !req(data, "toolCallId", out.tool_call_id) ||
        !req(data, "toolName", out.tool_name) || !def(data, "arguments", out.arguments))
        return std::unexpected(json_error("host tool call"));
    return out;
}

namespace {
std::optional<Event> event_of(const std::string& type, const Json& f) {
    using namespace event;
    if (type == "agent_start") return AgentStart{};
    if (type == "turn_start") return TurnStart{};
    if (type == "todo_auto_clear") return TodoAutoClear{};
    if (type == "session_settled") return SessionSettled{};
    if (type == "message_start" || type == "message_end") {
        MessageStart out;
        if (!def(f, "message", out.message) || !req(f, "messageId", out.message_id)) return {};
        if (type == "message_start") return out;
        return MessageEnd{std::move(out.message), std::move(out.message_id)};
    }
    if (type == "message_update") {
        MessageUpdate out;
        const auto* message = f.find("message");
        const auto* step = f.find("assistantMessageEvent");
        if ((message && (!message->is_object() || !def(*message, "role", out.role))) || !step || !get(*step, out.event) ||
            !req(f, "messageId", out.message_id)) return {};
        return out;
    }
    if (type == "tool_execution_start") {
        ToolExecutionStart out;
        if (req(f, "toolCallId", out.tool_call_id) && req(f, "toolName", out.tool_name) && req(f, "args", out.args) &&
            req(f, "intent", out.intent)) return out;
    } else if (type == "tool_execution_update") {
        ToolExecutionUpdate out;
        if (req(f, "toolCallId", out.tool_call_id) && req(f, "toolName", out.tool_name) && req(f, "args", out.args) &&
            req(f, "partialResult", out.partial_result)) return out;
    } else if (type == "tool_execution_end") {
        ToolExecutionEnd out;
        if (req(f, "toolCallId", out.tool_call_id) && req(f, "toolName", out.tool_name) && req(f, "result", out.result) &&
            def(f, "isError", out.is_error)) return out;
    } else if (type == "auto_compaction_end" || type == "manual_compaction_end") {
        CompactionEnd out;
        if (decoded(f, "result", out.result) && def(f, "aborted", out.aborted) && def(f, "skipped", out.skipped) &&
            req(f, "errorMessage", out.error_message)) return out;
    } else if (type == "thinking_level_changed") {
        ThinkingLevelChanged out;
        if (req(f, "thinkingLevel", out.thinking_level)) return out;
    } else if (type == "todo_reminder") {
        TodoReminder out;
        if (def(f, "todos", out.todos)) return out;
    } else if (type == "notice") {
        Notice out;
        if (def(f, "level", out.level) && def(f, "message", out.message) && req(f, "source", out.source)) return out;
    } else if (type == "prompt_result") {
        PromptResult out;
        if (req(f, "id", out.id) && def(f, "agentInvoked", out.agent_invoked) &&
            name_of(f, "status", {"completed", "aborted", "error"}, out.status) &&
            def(f, "sessionSettled", out.session_settled) && req(f, "error", out.error)) return out;
    } else if (type == "subagent_lifecycle" || type == "subagent_progress") {
        const auto* payload = f.find("payload");
        if (!payload) return {};
        if (type == "subagent_lifecycle") {
            SubagentLifecycle out;
            if (get(*payload, out)) return out;
        } else if (SubagentProgress out; get(*payload, out)) return out;
    } else if (type == "config_update") {
        ConfigUpdate out;
        if (decoded(f, "model", out.model) && req(f, "thinkingLevel", out.thinking_level)) return out;
    } else if (type == "session_info_update") {
        SessionInfoUpdate out;
        if (req(f, "title", out.title) && def(f, "sessionId", out.session_id)) return out;
    }
    return {};
}
} // namespace

Event event_from_json(Json frame) {
    std::string type;
    if (req(frame, "type", type))
        if (auto event = event_of(type, frame)) return std::move(*event);
    return event::Unknown{std::move(frame)};
}

template <> RpcResult<UiRequest> decode_as<UiRequest>(const Json& data) {
    using namespace ui;
    std::string method, id;
    if (!data.is_object() || !req(data, "method", method) || !req(data, "id", id)) return std::unexpected(json_error("UI request"));
    auto with_id = [&](auto out, auto&& parse) -> RpcResult<UiRequest> {
        out.id = std::move(id);
        if (parse(out)) return out;
        return std::unexpected(json_error("UI request"));
    };
    const auto& d = data;
    if (method == "select")
        return with_id(Select{}, [&](Select& o) { return req(d, "title", o.title) && req(d, "options", o.options) && req(d, "timeout", o.timeout); });
    if (method == "confirm")
        return with_id(Confirm{}, [&](Confirm& o) { return req(d, "title", o.title) && def(d, "message", o.message) && req(d, "timeout", o.timeout); });
    if (method == "input")
        return with_id(Input{}, [&](Input& o) {
            return req(d, "title", o.title) && req(d, "placeholder", o.placeholder) && req(d, "timeout", o.timeout) && def(d, "secret", o.secret);
        });
    if (method == "editor") return with_id(Editor{}, [&](Editor& o) { return req(d, "title", o.title) && req(d, "prefill", o.prefill); });
    if (method == "ask") return with_id(Ask{}, [&](Ask& o) { return req(d, "questions", o.questions) && req(d, "timeout", o.timeout); });
    if (method == "cancel") return with_id(Cancel{}, [&](Cancel& o) { return req(d, "targetId", o.target_id); });
    if (method == "notify") return with_id(Notify{}, [&](Notify& o) { return req(d, "message", o.message) && req(d, "notifyType", o.notify_type); });
    if (method == "setTitle") return with_id(SetTitle{}, [&](SetTitle& o) { return req(d, "title", o.title); });
    if (method == "open_url")
        return with_id(OpenUrl{}, [&](OpenUrl& o) {
            return req(d, "url", o.url) && req(d, "launchUrl", o.launch_url) && req(d, "instructions", o.instructions);
        });
    return std::unexpected(json_error("UI request"));
}

const std::string& ui_id(const UiRequest& request) {
    return std::visit([](const auto& value) -> const std::string& { return value.id; }, request);
}

bool is_dialog(const UiRequest& request) { return request.index() <= 4; }

Frame frame_from_json(Json frame) {
    if (const auto* type = frame.find("type"); type && type->as_string() && *type->as_string() == "extension_ui_request") {
        if (auto request = decode_as<UiRequest>(frame)) return std::move(*request);
        return Event{event::Unknown{std::move(frame)}};
    }
    return event_from_json(std::move(frame));
}

} // namespace loa::harness::omp::rpc
