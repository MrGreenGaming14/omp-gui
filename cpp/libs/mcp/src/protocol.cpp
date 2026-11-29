#include "loa/mcp/protocol.hpp"

#include <algorithm>
#include <cstdint>

#include "loa/core/base64.hpp"

namespace loa::mcp::protocol {

namespace json = runtime::json;

bool is_known(std::string_view version) noexcept { return std::ranges::find(KNOWN_VERSIONS, version) != KNOWN_VERSIONS.end(); }

json::Value unsupported_version(std::string_view requested, std::span<const std::string_view> supported) {
    json::Array list;
    for (auto version : supported) list.emplace_back(std::string(version));
    return json::Object{{"code", -32022},
                        {"message", "Unsupported protocol version"},
                        {"data", json::Object{{"requested", std::string(requested)}, {"supported", std::move(list)}}}};
}

std::expected<std::string, json::Value> negotiate(std::string_view requested, std::string_view preferred,
                                                  std::span<const std::string_view> supported) {
    if (has_initialize(requested) && std::ranges::find(supported, requested) != supported.end()) return std::string(requested);
    if (has_initialize(preferred)) return std::string(preferred);
    std::string_view newest;
    for (auto version : supported) {
        if (has_initialize(version) && version > newest) newest = version;
    }
    if (newest.empty()) return std::unexpected(unsupported_version(requested, supported));
    return std::string(newest);
}

const json::Value* request_meta(const json::Value& message) noexcept {
    const auto* params = message.find("params");
    return params ? params->find("_meta") : nullptr;
}

const std::string* meta_version(const json::Value* meta) noexcept {
    const auto* version = meta ? meta->find(META_PROTOCOL_VERSION) : nullptr;
    return version ? version->as_string() : nullptr;
}

std::vector<std::string_view> missing_required_keys(const json::Value* meta) {
    std::vector<std::string_view> missing;
    if (!meta_version(meta)) missing.push_back(META_PROTOCOL_VERSION);
    const auto* capabilities = meta ? meta->find(META_CLIENT_CAPABILITIES) : nullptr;
    if (!capabilities || !capabilities->is_object()) missing.push_back(META_CLIENT_CAPABILITIES);
    return missing;
}

std::string missing_metadata_message(std::span<const std::string_view> missing) {
    std::string out = "request _meta is missing or has malformed required fields: ";
    for (std::size_t i = 0; i < missing.size(); ++i) {
        if (i) out += ", ";
        out += missing[i];
    }
    return out;
}

namespace {

constexpr std::string_view BASE64_PREFIX = "=?base64?";
constexpr std::string_view BASE64_SUFFIX = "?=";

bool requires_base64(std::string_view value) {
    if (value.empty()) return false;
    const auto edge = [](char c) { return c == ' ' || c == '\t'; };
    if (edge(value.front()) || edge(value.back())) return true;
    if (std::ranges::any_of(value, [](char c) {
            const auto b = static_cast<unsigned char>(c);
            return b < 0x20 || b > 0x7e;
        }))
        return true;
    return value.starts_with(BASE64_PREFIX) && value.ends_with(BASE64_SUFFIX);
}

// The `params` key `Mcp-Name` comes from for `method`; empty for methods without one.
std::string_view name_key(std::string_view method) {
    if (method == "tools/call" || method == "prompts/get") return "name";
    if (method == "resources/read" || method == "resources/subscribe" || method == "resources/unsubscribe") return "uri";
    if (method == "tasks/get" || method == "tasks/update" || method == "tasks/cancel") return "taskId";
    return {};
}

} // namespace

std::string encode_header_value(std::string_view value) {
    if (!requires_base64(value)) return std::string(value);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(value.data());
    return std::string(BASE64_PREFIX) + core::base64::encode(std::span(bytes, value.size())) + std::string(BASE64_SUFFIX);
}

std::vector<std::pair<std::string, std::string>> standard_request_headers(const json::Value& message) {
    std::vector<std::pair<std::string, std::string>> out;
    const auto* method = message.find("method");
    if (!method || !method->as_string()) return out;
    out.emplace_back("Mcp-Method", *method->as_string());
    const auto key = name_key(*method->as_string());
    const auto* params = message.find("params");
    const auto* name = key.empty() || !params ? nullptr : params->find(key);
    if (name && name->as_string()) out.emplace_back("Mcp-Name", encode_header_value(*name->as_string()));
    return out;
}

} // namespace loa::mcp::protocol
