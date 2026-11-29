#include "panel/tools.hpp"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QProcess>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "core/main_window.hpp"
#include "kit/text.hpp"
#include "kit/widgets.hpp"
#include "loa/core/schema.hpp"
#include "loa/mcp/bridge.hpp"
#include "loa/mcp/central.hpp"
#include "loa/mcp/host_tools.hpp"
#include "loa/mcp/tool_filter.hpp"
#include "loa/remote/audit.hpp"
#include "loa/remote/config.hpp"
#include "loa/remote/resolve.hpp"
#include "loa/remote/tools.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/time.hpp"
#include "loa/trust/token.hpp"
#include "session/decisions.hpp"
#include "terminal/terminal.hpp"

namespace loa::ui {

namespace {

namespace fs = std::filesystem;
namespace bridge = mcp::bridge;
namespace central = mcp::central;
using core::DecisionStatus;

constexpr std::string_view OMP = "omp";
constexpr std::string_view PREFIX = "remote:";
constexpr std::string_view TRUST = "Trust", REJECT = "Reject";
constexpr std::size_t DESCRIPTION_CHARS = 160, AUDIT_ROWS = 200;

QString q(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

std::optional<fs::path> current_exe() {
#if defined(__linux__)
    std::error_code ec;
    auto exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) return exe;
#endif
    return std::nullopt;
}

fs::path home() { return runtime::fs::home().value_or(fs::path("/")); }

std::string title(const remote::Prompt& prompt) {
    if (const auto* p = std::get_if<remote::HostKeyPrompt>(&prompt))
        return p->change.kind == remote::HostKeyChange::Kind::new_key ? "Trust the host key of " + p->host + "?"
                                                                      : "The host key of " + p->host + " CHANGED";
    const auto& r = std::get<remote::ApprovalRequest>(prompt);
    switch (r.action) {
    case remote::Action::command: return "Run a command on " + r.host + "?";
    case remote::Action::write: return "Write a file on " + r.host + "?";
    case remote::Action::edit: return "Edit a file on " + r.host + "?";
    default: return "Allow " + std::string(remote::to_string(r.action)) + " on " + r.host + "?";
    }
}

std::string body(const remote::Prompt& prompt) {
    if (const auto* p = std::get_if<remote::HostKeyPrompt>(&prompt)) {
        std::string out = remote::host_name(p->hostname, p->port) + " presented " + p->key_type + " key\n" + p->fingerprint;
        if (p->change.kind == remote::HostKeyChange::Kind::new_key) return out + "\nNo key is on file for it yet.";
        out += "\nThis may be a man in the middle. Keys on file:";
        for (const auto& key : p->change.previous)
            out += "\n" + key.key_type + " " + key.fingerprint + " (" + key.file.string() + ":" + std::to_string(key.line) + ")";
        return out;
    }
    const auto& r = std::get<remote::ApprovalRequest>(prompt);
    return r.detail.empty() ? r.target : r.target + "\n" + r.detail;
}

std::string utc(std::chrono::system_clock::time_point at) {
    using namespace std::chrono;
    const std::int64_t secs = std::max<std::int64_t>(0, duration_cast<seconds>(at.time_since_epoch()).count());
    const year_month_day date{sys_days{days{secs / 86'400}}};
    const std::int64_t rest = secs % 86'400;
    char buf[48];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02u %02" PRId64 ":%02" PRId64 ":%02" PRId64 " UTC", static_cast<int>(date.year()),
                  static_cast<unsigned>(date.month()), static_cast<unsigned>(date.day()), rest / 3'600, rest / 60 % 60, rest % 60);
    return buf;
}

// Closes a remote card: answered with `answer`, or cancelled.
void finish(const LiveSession& s, core::NodeId decision, DecisionStatus status, const contracts::Answer* answer) {
    const bool waiting = s.writer->with_dom([&](const core::Dom& dom) {
        const auto* node = dom.get(decision);
        return node && node->str_attr(core::attr::STATUS) == core::as_str(DecisionStatus::Waiting);
    });
    if (!waiting) return;
    std::vector<core::Draft> drafts;
    if (answer) {
        drafts.push_back(core::Draft::set(decision, std::string(core::attr::ANSWER), core::Value(answer->values)));
        drafts.push_back(core::Draft::set(decision, std::string(core::attr::BY), core::Value(answer->by)));
        if (answer->reason) drafts.push_back(core::Draft::set(decision, std::string(core::attr::REASON), core::Value(*answer->reason)));
    }
    drafts.push_back(core::Draft::set(decision, std::string(core::attr::ENDED), core::Value(runtime::time::now_ms())));
    drafts.push_back(core::Draft::set(decision, std::string(core::attr::STATUS), core::Value(status)));
    for (auto& draft : drafts)
        if (!s.writer->commit(std::move(draft))) return;
}

QString status_text(const mcp::Status& status) {
    switch (status.kind) {
    case mcp::Status::Kind::Starting: return QStringLiteral("Starting");
    case mcp::Status::Kind::Running: return QStringLiteral("Running");
    case mcp::Status::Kind::Stopped: return QStringLiteral("Stopped");
    case mcp::Status::Kind::Error: return QStringLiteral("Error: ") + q(status.message);
    }
    return {};
}

QWidget* server_card(const QString& name, const QString& status, const std::vector<std::pair<std::string, std::string>>& tools,
                     std::vector<QWidget*> actions) {
    auto* w = new QWidget;
    auto* box = column(w, Size::s, Size::xs);
    box->addWidget(section_header(name, std::move(actions)));
    box->addWidget(label(status, "small", "muted"));
    for (const auto& [tool, description] : tools) {
        auto* l = label(q(tool) + QStringLiteral(" — ") + q(description), "small");
        l->setWordWrap(true);
        box->addWidget(l);
    }
    return card(w);
}

QWidget* row(std::vector<QWidget*> widgets) {
    auto* w = new QWidget;
    auto* box = new QHBoxLayout(w);
    box->setContentsMargins(0, 0, 0, 0);
    for (auto* each : widgets) box->addWidget(each);
    box->addStretch(1);
    return w;
}

} // namespace

std::string short_description(std::string_view text) {
    std::string_view line;
    while (!text.empty() && line.empty()) {
        const auto end = text.find('\n');
        line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        const auto a = line.find_first_not_of(" \t\r\v\f");
        line = a == std::string_view::npos ? std::string_view{} : line.substr(a, line.find_last_not_of(" \t\r\v\f") - a + 1);
    }
    std::size_t chars = 0;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if ((static_cast<unsigned char>(line[i]) & 0xC0U) == 0x80U) continue;
        if (chars++ == DESCRIPTION_CHARS) return std::string(line.substr(0, i)) + "\u2026";
    }
    return std::string(line);
}

Tools::Tools(Workbench& wb) : wb_(wb), project_(wb.runtime.project().value_or("")) {
    wb.tools = this;
    const auto audit_path = wb.services.data / "remote-audit.db";
    std::shared_ptr<remote::AuditSink> audit;
    if (auto opened = remote::AuditSink::open(audit_path)) {
        audit = std::shared_ptr<remote::AuditSink>(std::move(*opened));
    } else {
        wb.services.warnings.push_back("Can't open the remote audit log " + audit_path.string() + " (" + opened.error().message() +
                                       "); this run logs in memory");
        audit = std::make_shared<remote::MemoryAudit>();
    }
    queue_ = std::make_shared<remote::PromptQueue>();
    service_ = std::make_shared<remote::RemoteService>(std::make_shared<remote::HostRegistry>(), std::move(audit), queue_, queue_,
                                                       remote::RemoteServiceConfig::from_home(home()));
    remote_tools_ = std::make_shared<contracts::ToolSet>(remote::tool_set(service_));
    if (auto http = remote::RemoteHttp::start(*remote_tools_, executor()))
        http_ = std::make_shared<remote::RemoteHttp>(std::move(*http));
    else
        http_error_ = http.error();

    auto* box = column(this, Size::s, Size::s);
    std::vector<QWidget*> tabs;
    for (auto [id, name] : {std::pair{"builtin", "Built in"}, {"servers", "MCP servers"}, {"hosts", "Remote hosts"},
                            {"peers", "Peers"}, {"projects", "Per project"}})
        tabs.push_back(button(QString::fromLatin1(name), "ghost", [this, id = QString::fromLatin1(id)] { open(id); }));
    box->addWidget(row(std::move(tabs)));
    auto* content = new QWidget;
    body_ = column(content, Size::none, Size::m);
    box->addWidget(scroller(content), 1);

    reload_hosts();
    auto store = std::make_shared<central::ConfigServers>(wb.services.config);
    async(this, [store, manager = *wb.services.mcp] { return mcp::Registry::open(store, manager); },
          [this](mcp::Result<std::unique_ptr<mcp::Registry>> opened) {
              if (opened) servers_ = std::shared_ptr<mcp::Registry>(std::move(*opened));
              else notify(QStringLiteral("Can't load the MCP servers: ") + q(opened.error().to_string()));
              rebuild();
          });
    load_omp_tools();
    prompts_sub_.emplace(queue_->subscribe([this](std::uint64_t) { post(this, [this] { sync_prompts(); }); }));
    // MCP server events arrive on the manager's threads; bursts become one refresh.
    connect(&poll_, &QTimer::timeout, this, [this, events = std::make_shared<mcp::EventReceiver>(wb_.services.mcp->events())] {
        bool changed = false;
        while (events->recv(std::chrono::milliseconds{0})) changed = true;
        if (changed && isVisible()) rebuild();
    });
    poll_.start(100);

    wb.runtime.contribute.push_back(
        [this](contracts::SessionConfig& c, contracts::HostToolRouter& r, const Target& t) { contribute(c, r, t); });
    wb.decisions->routes.push_back(
        [this](const LiveSession& s, core::NodeId d, const contracts::Answer& a) { return answer_card(s, d, a); });
    connect(&wb.runtime, &SessionRuntime::sessionEvent, this, [this](const SessionEvent& e) {
        if (e.kind == SessionEvent::Kind::Closed && e.id) {
            queue_->deny_session(*e.id);
            service_->end_session(*e.id);
            if (http_) http_->forget(*e.id);
        } else if (e.kind == SessionEvent::Kind::Loaded && e.id) {
            // Waiting remote cards an earlier run raised died with it.
            const auto* s = wb_.runtime.get(*e.id);
            if (!s) return;
            for (const auto& node : s->dom.iter()) {
                const auto request = node.str_attr(core::attr::REQUEST_ID);
                if (node.kind != core::ElementKind::Decision || !request || !request->starts_with(PREFIX)) continue;
                const bool ours = std::ranges::any_of(cards_, [&](auto& c) { return c.second.first == *e.id && c.second.second == node.id; });
                if (!ours) finish(*s, node.id, DecisionStatus::Cancelled, nullptr);
            }
        }
    });
    connect(&wb.runtime, &SessionRuntime::cwdChanged, this, [this] { project_ = wb_.runtime.project().value_or(""); });

    const QString section = QStringLiteral("Tools");
    auto show = [this](const char* s) { return [this, s](const QString&) { open(QString::fromLatin1(s)); }; };
    wb.commands.add({.id = "tools.servers", .title = "MCP servers", .section = section, .run = show("servers")});
    wb.commands.add({.id = "tools.add-server", .title = "Add MCP server", .section = section, .run = show("servers")});
    wb.commands.add({.id = "tools.import-servers", .title = "Import MCP servers from .claude, .cursor, .codex", .section = section,
                     .run = [this](const QString&) {
                         section_ = QStringLiteral("import");
                         open(section_);
                     }});
    wb.commands.add({.id = "tools.hosts", .title = "Remote hosts", .section = section, .run = show("hosts")});
    wb.commands.add({.id = "tools.import-hosts", .title = "Import Remote hosts from ~/.ssh/config", .section = section,
                     .run = [this](const QString&) {
                         open(QStringLiteral("hosts"));
                         auto resolver = std::make_shared<remote::OpenSshCli>(home() / ".ssh" / "config");
                         edit_hosts([&](auto& entries) -> std::optional<std::string> {
                             const auto added = remote::import_aliases(entries, *resolver);
                             if (added.empty()) return "No new hosts in ~/.ssh/config";
                             return "Imported " + std::to_string(added.size()) +
                                    " hosts from ~/.ssh/config, read only until you open their limits";
                         });
                     }});
    wb.commands.add({.id = "tools.shell.", .section = section, .each = [this, section] {
                         std::vector<Command> out;
                         for (const auto& [host, _] : wb_.services.read_config().remote_hosts)
                             out.push_back({.id = "tools.shell." + q(host), .title = "Open a shell on " + q(host), .section = section,
                                            .run = [this, h = q(host)](const QString&) {
                                                wb_.terminals->open_remote(h);
                                                wb_.window->open_tab(QStringLiteral("terminal"));
                                            }});
                         return out;
                     }});
    wb.window->add_tab(QStringLiteral("tools"), QStringLiteral("Tools"), Icon::Wrench, this, true);
}

Tools::~Tools() = default;

void Tools::open(const QString& section) {
    if (!section.isEmpty()) section_ = section;
    if (section_ == QStringLiteral("import")) {
        auto files = std::make_shared<std::vector<mcp::import::ImportSource>>(mcp::import::defaults(home(), wb_.runtime.cwd()));
        async(this, [files] { return mcp::import::scan(*files); }, [this](auto scanned) {
            found_ = std::move(scanned.first);
            QStringList errors;
            for (const auto& e : scanned.second) errors << q(e.file.string()) + QStringLiteral(": ") + q(e.message);
            for (const auto& f : found_)
                if (!f.spec) errors << q(f.name) + QStringLiteral(" in ") + q(f.file.string()) + QStringLiteral(": ") + q(f.spec.error());
            if (!errors.isEmpty()) notify(QStringLiteral("Some entries can't be imported: ") + errors.join(QStringLiteral("; ")));
            rebuild();
        });
    }
    wb_.window->open_tab(QStringLiteral("tools"));
    rebuild();
}

std::optional<fs::path> Tools::omp() const {
    const auto* h = wb_.runtime.harness(OMP);
    if (!h || !h->available) return std::nullopt;
    return h->executable.value_or(fs::path(OMP));
}

void Tools::load_omp_tools() {
    auto program = omp();
    if (!program) return;
    auto config = bridge::OmpBridgeConfig::make(wb_.runtime.cwd(), wb_.services.data / "omp-bridge" / "tools");
    config.program = std::move(*program);
    spawn(this, bridge::list_omp_tools(std::move(config)), [this](mcp::Result<std::vector<contracts::HostToolSpec>> specs) {
        if (!specs) {
            omp_error_ = specs.error().to_string();
        } else {
            omp_tools_.emplace();
            for (const auto& spec : *specs) omp_tools_->emplace_back(spec.name, short_description(spec.description));
        }
        rebuild();
    });
}

void Tools::rebuild() {
    clear(body_);
    const auto s = section_;
    QWidget* page = s == QStringLiteral("builtin")   ? builtin_page()
                    : s == QStringLiteral("hosts")   ? hosts_page()
                    : s == QStringLiteral("peers")   ? peers_page()
                    : s == QStringLiteral("projects") ? projects_page()
                                                     : servers_page();
    body_->addWidget(page);
    body_->addStretch(1);
}

QWidget* Tools::builtin_page() {
    auto* w = new QWidget;
    auto* box = column(w, Size::none, Size::s);
    const auto* active = wb_.runtime.active();
    const std::string harness = active && active->harness_id() ? std::string(*active->harness_id())
                                                                 : wb_.runtime.next_harness().value_or("");
    box->addWidget(section_header(QStringLiteral("Built in tools of ") + (harness.empty() ? QStringLiteral("no harness") : q(harness))));
    if (harness != OMP) {
        box->addWidget(label(harness.empty() ? QStringLiteral("No harness is available")
                                             : q(harness) + QStringLiteral(" doesn't report its built in tools to the app"),
                             "small", "muted"));
    } else if (omp_tools_) {
        for (const auto& [name, description] : *omp_tools_) {
            auto* l = label(q(name) + QStringLiteral(" — ") + q(description), "small");
            l->setWordWrap(true);
            box->addWidget(l);
        }
    } else {
        box->addWidget(label(omp_error_ ? QStringLiteral("Can't read omp's tools: ") + q(*omp_error_)
                                        : omp() ? QStringLiteral("Reading omp's tools…") : QStringLiteral("omp isn't installed here"),
                             "small", "muted"));
    }
    return w;
}

QWidget* Tools::servers_page() {
    auto* w = new QWidget;
    auto* box = column(w, Size::none, Size::s);
    box->addWidget(section_header(QStringLiteral("MCP servers"),
                                  {button(QStringLiteral("Import…"), "ghost", [this] { open(QStringLiteral("import")); })}));
    // Add form: a name and a command (stdio) or URL (http).
    auto* name = new QLineEdit;
    name->setPlaceholderText(QStringLiteral("my-server"));
    auto* target = new QLineEdit;
    target->setPlaceholderText(QStringLiteral("npx -y @scope/server  or  https://host/mcp"));
    box->addWidget(row({name, target, button(QStringLiteral("Add"), "primary", [this, name, target] {
                            if (!servers_) return notify(QStringLiteral("The MCP servers are still loading"));
                            const auto text = target->text().trimmed().toStdString();
                            settings::app::McpServer config;
                            if (text.starts_with("http://") || text.starts_with("https://")) {
                                config.transport = contracts::McpHttp{text, {}};
                            } else {
                                const auto words = QProcess::splitCommand(target->text().trimmed());
                                if (words.isEmpty()) return notify(QStringLiteral("Give a command or URL"));
                                contracts::McpStdio stdio;
                                stdio.command = words.front().toStdString();
                                for (qsizetype i = 1; i < words.size(); ++i) stdio.args.push_back(words[i].toStdString());
                                config.transport = std::move(stdio);
                            }
                            auto spec = central::from_config(name->text().trimmed().toStdString(), config);
                            notify(QStringLiteral("Connecting to ") + q(spec.name) + QStringLiteral("…"));
                            async(this, [servers = servers_, spec] { return servers->add(spec); },
                                  [this, n = spec.name](mcp::Result<std::vector<mcp::model::Tool>> added) {
                                      notify(added ? QStringLiteral("Added %1 with %2 tools").arg(q(n)).arg(added->size())
                                                   : QStringLiteral("Can't add ") + q(n) + QStringLiteral(": ") + q(added.error().to_string()));
                                      rebuild();
                                  });
                        })}));
    if (section_ == QStringLiteral("import")) {
        for (const auto& f : found_) {
            if (!f.spec) continue;
            const char* app = f.app == mcp::import::App::Claude ? "Claude" : f.app == mcp::import::App::Cursor ? "Cursor" : "Codex";
            box->addWidget(row({label(q(f.name) + QStringLiteral(" · ") + QLatin1String(app) + QStringLiteral(" · ") + q(f.file.string()), "small"),
                                button(QStringLiteral("Import"), "ghost", [this, f] {
                                    if (!servers_) return;
                                    async(this, [servers = servers_, f] { return servers->import_found({f}); },
                                          [this](mcp::Result<mcp::import::ImportReport> report) {
                                              if (!report) notify(QStringLiteral("Can't import the servers: ") + q(report.error().to_string()));
                                              else notify(QStringLiteral("Imported %1 entries").arg(report->entries.size()));
                                              rebuild();
                                          });
                                })}));
        }
    }
    // App-hosted servers: the remote server and the omp bridge.
    std::vector<std::pair<std::string, std::string>> remote_tools;
    for (const auto& spec : remote_tools_->specs()) remote_tools.emplace_back(spec.name, short_description(spec.description));
    box->addWidget(server_card(q(remote::SERVER_NAME) + QStringLiteral(" (app)"),
                               http_ ? QStringLiteral("Running at ") + q(http_->url())
                                     : QStringLiteral("Error: ") + q(http_error_.value_or("not serving")),
                               remote_tools, {}));
    std::vector<std::pair<std::string, std::string>> bridged;
    for (auto name : bridge::DEFAULT_TOOLS) bridged.emplace_back(name, "omp's `" + std::string(name) + "` tool");
    box->addWidget(server_card(q(bridge::SERVER_NAME) + QStringLiteral(" bridge (app)"),
                               omp() ? QStringLiteral("Running") : QStringLiteral("Error: omp isn't installed"), bridged, {}));
    if (!servers_) {
        box->addWidget(label(QStringLiteral("Loading the MCP servers…"), "small", "muted"));
        return w;
    }
    for (const auto& view : wb_.services.mcp->view(mcp::AllowAll{})) {
        std::vector<std::pair<std::string, std::string>> tools;
        for (const auto& t : view.tools) tools.emplace_back(t.tool.name, short_description(t.tool.description.value_or("")));
        auto act = [this, name = view.spec.name](int what) {
            return [this, name, what] {
                async(this, [servers = servers_, name, what]() -> mcp::Result<> {
                          switch (what) {
                          case 0: return servers->set_enabled(name, true);
                          case 1: return servers->set_enabled(name, false);
                          case 2: return servers->manager().restart(name);
                          default: return servers->remove(name);
                          }
                      },
                      [this, name](mcp::Result<> r) {
                          if (!r) notify(q(name) + QStringLiteral(": ") + q(r.error().to_string()));
                          rebuild();
                      });
            };
        };
        const bool running = view.status.kind == mcp::Status::Kind::Running || view.status.kind == mcp::Status::Kind::Starting;
        box->addWidget(server_card(q(view.spec.name), status_text(view.status), tools,
                                   {running ? button(QStringLiteral("Stop"), "ghost", act(1)) : button(QStringLiteral("Start"), "ghost", act(0)),
                                    button(QStringLiteral("Restart"), "ghost", act(2)), button(QStringLiteral("Remove"), "danger", act(3))}));
    }
    return w;
}

QWidget* Tools::hosts_page() {
    auto* w = new QWidget;
    auto* box = column(w, Size::none, Size::s);
    box->addWidget(section_header(QStringLiteral("Remote hosts")));
    for (const auto& prompt : queue_->pending()) {
        auto* c = new QWidget;
        auto* cb = column(c, Size::s, Size::xs);
        cb->addWidget(label(q(title(prompt.prompt)), "body", "accent"));
        cb->addWidget(label(q(body(prompt.prompt)), "small"));
        std::vector<QWidget*> buttons;
        auto answer = [this, id = prompt.id](auto value) {
            return [this, id, value] {
                queue_->answer(id, value);
                cards_.erase(id);
                sync_prompts();
            };
        };
        if (std::holds_alternative<remote::HostKeyPrompt>(prompt.prompt)) {
            buttons = {button(q(TRUST), "primary", answer(true)), button(q(REJECT), "danger", answer(false))};
        } else {
            buttons = {button(QStringLiteral("Allow once"), "primary", answer(remote::Approval::allow_once())),
                       button(QStringLiteral("Allow for session"), "ghost", answer(remote::Approval::allow_session())),
                       button(QStringLiteral("Deny"), "danger", answer(remote::Approval::deny()))};
        }
        cb->addWidget(row(std::move(buttons)));
        box->addWidget(card(c, "warning"));
    }
    auto* fields = std::array{new QLineEdit, new QLineEdit, new QLineEdit, new QLineEdit}.data();
    const std::array<const char*, 4> holders{"alias", "hostname", "user (optional)", "port (optional)"};
    auto edits = std::make_shared<std::array<QLineEdit*, 4>>();
    for (std::size_t i = 0; i < 4; ++i) {
        (*edits)[i] = fields[i];
        fields[i]->setPlaceholderText(QString::fromLatin1(holders[i]));
    }
    box->addWidget(row({(*edits)[0], (*edits)[1], (*edits)[2], (*edits)[3], button(QStringLiteral("Add"), "primary", [this, edits] {
                            settings::app::RemoteHost host;
                            host.hostname = (*edits)[1]->text().trimmed().toStdString();
                            if (auto u = (*edits)[2]->text().trimmed(); !u.isEmpty()) host.user = u.toStdString();
                            if (auto p = (*edits)[3]->text().trimmed(); !p.isEmpty()) {
                                bool ok = false;
                                const auto port = p.toUShort(&ok);
                                if (!ok) return notify(QStringLiteral("The port must be a number"));
                                host.port = port;
                            }
                            const auto alias = (*edits)[0]->text().trimmed().toStdString();
                            if (alias.empty() || alias.find_first_of(" \t") != std::string::npos)
                                return notify(QStringLiteral("Give the host a one-word alias"));
                            edit_hosts([&](auto& entries) -> std::optional<std::string> {
                                entries.insert_or_assign(alias, host);
                                return std::nullopt;
                            });
                        })}));
    for (const auto& [alias, entry] : wb_.services.read_config().remote_hosts) {
        auto* c = new QWidget;
        auto* cb = column(c, Size::s, Size::xs);
        const QString a = q(alias);
        cb->addWidget(section_header(a, {button(QStringLiteral("Shell"), "ghost", [this, a] {
                                              wb_.terminals->open_remote(a);
                                              wb_.window->open_tab(QStringLiteral("terminal"));
                                          }),
                                          button(QStringLiteral("Audit"), "ghost", [this, alias] {
                                              async(this, [audit = service_->audit(), alias] {
                                                        remote::AuditQuery query{.host = alias, .limit = AUDIT_ROWS};
                                                        return audit->query(query);
                                                    },
                                                    [this, alias](auto records) {
                                                        if (!records) return notify(QStringLiteral("Can't read the audit log of ") + q(alias) +
                                                                                    QStringLiteral(": ") + q(records.error().message()));
                                                        audit_host_ = {alias};
                                                        audit_ = std::move(*records);
                                                        rebuild();
                                                    });
                                          }),
                                          button(QStringLiteral("Remove"), "danger", [this, alias] {
                                              edit_hosts([&](auto& entries) -> std::optional<std::string> {
                                                  entries.erase(alias);
                                                  return std::nullopt;
                                              });
                                              async(this, [service = service_, alias] { service->disconnect(alias); }, [] {});
                                          })}));
        cb->addWidget(label(q(entry.user ? *entry.user + "@" : std::string()) + q(entry.hostname) +
                                (entry.port ? QStringLiteral(":%1").arg(*entry.port) : QString()),
                            "small", "muted"));
        auto* read_only = new QCheckBox(QStringLiteral("Read only"));
        read_only->setChecked(entry.read_only);
        auto* auto_approve = new QCheckBox(QStringLiteral("Run without asking"));
        auto_approve->setChecked(entry.auto_approve);
        auto* paths = new ListEditor(QStringLiteral("Allowed path"));
        QStringList list;
        for (const auto& p : entry.allowed_paths) list << q(p);
        paths->set_items(list);
        auto* commands = new ListEditor(QStringLiteral("Allowed command"));
        list.clear();
        for (const auto& p : entry.commands) list << q(p);
        commands->set_items(list);
        auto save = [this, alias, read_only, auto_approve, paths, commands] {
            edit_hosts([&](auto& entries) -> std::optional<std::string> {
                auto it = entries.find(alias);
                if (it == entries.end()) return alias + " isn't a Remote host";
                it->second.read_only = read_only->isChecked();
                it->second.auto_approve = auto_approve->isChecked();
                it->second.allowed_paths.clear();
                for (const auto& p : paths->items()) it->second.allowed_paths.push_back(p.toStdString());
                it->second.commands.clear();
                for (const auto& p : commands->items()) it->second.commands.push_back(p.toStdString());
                return std::nullopt;
            });
        };
        cb->addWidget(row({read_only, auto_approve}));
        cb->addWidget(paths);
        cb->addWidget(commands);
        cb->addWidget(row({button(QStringLiteral("Save limits"), "ghost", save)}));
        if (audit_host_ == std::vector{alias})
            for (const auto& r : audit_)
                cb->addWidget(label(q(utc(r.at)) + QStringLiteral("  ") + q(remote::to_string(r.action)) + QStringLiteral("  ") + q(r.target) +
                                        QStringLiteral("  ") + q(remote::to_string(r.outcome)) + (r.detail.empty() ? QString() : QStringLiteral(": ") + q(r.detail)),
                                    "small", "muted"));
        box->addWidget(card(c));
    }
    return w;
}

// Per peer, the tools its live grants let the agent use: every tool needs drive on a session (or turn,
// project, future sessions); `remote` tools also need an SSH grant on a known host (exec for
// `remote_bash`, read otherwise); `surface_*` tools need view (screenshot) or drive on a surface of their server.
QWidget* Tools::peers_page() {
    auto* w = new QWidget;
    auto* box = column(w, Size::none, Size::s);
    box->addWidget(section_header(QStringLiteral("What each peer may use")));
    auto issued = wb_.services.grants->issued();
    if (!issued) {
        box->addWidget(label(QStringLiteral("Can't read the grants: ") + q(issued.error().to_string()), "small", "danger"));
        return w;
    }
    std::map<std::string, std::vector<const trust::Scope*>> scopes;
    const auto now = runtime::time::now_ms();
    for (const auto& record : *issued) {
        if (record.revoked_ms || (record.until_ms && *record.until_ms <= now) || !record.scopes) continue;
        for (const auto& scope : *record.scopes) scopes[record.holder.to_string()].push_back(&scope);
    }
    std::vector<std::string> hosts;
    for (const auto& [alias, _] : wb_.services.read_config().remote_hosts) hosts.push_back(alias);
    std::vector<std::pair<std::string, std::vector<std::string>>> servers{
        {std::string(remote::SERVER_NAME), {}}};
    for (const auto& spec : remote_tools_->specs()) servers[0].second.push_back(spec.name);
    for (const auto& view : wb_.services.mcp->view(mcp::AllowAll{})) {
        servers.push_back({view.spec.name, {}});
        for (const auto& t : view.tools) servers.back().second.push_back(t.tool.name);
    }
    if (scopes.empty()) box->addWidget(label(QStringLiteral("No peer holds a grant"), "small", "muted"));
    for (const auto& [key, held] : scopes) {
        auto may = [&](trust::Action action, auto&& fits) {
            return std::ranges::any_of(held, [&](const trust::Scope* s) { return s->actions.contains(action) && fits(s->resource); });
        };
        namespace r = trust::resource;
        const bool drive = may(trust::Action::drive, [](const trust::Resource& res) {
            return std::holds_alternative<r::Session>(res) || std::holds_alternative<r::Prompt>(res) ||
                   std::holds_alternative<r::Project>(res) || std::holds_alternative<r::FutureSessions>(res);
        });
        QStringList tools;
        if (drive) tools << QStringLiteral("all built in tools");
        for (const auto& [server, names] : drive ? servers : decltype(servers){}) {
            for (const auto& tool : names) {
                bool allowed = true;
                if (server == trust::REMOTE_SERVER) {
                    allowed = may(tool == remote::REMOTE_BASH ? trust::Action::exec : trust::Action::read, [&](const trust::Resource& res) {
                        const auto* ssh = std::get_if<r::Ssh>(&res);
                        return ssh && std::ranges::find(hosts, ssh->host) != hosts.end();
                    });
                } else if (tool.starts_with("surface_")) {
                    const std::string prefix = "surface://" + server + "/";
                    allowed = may(tool == "surface_screenshot" ? trust::Action::view : trust::Action::drive, [&](const trust::Resource& res) {
                        const auto* s = std::get_if<r::Surface>(&res);
                        return s && s->uri.starts_with(prefix);
                    });
                }
                if (allowed) tools << q(server) + QStringLiteral("/") + q(tool);
            }
        }
        auto* l = label(q(key.substr(0, 8)) + QStringLiteral(": ") + (tools.isEmpty() ? QStringLiteral("no tools") : tools.join(QStringLiteral(", "))),
                        "small");
        l->setWordWrap(true);
        box->addWidget(l);
    }
    return w;
}

QWidget* Tools::projects_page() {
    auto* w = new QWidget;
    auto* box = column(w, Size::none, Size::s);
    const auto config = wb_.services.read_config();
    auto* pick = new QComboBox;
    std::set<std::string> ids{project_};
    for (const auto& [id, _] : config.projects) ids.insert(id);
    for (const auto& id : ids) pick->addItem(id.empty() ? QStringLiteral("Defaults") : q(id), q(id));
    pick->setCurrentIndex(pick->findData(q(project_)));
    connect(pick, &QComboBox::activated, this, [this, pick] {
        project_ = pick->currentData().toString().toStdString();
        QTimer::singleShot(0, this, [this] { rebuild(); });
    });
    box->addWidget(section_header(QStringLiteral("Tools per project"), {pick}));
    const auto settings = config.project(project_);
    auto toggle = [this, box](const QString& text, bool on, std::function<void(settings::app::ProjectSettings&, bool)> set) {
        auto* check = new QCheckBox(text);
        check->setChecked(on);
        connect(check, &QCheckBox::toggled, this, [this, set = std::move(set)](bool enabled) {
            wb_.services.edit_config("tool toggles", [&](settings::app::Config& c) { set(c.projects[project_], enabled); });
        });
        box->addWidget(check);
    };
    if (omp_tools_)
        for (const auto& [name, _] : *omp_tools_)
            toggle(q(name), !settings.disabled_tools.contains(name), [name](auto& s, bool on) {
                if (on) s.disabled_tools.erase(name);
                else s.disabled_tools.insert(name);
            });
    auto mcp_toggle = [&](const std::string& server, const std::string& tool) {
        toggle(q(server) + QStringLiteral("/") + q(tool), settings.mcp_tool_enabled(server, tool), [server, tool](auto& s, bool on) {
            auto& off = s.disabled_mcp_tools[server];
            if (on) off.erase(tool);
            else off.insert(tool);
            if (off.empty()) s.disabled_mcp_tools.erase(server);
        });
    };
    for (const auto& spec : remote_tools_->specs()) mcp_toggle(std::string(remote::SERVER_NAME), spec.name);
    for (auto name : bridge::DEFAULT_TOOLS) mcp_toggle(std::string(bridge::SERVER_NAME), std::string(name));
    for (const auto& view : wb_.services.mcp->view(mcp::AllowAll{}))
        for (const auto& t : view.tools) mcp_toggle(view.spec.name, t.tool.name);
    return w;
}

void Tools::reload_hosts() {
    const auto config = wb_.services.read_config();
    remote::OpenSshCli resolver(home() / ".ssh" / "config");
    auto [hosts, failed] = remote::load(config.remote_hosts, resolver);
    service_->hosts()->replace_all(std::move(hosts));
    QStringList list;
    for (const auto& [name, error] : failed) list << q(name) + QStringLiteral(": ") + q(error.message());
    if (!list.isEmpty()) notify(QStringLiteral("Some Remote hosts can't be reached as configured: ") + list.join(QStringLiteral("; ")));
}

void Tools::edit_hosts(const std::function<std::optional<std::string>(std::map<std::string, settings::app::RemoteHost>&)>& change) {
    std::optional<std::string> note;
    if (!wb_.services.edit_config("Remote hosts", [&](settings::app::Config& c) { note = change(c.remote_hosts); })) return;
    if (note) notify(q(*note));
    reload_hosts();
    rebuild();
}

// Raises a card in its session for each new question and cancels the cards of questions that went away.
void Tools::sync_prompts() {
    const auto pending = queue_->pending();
    std::set<std::uint64_t> ids;
    for (const auto& p : pending) ids.insert(p.id);
    for (auto it = cards_.begin(); it != cards_.end();) {
        if (ids.contains(it->first)) {
            ++it;
            continue;
        }
        if (const auto* s = wb_.runtime.get(it->second.first)) finish(*s, it->second.second, DecisionStatus::Cancelled, nullptr);
        it = cards_.erase(it);
    }
    bool fresh = false;
    for (const auto& prompt : pending) {
        if (!seen_.insert(prompt.id).second) continue;
        fresh = true;
        const LiveSession* target = nullptr;
        if (const auto* r = std::get_if<remote::ApprovalRequest>(&prompt.prompt)) target = wb_.runtime.get(r->session_id);
        else if (const auto* a = wb_.runtime.active(); a && a->busy) target = a;
        else
            for (const auto& [_, s] : wb_.runtime.sessions())
                if (s.busy) target = &s;
        if (!target) continue;
        auto turns = dom_turns(target->dom);
        const auto* root = target->dom.root();
        if (turns.empty() && !root) continue;
        const bool host_key = std::holds_alternative<remote::HostKeyPrompt>(prompt.prompt);
        const auto options = host_key ? std::vector<std::string>{std::string(TRUST), std::string(REJECT)}
                                      : std::vector<std::string>{std::string(core::answer::ALLOW_ONCE), std::string(core::answer::ALLOW_SESSION),
                                                                 std::string(core::answer::DENY)};
        core::Attrs attrs{
            {std::string(core::attr::KIND), core::Value(host_key ? core::DecisionKind::Question : core::DecisionKind::Approval)},
            {std::string(core::attr::STATUS), core::Value(DecisionStatus::Waiting)},
            {std::string(core::attr::TITLE), core::Value(title(prompt.prompt))},
            {std::string(core::attr::OPTIONS), core::Value(options)},
            {std::string(core::attr::REQUEST_ID), core::Value(std::string(PREFIX) + std::to_string(prompt.id))},
            {std::string(core::attr::CREATED), core::Value(runtime::time::now_ms())},
        };
        auto committed = target->writer->commit(core::Draft::insert(turns.empty() ? root->id : turns.back()->id,
                                                                    core::ElementKind::Decision, std::move(attrs), body(prompt.prompt)));
        if (committed) cards_.insert_or_assign(prompt.id, std::pair{target->id, committed->node});
    }
    std::erase_if(seen_, [&](std::uint64_t id) { return !ids.contains(id); });
    if (fresh && !pending.empty()) {
        notify(QStringLiteral("Remote host question waiting: ") + q(title(pending.back().prompt)));
        open(QStringLiteral("hosts"));
    } else if (section_ == QStringLiteral("hosts")) {
        rebuild();
    }
}

bool Tools::answer_card(const LiveSession& s, core::NodeId decision, const contracts::Answer& answer) {
    const auto* node = s.dom.get(decision);
    const auto request = node ? node->str_attr(core::attr::REQUEST_ID) : std::nullopt;
    if (!request || !request->starts_with(PREFIX)) return false;
    auto it = std::ranges::find_if(cards_, [&](auto& c) { return c.second.first == s.id && c.second.second == decision; });
    std::optional<remote::Prompt> prompt;
    if (it != cards_.end())
        for (auto& p : queue_->pending())
            if (p.id == it->first) prompt = std::move(p.prompt);
    bool taken = false;
    const std::string value = answer.values.empty() ? std::string() : answer.values.front();
    if (prompt && std::holds_alternative<remote::HostKeyPrompt>(*prompt)) taken = queue_->answer(it->first, value == TRUST);
    else if (prompt)
        taken = queue_->answer(it->first, remote::Approval::from_answer(value, answer.reason).value_or(remote::Approval::deny(answer.reason)));
    if (it != cards_.end()) cards_.erase(it);
    finish(s, decision, taken ? DecisionStatus::Answered : DecisionStatus::Cancelled, taken ? &answer : nullptr);
    if (!taken) notify(QStringLiteral("This remote host question is no longer waiting"));
    return true;
}

void Tools::contribute(contracts::SessionConfig& config, contracts::HostToolRouter& router, const Target& target) const {
    const auto* caps = target.capabilities;
    // A harness that takes neither MCP servers nor host tools runs without the app's tools.
    if (!caps || (!caps->mcp_servers && !caps->host_tools)) return;
    const auto settings = wb_.services.read_config().project(config.project.value_or(wb_.runtime.project().value_or("")));
    for (auto& name : central::session_disabled_tools(settings))
        if (std::ranges::find(config.disabled_tools, name) == config.disabled_tools.end()) config.disabled_tools.push_back(std::move(name));
    if (!caps->mcp_servers) {
        // Host tools: the MCP servers' and the remote server's tools through the router.
        auto mcp = std::make_shared<mcp::host_tools::McpHostTools>(*wb_.services.mcp, central::project_filter(settings));
        for (const auto& spec : mcp->specs()) (void)router.add(spec, mcp);
        for (auto& spec : remote_tools_->specs())
            if (settings.mcp_tool_enabled(remote::SERVER_NAME, spec.name)) (void)router.add(std::move(spec), remote_tools_);
        return;
    }
    for (const auto& spec : wb_.services.mcp->specs())
        if (spec.enabled) config.mcp_servers.push_back(central::session_spec(spec));
    if (http_) config.mcp_servers.push_back(http_->session_spec(config.session_id));
    if (target.harness == OMP) return;
    auto program = omp();
    auto exe = current_exe();
    if (!program || !exe) return;
    auto bridged = bridge::OmpBridgeConfig::make(config.cwd, wb_.services.data / "omp-bridge" / config.session_id);
    bridged.program = std::move(*program);
    std::erase_if(bridged.tools, [&](const std::string& tool) { return !settings.mcp_tool_enabled(bridge::SERVER_NAME, tool); });
    static constexpr std::array<std::string_view, 1> ARGS{"omp-bridge"};
    if (!bridged.tools.empty()) config.mcp_servers.push_back(bridged.session_spec(*exe, ARGS));
}

} // namespace loa::ui
