#pragma once

// The app's central config as the server store, and its per project tool toggles.

#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/mcp/registry.hpp"
#include "loa/mcp/spec.hpp"
#include "loa/mcp/tool_filter.hpp"
#include "loa/settings/app/store.hpp"

namespace loa::mcp::central {

// A server of the central config, returned even when it doesn't validate (the manager refuses it).
[[nodiscard]] ServerSpec from_config(std::string_view name, const settings::app::McpServer& server);
// A stdio server's working directory is dropped.
[[nodiscard]] contracts::McpTransport transport(const ServerSpec& spec);
[[nodiscard]] settings::app::McpServer to_config(const ServerSpec& spec);
[[nodiscard]] contracts::McpServerSpec session_spec(const ServerSpec& spec);
[[nodiscard]] ServerSpec from_session_spec(const contracts::McpServerSpec& spec);

// The `mcp_servers` table of the central config; a save replaces only that table.
class ConfigServers final : public ServerStore {
  public:
    explicit ConfigServers(settings::app::ConfigStore store) : store_(std::move(store)) {}
    [[nodiscard]] std::expected<std::vector<ServerSpec>, StoreError> load() const override;
    [[nodiscard]] std::expected<void, StoreError> save(const std::vector<ServerSpec>& servers) const override;

  private:
    settings::app::ConfigStore store_;
};

// The MCP tool toggles of one project.
[[nodiscard]] ToolFilter project_filter(settings::app::ProjectSettings settings);

// Claude Code's `mcp__server__tool`.
[[nodiscard]] std::string harness_tool_name(std::string_view server, std::string_view tool);
// Built in tools as they are, MCP tools as `harness_tool_name`s.
[[nodiscard]] std::vector<std::string> session_disabled_tools(const settings::app::ProjectSettings& settings);

} // namespace loa::mcp::central
