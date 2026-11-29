#include "loa/sandbox/service.hpp"

#include <asio.hpp>

#include <format>

#include "loa/runtime/fs.hpp"
#include "loa/sandbox/worker.hpp"

namespace loa::sandbox {

namespace json = runtime::json;
using contracts::Awaitable;

namespace {

using PathField = std::optional<std::filesystem::path> SandboxConfig::*;
constexpr std::pair<std::string_view, PathField> PATHS[] = {
    {"firecracker_kernel", &SandboxConfig::firecracker_kernel},
    {"firecracker_rootfs", &SandboxConfig::firecracker_rootfs},
    {"vm_disk", &SandboxConfig::vm_disk},
    {"vm_kernel", &SandboxConfig::vm_kernel},
};

std::string type_name(const json::Value& v) {
    if (v.is_null()) return "null";
    if (v.is_bool()) return std::format("boolean `{}`", *v.as_bool());
    if (v.is_number()) return "number";
    if (v.is_string()) return std::format("string \"{}\"", *v.as_string());
    return v.is_array() ? "sequence" : "map";
}

loa::Error mistyped(const json::Value& v, std::string_view expected, std::string_view field) {
    return error::settings(std::format("invalid type: {}, expected {} (field `{}`)", type_name(v), expected, field));
}

Awaitable<std::vector<ProviderStatus>> probe_all(Machine machine, SandboxConfig config) {
    std::vector<ProviderStatus> statuses;
    for (const auto& factory : provider_factories()) statuses.push_back(co_await factory.probe(machine, config));
    co_return statuses;
}

} // namespace

json::Value SandboxConfig::to_json() const {
    json::Object out{{"docker_image", docker_image}, {"docker_network", docker_network}};
    for (const auto& [key, field] : PATHS) {
        const auto& path = this->*field;
        out.emplace_back(std::string(key), path ? json::Value(path->string()) : json::Value(nullptr));
    }
    json::Array hosts(ssh_hosts.begin(), ssh_hosts.end());
    out.emplace_back("ssh_hosts", std::move(hosts));
    return out;
}

Result<SandboxConfig> SandboxConfig::from_json(const json::Value& value) {
    const auto* object = value.as_object();
    if (!object) return std::unexpected(error::settings(std::format("invalid type: {}, expected struct SandboxConfig", type_name(value))));
    SandboxConfig config;
    for (const auto& [key, v] : *object) {
        const auto path = std::ranges::find(PATHS, key, &std::pair<std::string_view, PathField>::first);
        if (key == "docker_image") {
            if (!v.is_string()) return std::unexpected(mistyped(v, "a string", key));
            config.docker_image = *v.as_string();
        } else if (key == "docker_network") {
            if (!v.is_bool()) return std::unexpected(mistyped(v, "a boolean", key));
            config.docker_network = *v.as_bool();
        } else if (path != std::end(PATHS)) {
            if (!v.is_null() && !v.is_string()) return std::unexpected(mistyped(v, "path string", key));
            config.*(path->second) = v.is_null() ? std::nullopt : std::optional<std::filesystem::path>(*v.as_string());
        } else if (key == "ssh_hosts") {
            const auto* hosts = v.as_array();
            if (!hosts) return std::unexpected(mistyped(v, "a sequence", key));
            config.ssh_hosts.clear();
            for (const auto& host : *hosts) {
                if (!host.is_string()) return std::unexpected(mistyped(host, "a string", key));
                config.ssh_hosts.push_back(*host.as_string());
            }
        }
    }
    return config;
}

Result<SandboxConfig> SandboxConfig::load(const std::filesystem::path& path) {
    auto bytes = runtime::fs::read_optional(path);
    if (!bytes) return std::unexpected(bytes.error());
    if (!*bytes) return SandboxConfig{};
    auto parsed = json::parse(**bytes);
    if (!parsed) return std::unexpected(error::settings(parsed.error().message()));
    return from_json(*parsed);
}

Result<> SandboxConfig::save(const std::filesystem::path& path) const { return runtime::fs::write_json_atomic(path, to_json()); }

std::vector<std::shared_ptr<SandboxProvider>> SandboxService::providers() const {
    std::vector<std::shared_ptr<SandboxProvider>> out;
    for (const auto& factory : provider_factories()) {
        if (auto provider = factory.build(machine_, config_)) out.push_back(std::move(provider));
    }
    return out;
}

std::optional<std::pair<contracts::HostToolSpec, std::shared_ptr<const contracts::HostTools>>> SandboxService::host_tool(
    std::shared_ptr<const contracts::Adapter> adapter, const contracts::SessionConfig& templ) const {
    auto providers = this->providers();
    if (providers.empty()) return std::nullopt;
    // The worker gets the sandbox tools instead; nothing of the parent's host tools may reach it.
    auto worker_template = templ;
    worker_template.host_tools.clear();
    worker_template.host_tool_handler = nullptr;
    auto tool = std::make_shared<SandboxTask>(std::move(adapter), std::move(worker_template), journal_, std::move(providers), events_);
    // Only the kinds this machine runs are offered.
    auto spec = tool->spec();
    if (auto schema = json::parse(spec.input_schema)) {
        json::Array kinds;
        for (const auto kind : tool->kinds()) kinds.emplace_back(as_str(kind));
        if (auto* properties = schema->find("properties"); properties && properties->as_object()) {
            if (auto* kind = properties->find("kind")) const_cast<json::Value*>(kind)->set("enum", std::move(kinds));
        }
        spec.input_schema = json::dump(*schema);
    }
    auto tools = std::make_shared<contracts::ToolSet>();
    tools->add(std::move(tool));
    return std::pair{std::move(spec), std::shared_ptr<const contracts::HostTools>(std::move(tools))};
}

Awaitable<std::vector<ProviderStatus>> SandboxService::probe() const { return probe_all(machine_, config_); }

} // namespace loa::sandbox
