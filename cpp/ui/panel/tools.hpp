#pragma once

// The Tools panel tab and the tools every session gets: the harness's built-in tools and the app's,
// the registered MCP servers (add, start/stop/restart/remove, import from Claude/Cursor/Codex), the
// app-hosted `remote` SSH server (Remote hosts with their limits, `~/.ssh/config` import, audit log,
// host-key and approval questions as decision cards), the omp tools bridge for other harnesses, which
// tools each peer's grants allow, and per-project tool toggles. The Remote shell tab opens terminals
// on Remote hosts.

#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <QTimer>
#include <QWidget>

#include "core/workbench.hpp"
#include "loa/contracts/tools.hpp"
#include "loa/mcp/mcp.hpp"
#include "loa/remote/remote.hpp"
#include "kit/theme.hpp"
#include "session/runtime.hpp"

class QPushButton;
class QStackedWidget;
class QVBoxLayout;

namespace loa::ui {

// The first non-blank line of a tool description, cut to 160 characters.
[[nodiscard]] std::string short_description(std::string_view text);

// A tool the app itself hosts (e.g. `sandbox_task`), listed under the built in tools with the
// state of what backs it.
struct AppTool {
    struct Detail {
        QString label, state, text;
        Role role = Role::text3;
    };
    std::string name, description;
    std::vector<Detail> details;
};

class Tools : public QWidget {
    Q_OBJECT
  public:
    explicit Tools(Workbench& wb);
    ~Tools() override;

    [[nodiscard]] remote::Service& remote() const { return *service_; }
    // Shows the tab on a section: builtin, servers, hosts, peers, projects.
    void open(const QString& section = {});
    // Lists (or replaces, by name) an app-hosted tool on the built in page.
    void set_app_tool(AppTool tool);

  private:
    void rebuild();
    std::map<std::string, AppTool> app_tools_;
    QWidget* builtin_page();
    QWidget* servers_page();
    QWidget* hosts_page();
    QWidget* peers_page();
    QWidget* projects_page();
    void reload_hosts();
    void sync_prompts();
    void load_omp_tools();
    void edit_hosts(const std::function<std::optional<std::string>(std::map<std::string, settings::RemoteHost>&)>& change);
    bool answer_card(const LiveSession& s, core::NodeId decision, const contracts::Answer& answer);
    void contribute(contracts::SessionConfig& config, const Target& target) const;
    [[nodiscard]] std::optional<std::filesystem::path> omp() const;

    Workbench& wb_;
    std::shared_ptr<remote::Service> service_;
    std::vector<contracts::ToolSpec> remote_tools_;
    std::shared_ptr<remote::RemoteHttp> http_;
    std::optional<std::string> http_error_;
    std::optional<std::vector<std::pair<std::string, std::string>>> omp_tools_;
    std::optional<std::string> omp_error_;
    std::vector<mcp::import::Found> found_;
    std::map<std::uint64_t, std::pair<SessionId, core::NodeId>> cards_;
    std::set<std::uint64_t> seen_;
    std::string project_;
    QString section_ = QStringLiteral("servers");
    std::vector<std::string> audit_host_;
    std::vector<remote::AuditRecord> audit_;
    std::shared_ptr<std::atomic<bool>> mcp_changed_ = std::make_shared<std::atomic<bool>>(false);
    QTimer poll_;
    QVBoxLayout* body_;
    std::vector<std::pair<QString, QPushButton*>> tabs_;
};

} // namespace loa::ui
