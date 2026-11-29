#include "loa/mcp/central.hpp"
#include "loa/mcp/registry.hpp"

#include <algorithm>

#include "loa/runtime/log.hpp"

namespace loa::mcp {

namespace {

Result<std::size_t> position(const std::vector<ServerSpec>& specs, std::string_view name) {
    auto it = std::ranges::find(specs, name, &ServerSpec::name);
    if (it == specs.end()) return std::unexpected(Error::unknown_server(std::string(name)));
    return static_cast<std::size_t>(it - specs.begin());
}

// Where `name` sits, provided renaming it to `next` collides with nothing; `name` empty: just the collision check.
Result<std::size_t> editable(const std::vector<ServerSpec>& specs, std::string_view name, std::string_view next) {
    auto index = name.empty() ? Result<std::size_t>(specs.size()) : position(specs, name);
    if (index && next != name && std::ranges::find(specs, next, &ServerSpec::name) != specs.end())
        return std::unexpected(Error::name_taken(std::string(next)));
    return index;
}

} // namespace

Result<std::unique_ptr<Registry>> Registry::open(std::shared_ptr<const ServerStore> store, Manager manager) {
    auto specs = store->load();
    if (!specs) return std::unexpected(Error::store(specs.error()));
    for (const auto& spec : *specs)
        if (auto added = manager.add(spec); !added)
            runtime::log::warn("loa_mcp", spec.name + ": not starting a stored server: " + added.error().to_string());
    return std::unique_ptr<Registry>(new Registry(std::move(store), std::move(manager), std::move(*specs)));
}

Result<std::vector<model::Tool>> Registry::add(ServerSpec spec) const { return edit({}, std::move(spec)); }

Result<std::vector<model::Tool>> Registry::edit(std::string_view name, ServerSpec spec) const {
    if (auto ok = spec.validate(); !ok) return std::unexpected(std::move(ok.error()));
    if (auto ok = editable(specs(), name, spec.name); !ok) return std::unexpected(std::move(ok.error()));
    auto tools = manager_.probe(spec);
    if (!tools) return tools;
    auto saved = commit<void>([&](std::vector<ServerSpec>& specs) -> Result<> {
        auto index = editable(specs, name, spec.name);
        if (!index) return std::unexpected(std::move(index.error()));
        if (*index == specs.size()) specs.push_back(spec);
        else specs[*index] = spec;
        return {};
    });
    if (!saved) return std::unexpected(std::move(saved.error()));
    auto started = name.empty() ? manager_.add(std::move(spec)) : manager_.replace(name, std::move(spec));
    if (!started) return std::unexpected(std::move(started.error()));
    return tools;
}

Result<> Registry::remove(std::string_view name) const {
    auto saved = commit<void>([&](std::vector<ServerSpec>& specs) -> Result<> {
        auto index = position(specs, name);
        if (!index) return std::unexpected(std::move(index.error()));
        specs.erase(specs.begin() + static_cast<std::ptrdiff_t>(*index));
        return {};
    });
    if (!saved) return saved;
    auto removed = manager_.remove(name);
    if (!removed && removed.error().kind != Error::Kind::UnknownServer) return std::unexpected(std::move(removed.error()));
    return {};
}

Result<> Registry::set_enabled(std::string_view name, bool enabled) const {
    auto saved = commit<void>([&](std::vector<ServerSpec>& specs) -> Result<> {
        auto index = position(specs, name);
        if (!index) return std::unexpected(std::move(index.error()));
        specs[*index].enabled = enabled;
        return {};
    });
    if (!saved) return saved;
    return enabled ? manager_.start(name) : manager_.stop(name);
}

Result<import::ImportReport> Registry::import_found(std::vector<import::Found> found) const {
    auto report = commit<import::ImportReport>([&](std::vector<ServerSpec>& specs) -> Result<import::ImportReport> {
        auto planned = import::plan_found(specs, std::move(found));
        for (auto& spec : planned.imported()) specs.push_back(std::move(spec));
        return planned;
    });
    if (!report) return report;
    for (auto& spec : report->imported())
        if (auto added = manager_.add(std::move(spec)); !added) return std::unexpected(std::move(added.error()));
    return report;
}

namespace central {

namespace app = loa::settings::app;

ServerSpec from_config(std::string_view name, const app::McpServer& server) {
    Transport transport;
    if (const auto* stdio = std::get_if<contracts::McpStdio>(&server.transport)) transport = StdioSpec{stdio->command, stdio->args, stdio->env, {}};
    else transport = HttpSpec{std::get<contracts::McpHttp>(server.transport).url, std::get<contracts::McpHttp>(server.transport).headers};
    return ServerSpec{std::string(name), server.enabled, std::move(transport)};
}

contracts::McpTransport transport(const ServerSpec& spec) {
    if (const auto* stdio = std::get_if<StdioSpec>(&spec.transport)) return contracts::McpStdio{stdio->command, stdio->args, stdio->env};
    const auto& http = std::get<HttpSpec>(spec.transport);
    return contracts::McpHttp{http.url, http.headers};
}

app::McpServer to_config(const ServerSpec& spec) { return app::McpServer{transport(spec), spec.enabled}; }

contracts::McpServerSpec session_spec(const ServerSpec& spec) { return contracts::McpServerSpec{spec.name, transport(spec)}; }

ServerSpec from_session_spec(const contracts::McpServerSpec& spec) { return from_config(spec.name, app::McpServer{spec.transport, true}); }

std::expected<std::vector<ServerSpec>, StoreError> ConfigServers::load() const {
    auto config = store_.load();
    if (!config) return std::unexpected(config.error().to_string());
    std::vector<ServerSpec> out;
    for (const auto& [name, server] : config->mcp_servers) out.push_back(from_config(name, server));
    return out;
}

std::expected<void, StoreError> ConfigServers::save(const std::vector<ServerSpec>& servers) const {
    std::map<std::string, app::McpServer> table;
    for (const auto& spec : servers) table.insert_or_assign(spec.name, to_config(spec));
    auto edited = store_.edit([&](app::Config& config) { config.mcp_servers = std::move(table); });
    if (!edited) return std::unexpected(edited.error().to_string());
    return {};
}

ToolFilter project_filter(app::ProjectSettings settings) {
    return [settings = std::move(settings)](std::string_view server, std::string_view tool) { return settings.mcp_tool_enabled(server, tool); };
}

std::string harness_tool_name(std::string_view server, std::string_view tool) { return "mcp__" + std::string(server) + "__" + std::string(tool); }

std::vector<std::string> session_disabled_tools(const app::ProjectSettings& settings) {
    std::vector<std::string> out(settings.disabled_tools.begin(), settings.disabled_tools.end());
    for (const auto& [server, tools] : settings.disabled_mcp_tools)
        for (const auto& tool : tools) out.push_back(harness_tool_name(server, tool));
    return out;
}

} // namespace central

} // namespace loa::mcp
