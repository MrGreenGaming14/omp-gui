#include "loa/harness/omp/rpc/command.hpp"

#include <type_traits>

#include "de.hpp"
#include "../../kit/try.hpp"

namespace loa::harness::omp::rpc {

namespace json = loa::runtime::json;
using namespace detail;

Json to_json(const ImageContent& image) {
    return json::Object{{"type", "image"}, {"data", image.data}, {"mimeType", image.mime_type}};
}

Json to_json(const HostToolDefinition& tool) {
    json::Object obj{{"name", tool.name}};
    if (tool.label) obj.emplace_back("label", *tool.label);
    obj.emplace_back("description", tool.description);
    obj.emplace_back("parameters", tool.parameters);
    if (tool.hidden) obj.emplace_back("hidden", *tool.hidden);
    if (tool.load_mode) obj.emplace_back("loadMode", *tool.load_mode);
    return obj;
}

namespace {
template <typename T> json::Array array(const std::vector<T>& items) {
    json::Array out;
    for (const auto& item : items) {
        if constexpr (std::is_same_v<T, std::string>) out.emplace_back(item);
        else out.push_back(to_json(item));
    }
    return out;
}
} // namespace

Json to_json(const Command& command) {
    return std::visit([](const auto& c) -> Json {
        using C = std::decay_t<decltype(c)>;
        json::Object obj{{"type", std::string(C::type)}};
        auto put = [&](std::string_view key, Json value) { obj.emplace_back(std::string(key), std::move(value)); };
        if constexpr (std::is_same_v<C, command::Prompt>) {
            put("message", c.message);
            if (!c.images.empty()) put("images", array(c.images));
            if (c.streaming_behavior) put("streamingBehavior", *c.streaming_behavior == StreamingBehavior::Steer ? "steer" : "followUp");
        } else if constexpr (std::is_same_v<C, command::Steer>) put("message", c.message);
        else if constexpr (std::is_same_v<C, command::NegotiateProtocol>) put("protocolVersion", std::uint64_t(c.protocol_version));
        else if constexpr (std::is_same_v<C, command::GetSubagentMessages>) {
            put("subagentId", c.subagent_id);
            put("fromByte", c.from_byte);
        } else if constexpr (std::is_same_v<C, command::SteerSubagent>) {
            put("subagentId", c.subagent_id);
            put("message", c.message);
        } else if constexpr (std::is_same_v<C, command::SetAskDialog>) put("enabled", c.enabled);
        else if constexpr (std::is_same_v<C, command::SetHostTools>) put("tools", array(c.tools));
        else if constexpr (std::is_same_v<C, command::SetSubagentSubscription>) {
            constexpr std::string_view levels[] = {"off", "progress", "events"};
            put("level", std::string(levels[static_cast<int>(c.level)]));
        } else if constexpr (std::is_same_v<C, command::SetEventFilter>) {
            put("events", c.events ? Json(array(*c.events)) : Json{});
            if (c.message_updates) put("messageUpdates", *c.message_updates == MessageUpdates::Full ? "full" : "delta");
        } else if constexpr (std::is_same_v<C, command::SetModel>) {
            put("provider", c.provider);
            put("modelId", c.model_id);
        } else if constexpr (std::is_same_v<C, command::SetThinkingLevel>) put("level", c.level);
        else if constexpr (std::is_same_v<C, command::Compact>) {
            if (c.custom_instructions) put("customInstructions", *c.custom_instructions);
        } else if constexpr (std::is_same_v<C, command::Fork>) {
            if (c.entry_id) put("entryId", *c.entry_id);
        } else if constexpr (std::is_same_v<C, command::Login> || std::is_same_v<C, command::GetLogoutAccounts>)
            put("providerId", c.provider_id);
        else if constexpr (std::is_same_v<C, command::Logout>) {
            put("providerId", c.provider_id);
            put("credentialId", c.credential_id);
        }
        return obj;
    }, command);
}

std::vector<std::uint32_t> Ready::offered_versions() const {
    if (supported_protocol_versions && !supported_protocol_versions->empty()) return *supported_protocol_versions;
    return {protocol_version.value_or(1)};
}

template <> RpcResult<Json> decode_as<Json>(const Json& data) { return data; }

template <> RpcResult<Ready> decode_as<Ready>(const Json& data) {
    Ready out;
    if (!data.is_object() || !req(data, "protocolVersion", out.protocol_version) ||
        !def(data, "supportsBashExcludeFromContext", out.supports_bash_exclude_from_context))
        return std::unexpected(json_error("ready"));
    if (!req(data, "supportedProtocolVersions", out.supported_protocol_versions))
        return std::unexpected(json_error("ready.supportedProtocolVersions"));
    return out;
}

template <> RpcResult<PromptAck> decode_as<PromptAck>(const Json& data) {
    PromptAck out;
    if (!data.is_object() || !req(data, "agentInvoked", out.agent_invoked)) return std::unexpected(json_error("prompt response"));
    return out;
}

template <> RpcResult<ModelInfo> decode_as<ModelInfo>(const Json& data) {
    ModelInfo out;
    if (!data.is_object() || !req(data, "id", out.id) || !def(data, "name", out.name) || !req(data, "provider", out.provider) ||
        !def(data, "reasoning", out.reasoning))
        return std::unexpected(json_error("model"));
    out.extra = extra(data, {"id", "name", "provider", "reasoning"});
    return out;
}

template <> RpcResult<ModelList> decode_as<ModelList>(const Json& data) {
    ModelList out;
    const auto* models = data.find("models");
    if (!data.is_object() || (models && !models->as_array())) return std::unexpected(json_error("model list"));
    if (models) {
        for (const auto& model : *models->as_array()) {
            LOA_BIND(parsed, decode_as<ModelInfo>(model));
            out.models.push_back(std::move(*parsed));
        }
    }
    return out;
}

template <> RpcResult<SubagentList> decode_as<SubagentList>(const Json& data) {
    SubagentList out;
    const auto* agents = data.find("subagents");
    if (!agents || !agents->as_array()) return std::unexpected(json_error("subagent list"));
    for (const auto& agent : *agents->as_array()) {
        auto& sub = out.subagents.emplace_back();
        if (!req(agent, "id", sub.id) || !req(agent, "status", sub.status)) return std::unexpected(json_error("subagent list"));
    }
    return out;
}

template <> RpcResult<SubagentMessages> decode_as<SubagentMessages>(const Json& data) {
    SubagentMessages out;
    const auto* entries = data.find("entries");
    if (!req(data, "nextByte", out.next_byte) || !req(data, "reset", out.reset) || !entries || !entries->as_array())
        return std::unexpected(json_error("subagent messages"));
    out.entries = *entries->as_array();
    return out;
}

template <> RpcResult<CompactionResult> decode_as<CompactionResult>(const Json& data) {
    CompactionResult out;
    if (!data.is_object() || !req(data, "summary", out.summary) || !req(data, "tokensBefore", out.tokens_before))
        return std::unexpected(json_error("compaction result"));
    out.extra = extra(data, {"summary", "tokensBefore"});
    return out;
}

template <> RpcResult<SessionState> decode_as<SessionState>(const Json& data) {
    SessionState out;
    if (!data.is_object() || !req(data, "thinkingLevel", out.thinking_level) || !def(data, "isStreaming", out.is_streaming) ||
        !req(data, "sessionFile", out.session_file) || !def(data, "sessionId", out.session_id))
        return std::unexpected(json_error("session state"));
    if (const auto* model = data.find("model"); model && !model->is_null()) {
        LOA_BIND(parsed, decode_as<ModelInfo>(*model));
        out.model = std::move(*parsed);
    }
    out.extra = extra(data, {"model", "thinkingLevel", "isStreaming", "sessionFile", "sessionId"});
    return out;
}

template <> RpcResult<CancellationResult> decode_as<CancellationResult>(const Json& data) {
    CancellationResult out;
    if (!req(data, "cancelled", out.cancelled)) return std::unexpected(json_error("cancellation result"));
    return out;
}

} // namespace loa::harness::omp::rpc
