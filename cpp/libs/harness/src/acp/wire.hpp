#pragma once

// Private: the parts of the ACP v1 schema the client reads, decoded with serde's error texts.

#include <array>
#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/runtime/json.hpp"

namespace loa::harness::acp::wire {

using Json = loa::runtime::json::Value;
template <typename T>
using Decoded = std::expected<T, std::string>;

inline constexpr std::uint16_t PROTOCOL_VERSION = 1;

struct ModelInfo { std::string model_id, name; };
struct SessionModelState { std::string current_model_id; std::vector<ModelInfo> available_models; };
struct SessionModeState { std::string current_mode_id; std::vector<std::string> available_modes; };

struct InitializeResponse {
    std::uint16_t protocol_version = 0;
    bool load_session = false, mcp_http = false;
    // `agentInfo` as `name version`.
    std::optional<std::string> agent;
};

// `session/new` and `session/load` responses (the latter has no id).
struct SessionResponse {
    std::string session_id;
    std::optional<SessionModeState> modes;
    std::optional<SessionModelState> models;
};

enum class StopReason { EndTurn, MaxTokens, MaxTurnRequests, Refusal, Cancelled };
enum class ToolCallStatus { Pending, InProgress, Completed, Failed };
enum class PlanEntryStatus { Pending, InProgress, Completed };
enum class PermissionOptionKind { AllowOnce, AllowAlways, RejectOnce, RejectAlways };

inline constexpr std::array<std::string_view, 5> STOP_REASONS{"end_turn", "max_tokens", "max_turn_requests", "refusal", "cancelled"};
inline constexpr std::array<std::string_view, 4> TOOL_STATUSES{"pending", "in_progress", "completed", "failed"};
inline constexpr std::array<std::string_view, 3> PLAN_STATUSES{"pending", "in_progress", "completed"};
inline constexpr std::array<std::string_view, 4> OPTION_KINDS{"allow_once", "allow_always", "reject_once", "reject_always"};

inline std::string_view as_str(StopReason r) noexcept { return STOP_REASONS[static_cast<std::size_t>(r)]; }
inline std::string_view as_str(PermissionOptionKind k) noexcept { return OPTION_KINDS[static_cast<std::size_t>(k)]; }

// Fields of both `tool_call` and `tool_call_update`; an update carries only what changed.
struct ToolCallFields {
    std::string tool_call_id;
    std::optional<std::string> title, name, kind;
    std::optional<ToolCallStatus> status;
    std::optional<std::vector<Json>> content;
    std::optional<Json> raw_input, raw_output;
};

struct PlanEntry {
    std::string content;
    std::optional<std::string> priority;
    PlanEntryStatus status = PlanEntryStatus::Pending;
};

struct PermissionOption {
    std::string option_id, name;
    PermissionOptionKind kind = PermissionOptionKind::AllowOnce;
};

struct RequestPermissionRequest {
    ToolCallFields tool_call;
    std::vector<PermissionOption> options;
};

struct EnvVariable { std::string name, value; };

struct CreateTerminalRequest {
    std::string command;
    std::vector<std::string> args;
    std::vector<EnvVariable> env;
    std::optional<std::string> cwd;
    std::optional<std::uint64_t> output_byte_limit;
};

#define LOA_TRY(var, ...)                                                    \
    auto var##_r = (__VA_ARGS__);                                            \
    if (!var##_r) return std::unexpected(std::move(var##_r).error());        \
    auto var = std::move(*var##_r)

inline std::string type_name(const Json& v) {
    if (v.is_null()) return "null";
    if (v.is_bool()) return std::format("boolean `{}`", *v.as_bool());
    if (auto i = v.as_i64()) return std::format("integer `{}`", *i);
    if (auto u = v.as_u64()) return std::format("integer `{}`", *u);
    if (auto f = v.as_f64()) return std::format("floating point `{}`", *f);
    if (v.is_string()) return std::format("string \"{}\"", *v.as_string());
    return v.is_array() ? "sequence" : "map";
}

inline const loa::runtime::json::Array& items(const loa::runtime::json::Array* a) {
    static const loa::runtime::json::Array none;
    return a ? *a : none;
}

inline std::string invalid(const Json& v, std::string_view expected) {
    return std::format("invalid type: {}, expected {}", type_name(v), expected);
}

// The members of a serde struct, looked up with serde's error texts.
class Fields {
  public:
    static Decoded<Fields> of(const Json& v, std::string_view name) {
        if (!v.is_object()) return std::unexpected(invalid(v, std::format("struct {}", name)));
        return Fields(v);
    }
    [[nodiscard]] const Json* get(std::string_view key) const { return v_->find(key); }
    // Present and not `null`.
    [[nodiscard]] const Json* some(std::string_view key) const {
        const Json* item = get(key);
        return item && !item->is_null() ? item : nullptr;
    }
    Decoded<const Json*> need(std::string_view key) const {
        if (const Json* item = get(key)) return item;
        return std::unexpected(std::format("missing field `{}`", key));
    }
    Decoded<std::string> str(std::string_view key) const {
        LOA_TRY(item, need(key));
        if (!item->as_string()) return std::unexpected(invalid(*item, "a string"));
        return *item->as_string();
    }
    Decoded<std::optional<std::string>> opt_str(std::string_view key) const {
        const Json* item = some(key);
        if (!item) return std::nullopt;
        if (!item->as_string()) return std::unexpected(invalid(*item, "a string"));
        return *item->as_string();
    }
    Decoded<bool> default_bool(std::string_view key) const {
        const Json* item = get(key);
        if (!item) return false;
        if (!item->as_bool()) return std::unexpected(invalid(*item, "a boolean"));
        return *item->as_bool();
    }
    template <typename T>
    Decoded<std::optional<T>> opt_uint(std::string_view key, std::string_view what) const {
        const Json* item = some(key);
        if (!item) return std::nullopt;
        auto n = item->as_u64();
        if (!n && item->as_i64()) return std::unexpected(std::format("invalid value: {}, expected {}", type_name(*item), what));
        if (!n) return std::unexpected(invalid(*item, what));
        if (*n > std::numeric_limits<T>::max())
            return std::unexpected(std::format("invalid value: integer `{}`, expected {}", *n, what));
        return static_cast<T>(*n);
    }
    // An optional array; `required` makes absence an error and `null` a type error.
    Decoded<const loa::runtime::json::Array*> array(std::string_view key, bool required = false) const {
        const Json* item = required ? get(key) : some(key);
        if (!item && required) return std::unexpected(std::format("missing field `{}`", key));
        if (!item) return nullptr;
        if (!item->as_array()) return std::unexpected(invalid(*item, "a sequence"));
        return item->as_array();
    }
    std::optional<Json> opt_any(std::string_view key) const {
        const Json* item = some(key);
        return item ? std::optional<Json>(*item) : std::nullopt;
    }
    // A unit enum named by `names`.
    template <typename E, std::size_t N>
    Decoded<E> variant(std::string_view key, const std::array<std::string_view, N>& names) const {
        LOA_TRY(v, need(key));
        if (!v->as_string()) return std::unexpected(invalid(*v, "a string"));
        for (std::size_t i = 0; i < N; ++i)
            if (*v->as_string() == names[i]) return static_cast<E>(i);
        std::string expected;
        for (std::size_t i = 0; i < N; ++i)
            expected += std::format("{}`{}`", i == 0 ? "" : i + 1 == N ? " or " : ", ", names[i]);
        return std::unexpected(std::format("unknown variant `{}`, expected {}{}", *v->as_string(), N == 1 ? "" : "one of ", expected));
    }

  private:
    explicit Fields(const Json& v) : v_(&v) {}
    const Json* v_;
};

inline Decoded<InitializeResponse> decode_initialize(const Json& v) {
    LOA_TRY(f, Fields::of(v, "InitializeResponse"));
    InitializeResponse out;
    LOA_TRY(version, f.need("protocolVersion"));
    LOA_TRY(parsed, f.opt_uint<std::uint16_t>("protocolVersion", "u16"));
    if (!parsed) return std::unexpected(invalid(*version, "u16"));
    out.protocol_version = *parsed;
    if (const Json* caps = f.get("agentCapabilities")) {
        LOA_TRY(c, Fields::of(*caps, "AgentCapabilities"));
        LOA_TRY(load, c.default_bool("loadSession"));
        out.load_session = load;
        if (const Json* mcp = c.get("mcpCapabilities")) {
            LOA_TRY(m, Fields::of(*mcp, "McpCapabilities"));
            LOA_TRY(http, m.default_bool("http"));
            out.mcp_http = http;
        }
    }
    if (const Json* info = f.some("agentInfo")) {
        LOA_TRY(i, Fields::of(*info, "Implementation"));
        LOA_TRY(name, i.str("name"));
        LOA_TRY(ver, i.opt_str("version"));
        out.agent = ver ? std::format("{} {}", name, *ver) : name;
    }
    return out;
}

inline Decoded<SessionResponse> decode_session(const Json& v, bool load) {
    LOA_TRY(f, Fields::of(v, load ? "LoadSessionResponse" : "NewSessionResponse"));
    SessionResponse out;
    if (!load) {
        LOA_TRY(id, f.str("sessionId"));
        out.session_id = std::move(id);
    }
    if (const Json* modes = f.some("modes")) {
        LOA_TRY(m, Fields::of(*modes, "SessionModeState"));
        LOA_TRY(current, m.str("currentModeId"));
        LOA_TRY(list, m.array("availableModes"));
        out.modes = SessionModeState{std::move(current), {}};
        for (const auto& item : items(list)) {
            LOA_TRY(info, Fields::of(item, "SessionModeInfo"));
            LOA_TRY(id, info.str("id"));
            out.modes->available_modes.push_back(std::move(id));
        }
    }
    if (const Json* models = f.some("models")) {
        LOA_TRY(m, Fields::of(*models, "SessionModelState"));
        LOA_TRY(current, m.str("currentModelId"));
        LOA_TRY(list, m.array("availableModels"));
        out.models = SessionModelState{std::move(current), {}};
        for (const auto& item : items(list)) {
            LOA_TRY(info, Fields::of(item, "ModelInfo"));
            LOA_TRY(id, info.str("modelId"));
            std::string name;
            if (info.get("name")) {
                LOA_TRY(n, info.str("name"));
                name = std::move(n);
            }
            out.models->available_models.push_back({std::move(id), std::move(name)});
        }
    }
    return out;
}

inline Decoded<StopReason> decode_stop_reason(const Json& v) {
    LOA_TRY(f, Fields::of(v, "PromptResponse"));
    return f.variant<StopReason>("stopReason", STOP_REASONS);
}

inline Decoded<ToolCallFields> decode_tool_call(const Json& v) {
    LOA_TRY(f, Fields::of(v, "ToolCallFields"));
    ToolCallFields out;
    LOA_TRY(id, f.str("toolCallId"));
    LOA_TRY(title, f.opt_str("title"));
    LOA_TRY(name, f.opt_str("name"));
    LOA_TRY(kind, f.opt_str("kind"));
    out.tool_call_id = std::move(id);
    out.title = std::move(title);
    out.name = std::move(name);
    out.kind = std::move(kind);
    if (f.some("status")) {
        LOA_TRY(status, f.variant<ToolCallStatus>("status", TOOL_STATUSES));
        out.status = status;
    }
    LOA_TRY(content, f.array("content"));
    if (content) out.content = *content;
    out.raw_input = f.opt_any("rawInput");
    out.raw_output = f.opt_any("rawOutput");
    return out;
}

inline Decoded<std::vector<PlanEntry>> decode_plan(const Json& v) {
    LOA_TRY(f, Fields::of(v, "Plan"));
    std::vector<PlanEntry> out;
    if (!f.get("entries")) return out;
    LOA_TRY(entries, f.array("entries", true));
    for (const auto& item : *entries) {
        LOA_TRY(e, Fields::of(item, "PlanEntry"));
        LOA_TRY(content, e.str("content"));
        LOA_TRY(priority, e.opt_str("priority"));
        LOA_TRY(status, e.variant<PlanEntryStatus>("status", PLAN_STATUSES));
        out.push_back({std::move(content), std::move(priority), status});
    }
    return out;
}

inline Decoded<RequestPermissionRequest> decode_permission(const Json& v) {
    LOA_TRY(f, Fields::of(v, "RequestPermissionRequest"));
    LOA_TRY(call, f.need("toolCall"));
    LOA_TRY(fields, decode_tool_call(*call));
    LOA_TRY(options, f.array("options", true));
    RequestPermissionRequest out{std::move(fields), {}};
    for (const auto& item : *options) {
        LOA_TRY(o, Fields::of(item, "PermissionOption"));
        LOA_TRY(id, o.str("optionId"));
        LOA_TRY(name, o.str("name"));
        LOA_TRY(kind, o.variant<PermissionOptionKind>("kind", OPTION_KINDS));
        out.options.push_back({std::move(id), std::move(name), kind});
    }
    return out;
}

inline Decoded<CreateTerminalRequest> decode_create_terminal(const Json& v) {
    LOA_TRY(f, Fields::of(v, "CreateTerminalRequest"));
    CreateTerminalRequest out;
    LOA_TRY(command, f.str("command"));
    out.command = std::move(command);
    LOA_TRY(args, f.array("args"));
    for (const auto& item : items(args)) {
        if (!item.as_string()) return std::unexpected(invalid(item, "a string"));
        out.args.push_back(*item.as_string());
    }
    LOA_TRY(env, f.array("env"));
    for (const auto& item : items(env)) {
        LOA_TRY(e, Fields::of(item, "EnvVariable"));
        LOA_TRY(name, e.str("name"));
        LOA_TRY(value, e.str("value"));
        out.env.push_back({std::move(name), std::move(value)});
    }
    LOA_TRY(cwd, f.opt_str("cwd"));
    LOA_TRY(limit, f.opt_uint<std::uint64_t>("outputByteLimit", "u64"));
    out.cwd = std::move(cwd);
    out.output_byte_limit = limit;
    return out;
}

#undef LOA_TRY

} // namespace loa::harness::acp::wire
