#include "settings/peers.hpp"
#include "settings/peer_view.hpp"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QSpinBox>
#include <QScrollBar>
#include <QTimer>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "core/main_window.hpp"
#include "core/workbench.hpp"
#include "kit/text.hpp"
#include "kit/widgets.hpp"
#include "loa/bus/bus.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/contracts/session.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/util.hpp"
#include "loa/session/session.hpp"
#include "session/decisions.hpp"
#include "session/runtime.hpp"
#include "session/sessions.hpp"
#include "settings/settings.hpp"

namespace loa::ui {

namespace {

namespace res = trust::resource;
using trust::Action;

template <class... F>
struct overloaded : F... {
    using F::operator()...;
};

// The app version peers see.
constexpr std::string_view APP_VERSION = "0.1.0";
// Recents ids of peers' sessions: `peer:<node key>:<session id>`.
constexpr std::string_view RECENT_PREFIX = "peer:";
// How often the node's event queue is drained.
constexpr int EVENT_POLL_MS = 100;

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }
std::string str(const QString& s) { return s.trimmed().toStdString(); }

QString when(std::int64_t ms) { return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("yyyy-MM-dd hh:mm")); }

// This node's sessions as peers see them: every session in the library, live or only journaled. Peers'
// requests open a session's writer through the library, so their changes are journaled like the user's.
class LibrarySessions final : public p2p::LocalSessions {
  public:
    explicit LibrarySessions(std::shared_ptr<session::Library> library) : library_(std::move(library)) {}

    // Newest first, then by id.
    [[nodiscard]] std::vector<p2p::LocalSession> sessions() const override {
        auto listings = library_->list();
        if (!listings) return {};
        std::vector<p2p::LocalSession> out;
        for (const auto& meta : *listings) {
            if (!meta.error.empty()) continue;
            std::optional<p2p::LocalSession> found;
            if (auto live = library_->live(meta.id)) {
                if (live->is_writer())
                    found = live->with_dom([](const core::Dom& dom) { return p2p::LocalSession::from_dom(dom); });
            } else {
                found = closed(meta.id, meta.last_seq);
            }
            if (found) out.push_back(std::move(*found));
        }
        std::ranges::sort(out, [](const p2p::LocalSession& a, const p2p::LocalSession& b) {
            if (a.facts.created_ms != b.facts.created_ms) return a.facts.created_ms > b.facts.created_ms;
            return a.facts.id < b.facts.id;
        });
        return out;
    }

    [[nodiscard]] std::shared_ptr<bus::SessionWriter> writer(std::string_view id) const override {
        auto live = library_->open(id);
        if (!live || !(*live)->is_writer()) return nullptr;
        return *live;
    }

  private:
    // `id` at journal sequence `seq`, read again only when the journal moved.
    [[nodiscard]] std::optional<p2p::LocalSession> closed(const std::string& id, std::uint64_t seq) const {
        std::lock_guard lock(mutex_);
        if (auto it = cache_.find(id); it != cache_.end() && it->second.last_seq == seq) return it->second;
        auto dom = library_->load(id);
        if (!dom) return std::nullopt;
        auto found = p2p::LocalSession::from_dom(*dom);
        if (found) cache_.insert_or_assign(id, *found);
        return found;
    }

    std::shared_ptr<session::Library> library_;
    mutable std::mutex mutex_;
    mutable std::map<std::string, p2p::LocalSession, std::less<>> cache_;
};

// What the grant form offers; the actions each gives depend on the resource.
enum class Permission { view, suggest, drive, fork };
constexpr std::array<const char*, 4> PERMISSIONS{"View", "Suggest", "Drive", "Fork"};

// The actions `permission` gives on `resource`; the reason it can't otherwise.
std::expected<std::vector<Action>, QString> grant_actions(Permission permission, const trust::Resource& resource) {
    const bool sandbox = std::holds_alternative<res::Sandbox>(resource);
    const bool ssh = std::holds_alternative<res::Ssh>(resource);
    const bool folder = std::holds_alternative<res::Folder>(resource);
    const bool surface = std::holds_alternative<res::Surface>(resource);
    if (sandbox) {
        if (permission == Permission::drive) return std::vector{Action::exec};
        return std::unexpected(QStringLiteral("a sandbox grant only runs tasks (drive)"));
    }
    if ((ssh || folder) && permission == Permission::view) return std::vector{Action::read};
    if (folder && permission == Permission::drive) return std::vector{Action::read, Action::write};
    if (ssh && permission == Permission::drive) return std::vector{Action::read, Action::write, Action::exec};
    if ((ssh || surface || folder) && (permission == Permission::suggest || permission == Permission::fork))
        return std::unexpected(QStringLiteral("%1 does not apply to this resource").arg(QLatin1String(PERMISSIONS[static_cast<int>(permission)])));
    static constexpr std::array<Action, 4> plain{Action::view, Action::suggest, Action::drive, Action::fork};
    return std::vector{plain[static_cast<int>(permission)]};
}

// The strongest permission among `granted`.
QString permission_name(const trust::ActionSet& granted) {
    if (granted.contains(Action::drive) || granted.contains(Action::exec) || granted.contains(Action::write)) return QStringLiteral("drive");
    if (granted.contains(Action::suggest)) return QStringLiteral("suggest");
    if (granted.contains(Action::fork)) return QStringLiteral("fork");
    return QStringLiteral("view");
}

QString resource_label(const trust::Resource& resource, const std::vector<std::pair<trust::Resource, std::string>>& labels) {
    for (const auto& [r, label] : labels)
        if (r == resource || (std::holds_alternative<res::FutureSessions>(r) && std::holds_alternative<res::FutureSessions>(resource)))
            return qs(label);
    return std::visit(overloaded{
                          [](const res::Session& s) { return QStringLiteral("Session ") + qs(s.id); },
                          [](const res::Prompt& p) { return QStringLiteral("Prompt %1 of session %2").arg(p.turn.value).arg(qs(p.session)); },
                          [](const res::Project& p) { return QStringLiteral("Project ") + qs(p.id); },
                          [](const res::FutureSessions&) { return QStringLiteral("Every future session"); },
                          [](const res::Ssh& s) { return QStringLiteral("SSH ") + qs(s.host); },
                          [](const res::Surface& s) { return qs(s.uri); },
                          [](const res::Sandbox&) { return qs(p2p::SANDBOX_LABEL); },
                          [](const res::Folder& f) { return QStringLiteral("Folder ") + qs(f.path); },
                      },
                      resource);
}

// A folder of this node a grant may name: an absolute path to an existing folder, links resolved.
std::expected<std::string, QString> local_folder(const QString& typed) {
    const std::string path = str(typed);
    if (!std::filesystem::path(path).is_absolute()) return std::unexpected(QStringLiteral("Can't share \"%1\": give the folder's full path").arg(qs(path)));
    auto real = runtime::fs::canonicalize(path);
    if (!real) return std::unexpected(QStringLiteral("Can't share %1: %2").arg(qs(path), qs(real.error().msg)));
    std::error_code ec;
    if (!std::filesystem::is_directory(*real, ec)) return std::unexpected(QStringLiteral("Can't share %1: not a folder").arg(qs(path)));
    return real->string();
}

QString availability(const p2p::Availability& a) {
    switch (a.state) {
    case p2p::Availability::State::off: return QStringLiteral("off: ") + qs(a.detail);
    case p2p::Availability::State::active: return qs(a.detail);
    case p2p::Availability::State::failed: return QStringLiteral("failed: ") + qs(a.detail);
    }
    return qs(a.detail);
}

QString endpoint_text(const p2p::Endpoint& endpoint) {
    return std::visit(overloaded{
                          [](const p2p::endpoint::Stopped&) { return QStringLiteral("stopped"); },
                          [](const p2p::endpoint::Starting&) { return QStringLiteral("starting"); },
                          [](const p2p::endpoint::Listening& l) {
                              QStringList udp;
                              for (const auto& addr : l.udp) udp << qs(addr);
                              return QStringLiteral("UDP %1 · TCP %2").arg(udp.join(QStringLiteral(", ")), qs(l.tcp));
                          },
                          [](const p2p::endpoint::Failed& f) { return QStringLiteral("failed: ") + qs(f.error); },
                      },
                      endpoint);
}

QString key_source_text(const trust::KeySource& source) {
    return std::visit(overloaded{
                          [](const trust::key_source::Keychain&) { return QStringLiteral("OS keychain"); },
                          [](const trust::key_source::File& f) {
                              return QStringLiteral("%1 (keychain unavailable: %2)").arg(qs(f.path.string()), qs(f.keychain_error));
                          },
                          [](const trust::key_source::Memory& m) { return QStringLiteral("in memory only (%1)").arg(qs(m.reason)); },
                      },
                      source);
}

std::string source_text(p2p::DiscoverySource source) {
    switch (source) {
    case p2p::DiscoverySource::manual: return "manual";
    case p2p::DiscoverySource::mdns: return "LAN";
    case p2p::DiscoverySource::tailscale: return "tailnet";
    }
    return {};
}

QString transport_text(const std::optional<p2p::TransportKind>& kind) {
    if (!kind) return QStringLiteral("not connected");
    switch (*kind) {
    case p2p::TransportKind::quic: return QStringLiteral("direct");
    case p2p::TransportKind::relay: return QStringLiteral("relay");
    case p2p::TransportKind::tcp: return QStringLiteral("TCP fallback");
    }
    return {};
}

// Items side by side; the one at `stretch` (the name column) takes the free width.
QWidget* row(std::initializer_list<QWidget*> items, int stretch = 0) {
    auto* w = new QWidget;
    auto* box = new QHBoxLayout(w);
    box->setContentsMargins(0, 0, 0, 0);
    int i = 0;
    for (auto* item : items) box->addWidget(item, i++ == stretch ? 1 : 0);
    return w;
}

// Title over a faint caption; both wrap, long keys at any character, so a narrow column keeps its buttons.
QWidget* titled(const QString& title, const QString& detail) {
    auto* w = new QWidget;
    auto* box = column(w, Size::xs, Size::xs);
    box->setContentsMargins(0, 0, 0, 0);
    auto* big = label(title);
    big->setWordWrap(true);
    box->addWidget(big);
    QString breakable;
    for (const auto ch : detail) breakable += ch.isSpace() ? QString(ch) : QString(ch) + QChar(0x200B);
    auto* small = label(breakable, "caption", "muted");
    small->setWordWrap(true);
    small->setTextInteractionFlags(Qt::TextSelectableByMouse);
    box->addWidget(small);
    w->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    return w;
}

QWidget* section(const QString& title, QWidget* content, std::vector<QWidget*> actions = {}) {
    auto* w = new QWidget;
    auto* box = column(w, Size::xs, Size::s);
    box->setContentsMargins(0, 0, 0, 0);
    box->addWidget(section_header(title, actions));
    box->addWidget(card(content));
    return w;
}

QVBoxLayout* stack(QWidget* w) {
    auto* box = column(w, Size::xs, Size::s);
    box->setContentsMargins(0, 0, 0, 0);
    return box;
}

// A peer's shared folder: its listing, a file opened as text and, with write access, saved.
class FolderDialog final : public QDialog {
  public:
    FolderDialog(std::shared_ptr<p2p::Node> node, p2p::SharedFolder folder, QWidget* parent)
        : QDialog(parent), node_(std::move(node)), folder_(std::move(folder)), peer_(node_->peer_name(folder_.peer)) {
        setAttribute(Qt::WA_DeleteOnClose);
        auto* box = column(this);
        where_ = label({}, "label", "muted");
        box->addWidget(row({where_, button(QStringLiteral("Up"), "ghost", [this] { up(); }),
                            button(QStringLiteral("Refresh"), "ghost", [this] { list(); })}));
        entries_ = new QListWidget;
        box->addWidget(entries_, 1);
        text_ = new QPlainTextEdit;
        text_->setReadOnly(!folder_.can_write);
        box->addWidget(text_, 2);
        save_ = button(QStringLiteral("Save"), "primary", folder_.can_write ? Callback([this] { save(); }) : Callback{});
        box->addWidget(row({label(folder_.can_write ? QString() : QStringLiteral("View only"), "caption", "muted"), save_}));
        save_->setEnabled(false); // until a text file is open
        connect(entries_, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) { enter(item); });
        // A single click opens a file; folders open on activation, so a double click enters one level only.
        connect(entries_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
            if (!item->data(Qt::UserRole + 1).toBool()) enter(item);
        });
        list();
    }

  private:
    [[nodiscard]] std::string at(const QString& name) const { return path_.empty() ? str(name) : path_ + "/" + str(name); }

    void list() {
        where_->setText(QStringLiteral("%1 › %2/%3").arg(qs(peer_), qs(folder_.path), qs(path_)));
        async(this, [node = node_, peer = folder_.peer.to_string(), folder = folder_.path, path = path_] {
            return node->list_folder(peer, folder, path);
        }, [this](p2p::Result<std::vector<p2p::FolderEntry>> r) {
            entries_->clear();
            if (!r) return notify(QStringLiteral("Can't list the folder: ") + qs(r.error().to_string()));
            for (const auto& e : *r) {
                auto* item = new QListWidgetItem(e.dir ? qs(e.name) + QLatin1Char('/') : QStringLiteral("%1  (%2)").arg(qs(e.name), format_bytes(e.size)));
                item->setData(Qt::UserRole, qs(e.name));
                item->setData(Qt::UserRole + 1, e.dir);
                entries_->addItem(item);
            }
        });
    }

    void up() {
        if (path_.empty()) return;
        const auto slash = path_.rfind('/');
        path_ = slash == std::string::npos ? std::string() : path_.substr(0, slash);
        list();
    }

    void enter(QListWidgetItem* item) {
        const auto name = item->data(Qt::UserRole).toString();
        if (item->data(Qt::UserRole + 1).toBool()) {
            path_ = at(name);
            return list();
        }
        file_ = at(name);
        async(this, [node = node_, peer = folder_.peer.to_string(), folder = folder_.path, file = file_] {
            return node->read_folder_file(peer, folder, file);
        }, [this](p2p::Result<p2p::Bytes> r) {
            if (!r) return notify(QStringLiteral("Can't open the file: ") + qs(r.error().to_string()));
            const auto bytes = QByteArray(reinterpret_cast<const char*>(r->data()), static_cast<qsizetype>(r->size()));
            const bool text = QString::fromUtf8(bytes).toUtf8() == bytes;
            text_->setPlainText(text ? QString::fromUtf8(bytes) : QStringLiteral("Binary file, %1").arg(format_bytes(r->size())));
            text_->setReadOnly(!text || !folder_.can_write);
            save_->setEnabled(!text_->isReadOnly());
        });
    }

    void save() {
        if (file_.empty() || text_->isReadOnly()) return;
        const auto bytes = text_->toPlainText().toUtf8();
        async(this, [node = node_, peer = folder_.peer.to_string(), folder = folder_.path, file = file_,
                     data = std::vector<std::uint8_t>(bytes.begin(), bytes.end())] {
            return node->write_folder_file(peer, folder, file, data);
        }, [this](p2p::Result<> r) {
            r ? notify_ok(QStringLiteral("Saved ") + qs(file_)) : notify(QStringLiteral("Can't save: ") + qs(r.error().to_string()));
        });
    }

    std::shared_ptr<p2p::Node> node_;
    p2p::SharedFolder folder_;
    std::string peer_;
    std::string path_, file_;
    QLabel* where_;
    QListWidget* entries_;
    QPlainTextEdit* text_;
    QPushButton* save_;
};

} // namespace

Peers::Peers(Workbench& wb) : wb_(wb), poll_(new QTimer(this)) {
    auto* content = new QWidget;
    body_ = column(content, Size::m, Size::l);
    auto* outer = column(this, Size::xs, Size::xs);
    outer->setContentsMargins(0, 0, 0, 0);
    auto* scroll = scroller(content);
    outer->addWidget(scroll);
    connect(scroll->verticalScrollBar(), &QScrollBar::rangeChanged, this, [this, bar = scroll->verticalScrollBar()] {
        if (restore_) bar->setValue(*restore_);
    });
    wb_.peers = this;
    connect(poll_, &QTimer::timeout, this, [this] { poll(); });
    poll_->start(EVENT_POLL_MS);
    if (wb_.sessions)
        wb_.sessions->open_remote = [this](const std::string& id) {
            if (!id.starts_with(RECENT_PREFIX)) return false;
            open_session(id.substr(RECENT_PREFIX.size()));
            return true;
        };
    connect(&wb_.runtime, &SessionRuntime::sessionEvent, this, [this](const SessionEvent&) { publish(); });
    register_commands();
    open();
}

Peers::~Peers() {
    if (wb_.peers == this) wb_.peers = nullptr;
}

void Peers::open() {
    auto& services = wb_.services;
    const auto network = services.read_config().network;
    auto config = p2p::NodeConfig::make(p2p::data_dir(services.data), services.node_label, std::string(APP_VERSION));
    config.bind = "0.0.0.0:" + std::to_string(network.port);
    // There are no public relays: "default" and "off" both mean none, a URL is one the user runs.
    config.relay = network.relay.starts_with("http") ? p2p::RelayConfig::self_hosted_at(network.relay) : p2p::RelayConfig::off();
    config.mdns = network.discovery.mdns;
    if (!network.discovery.tailscale) config.tailscale.reset();
    config.sessions = services.library->root();
    auto opened = p2p::Node::open_with_grants(std::move(config), services.key_source,
                                              std::make_shared<LibrarySessions>(services.library), services.grants);
    if (!opened) {
        node_.reset();
        services.node.reset();
        events_.reset();
        for (auto& setup : services.node_setup) setup(nullptr);
        notify(QStringLiteral("The peer node can't open its stores: ") + qs(opened.error().to_string()));
        return publish();
    }
    node_ = std::move(*opened);
    for (auto& setup : services.node_setup) setup(node_);
    services.node = node_;
    services.peer_access->set(node_->authorizer());
    events_.emplace(node_->events());
    // From the event loop, so features built after Peers register their protocols first.
    QTimer::singleShot(0, this, [this, node = node_] {
        async(this, [node] { return node->start(); }, [this](p2p::Result<> r) {
            if (!r) notify(QStringLiteral("The peer endpoint didn't start: ") + qs(r.error().to_string()));
            publish();
        });
    });
    load_resources();
    publish();
}

void Peers::restart() {
    auto node = std::move(node_);
    node_.reset();
    wb_.services.node.reset();
    events_.reset();
    for (auto& setup : wb_.services.node_setup) setup(nullptr);
    if (!node) return open();
    async(this, [node] { node->stop(); }, [this] { open(); });
}

// `key` is `<node key>:<session id>`: shows the screen following that session of the peer.
void Peers::open_session(std::string_view key) {
    const auto colon = key.find(':');
    if (colon == std::string_view::npos) return;
    const std::string peer(key.substr(0, colon)), session(key.substr(colon + 1));
    if (peer_view_ && peer_view_->follows(peer, session)) {
        if (wb_.window) wb_.window->show_screen(QStringLiteral("peer-session"), peer_view_);
        return;
    }
    if (!node_) return notify(QStringLiteral("The peer node isn't running; see the notice from startup"));
    async(this, [node = node_, peer, session] { return node->open_remote(peer, session); },
          [this, node = node_](p2p::Result<std::unique_ptr<p2p::RemoteView>> r) {
              if (!r) return notify(QStringLiteral("Can't open the peer's session: ") + qs(r.error().to_string()));
              if (!wb_.window) return;
              const auto name = node->peer_name((*r)->peer());
              if (peer_view_) peer_view_->deleteLater();
              peer_view_ = new PeerView(wb_, node, std::shared_ptr<p2p::RemoteView>(std::move(*r)), name);
              wb_.window->show_screen(QStringLiteral("peer-session"), peer_view_);
          });
}

void Peers::refresh() {
    run(QString(), [](p2p::Node& node) -> p2p::Result<QString> {
        node.refresh_presence();
        return QString();
    });
    load_resources();
}

void Peers::register_commands() {
    const auto section = QStringLiteral("Peers");
    wb_.commands.add({.id = QStringLiteral("peers.copy_key"), .title = QStringLiteral("Copy this node's key"), .section = section,
                      .run = [this](const QString&) {
                          QApplication::clipboard()->setText(qs(wb_.services.node_key));
                          notify_ok(QStringLiteral("Key copied"));
                      }});
    wb_.commands.add({.id = QStringLiteral("peers.refresh"), .title = QStringLiteral("Check peers now"), .section = section,
                      .run = [this](const QString&) { refresh(); }});
    wb_.commands.add({.id = QStringLiteral("peers.scan_tailnet"), .title = QStringLiteral("Scan the tailnet for nodes"), .section = section,
                      .run = [this](const QString&) {
                          run(QStringLiteral("Tailnet scan"), [](p2p::Node& node) -> p2p::Result<QString> {
                              auto found = node.scan_tailscale();
                              if (!found) return std::unexpected(found.error());
                              return QStringLiteral("Tailnet scan found %1 node%2").arg(*found).arg(*found == 1 ? "" : "s");
                          });
                      }});
    wb_.commands.add({.id = QStringLiteral("peers.restart"), .title = QStringLiteral("Restart the peer endpoint with the network settings"),
                      .section = section, .run = [this](const QString&) { restart(); }});
}

void Peers::poll() {
    if (!events_) return;
    while (auto next = events_->try_recv()) {
        // A subscriber that fell behind re-reads everything.
        on_event(*next ? std::move(**next) : p2p::NodeEvent{p2p::node_event::Changed{}});
        if (!events_) return;
    }
}

void Peers::on_event(p2p::NodeEvent event) {
    std::visit(overloaded{
                   [&](p2p::node_event::Changed&) { publish(); },
                   [&](p2p::PromptRequested& e) {
                       if (!wb_.sessions) return;
                       wb_.sessions->open(e.session);
                       wb_.runtime.send(contracts::Prompt{std::move(e.text), {}, e.peer.to_string()});
                       notify(qs(node_ ? node_->peer_name(e.peer) : p2p::short_key(e.peer)) + QStringLiteral(" sent a prompt to this session"));
                   },
                   [&](p2p::AnswerRequested& e) {
                       if (!wb_.decisions) return;
                       wb_.decisions->answer(SessionId(e.session), e.decision,
                                             contracts::Answer{e.decision, std::move(e.values), std::move(e.reason), e.peer.to_string()});
                   },
               },
               event);
}

// Sidebar machines and the peers' sessions in Recents, then the section (deferred while typing in it).
void Peers::publish() {
    if (queued_) return;
    queued_ = true;
    post(this, [this] {
        queued_ = false;
        if (!wb_.window) return rebuild();
        auto& sidebar = wb_.window->sidebar();
        const bool online = node_ && std::holds_alternative<p2p::endpoint::Listening>(node_->status().endpoint);
        std::vector<Node> nodes{{wb_.services.node_key, wb_.services.node_label, online, true}};
        std::vector<std::string> ids;
        if (node_) {
            for (const auto& peer : node_->peers()) nodes.push_back({peer.key.to_string(), node_->peer_name(peer.key), peer.online, false});
            for (auto& s : node_->remote_sessions()) {
                contracts::SessionSummary summary;
                summary.id = std::string(RECENT_PREFIX) + s.peer.to_string() + ":" + s.id;
                summary.title = s.title.empty() ? "Session " + s.id : s.title;
                summary.node = s.peer.to_string();
                summary.updated = s.created_ms;
                ids.push_back(summary.id);
                sidebar.upsert(summary);
            }
        }
        for (const auto& stale : listed_)
            if (std::ranges::find(ids, stale) == ids.end()) sidebar.remove(stale);
        listed_ = std::move(ids);
        sidebar.set_nodes(std::move(nodes));
        rebuild();
    });
}

// SSH hosts and surfaces grants can name.
void Peers::load_resources() {
    if (!node_) return;
    std::vector<std::string> hosts;
    for (const auto& [host, _] : wb_.services.read_config().remote_hosts) hosts.push_back(host);
    async(this, [hosts = std::move(hosts), mcp = wb_.services.mcp] {
        std::vector<std::pair<trust::Resource, std::string>> found;
        for (const auto& host : hosts) found.emplace_back(res::Ssh{host}, "SSH " + host);
        if (mcp)
            for (const auto& spec : mcp->specs()) {
                // Servers that aren't running or declare no surfaces offer none.
                auto surfaces = mcp->surfaces(spec.name);
                if (!surfaces) continue;
                for (const auto& [uri, _] : *surfaces) found.emplace_back(res::Surface{uri.as_str()}, "Surface " + uri.as_str());
            }
        return found;
    }, [this](std::vector<std::pair<trust::Resource, std::string>> found) {
        if (node_) node_->set_resources(std::move(found));
        publish();
    });
}

void Peers::run(QString what, std::function<p2p::Result<QString>(p2p::Node&)> job) {
    if (!node_) return notify(QStringLiteral("The peer node isn't running; see the notice from startup"));
    async(this, [node = node_, job = std::move(job)] { return job(*node); }, [this, what](p2p::Result<QString> r) {
        if (!r) notify(what.isEmpty() ? qs(r.error().to_string()) : what + QStringLiteral(": ") + qs(r.error().to_string()));
        else if (!r->isEmpty()) notify(*r);
        publish();
    });
}

void Peers::ask(const QString& question, std::function<void()> yes) {
    if (QMessageBox::question(this, QStringLiteral("Peers"), question) == QMessageBox::Yes) yes();
}

void Peers::browse(const p2p::SharedFolder& folder) {
    if (!node_) return;
    auto* dialog = new FolderDialog(node_, folder, this);
    dialog->setWindowTitle(QStringLiteral("Shared folder"));
    dialog->resize(theme().size(Size::dialog_width), theme().size(Size::window_height) / 2);
    dialog->show();
}

void Peers::rebuild() {
    auto* focus = QApplication::focusWidget();
    if (focus && isAncestorOf(focus) && qobject_cast<QLineEdit*>(focus)) return; // keep what's being typed
    // Keep the scroll position across rebuilds: the first one of a burst remembers it, the final layout restores it.
    auto* scroll = qobject_cast<QScrollArea*>(body_->parentWidget()->parentWidget()->parentWidget());
    if (scroll && !restore_) {
        auto* bar = scroll->verticalScrollBar();
        restore_ = bar->value();
        QTimer::singleShot(250, this, [this, bar] {
            if (restore_) bar->setValue(*restore_);
            restore_.reset();
        });
    }
    clear(body_);
    body_->addWidget(node_card());
    if (!node_) {
        body_->addWidget(empty_state(Icon::Globe, QStringLiteral("The peer node isn't running"),
                                     QStringLiteral("Its stores couldn't be opened; restart it from the command palette")));
        body_->addStretch(1);
        return;
    }
    body_->addWidget(section(QStringLiteral("Peers"), peer_list()));
    body_->addWidget(section(QStringLiteral("Discovered nearby"), nearby_list()));
    body_->addWidget(section(QStringLiteral("Add by public key"), add_form()));
    body_->addWidget(section(QStringLiteral("Shared with you"), shared_list()));
    body_->addWidget(grants_given());
    body_->addWidget(section(QStringLiteral("Received grants"), grants_received()));
    body_->addStretch(1);
}

QWidget* Peers::node_card() {
    auto* w = new QWidget;
    auto* box = stack(w);
    if (!node_) {
        box->addWidget(titled(qs(wb_.services.node_label), qs(wb_.services.node_key)));
        return section(QStringLiteral("This node"), w, {button(QStringLiteral("Restart"), "ghost", [this] { restart(); })});
    }
    const auto status = node_->status();
    box->addWidget(row({titled(qs(status.name), qs(status.key.to_string())),
                        icon_button(Icon::Files, QStringLiteral("Copy key"), [this, key = status.key.to_string()] {
                            QApplication::clipboard()->setText(qs(key));
                            notify_ok(QStringLiteral("Key copied"));
                        })}));
    auto* form = new QFormLayout;
    const bool listening = std::holds_alternative<p2p::endpoint::Listening>(status.endpoint);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    // Wrapped captions must never set the column's minimum width (file-key errors are long).
    const auto wrapped = [](QLabel* l) {
        l->setWordWrap(true);
        l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        l->setTextInteractionFlags(Qt::TextSelectableByMouse);
        return l;
    };
    form->addRow(QStringLiteral("Key"), wrapped(label(key_source_text(status.key_source), "caption", "muted")));
    auto* endpoint = wrapped(label(endpoint_text(status.endpoint), "caption", listening ? "ok" : "warn"));
    form->addRow(QStringLiteral("Endpoint"), endpoint);
    form->addRow(QStringLiteral("LAN"), label(availability(status.mdns), "caption", "muted"));
    form->addRow(QStringLiteral("Tailnet"), label(availability(status.tailscale), "caption", "muted"));
    form->addRow(QStringLiteral("Version"), label(qs(status.app_version), "caption", "muted"));
    box->addLayout(form);
    const bool tailnet = node_->config().tailscale.has_value() && listening;
    auto* scan = button(QStringLiteral("Scan tailnet"), "secondary", tailnet ? Callback([this] { wb_.commands.run(QStringLiteral("peers.scan_tailnet")); }) : Callback{});
    return section(QStringLiteral("This node"), w,
                   {scan, button(QStringLiteral("Check now"), "secondary", [this] { refresh(); }),
                    button(QStringLiteral("Restart"), "ghost", [this] { restart(); })});
}

QWidget* Peers::peer_list() {
    auto* w = new QWidget;
    auto* box = stack(w);
    auto peers = node_->peers();
    if (peers.empty()) {
        box->addWidget(label(QStringLiteral("No peers yet: add one by key or from the nodes nearby"), "caption", "muted"));
        return w;
    }
    auto* search = new QLineEdit(filter_);
    search->setPlaceholderText(QStringLiteral("Filter by name, key or discovery"));
    auto* sort = new QComboBox;
    sort->addItems({QStringLiteral("Name"), QStringLiteral("Online first"), QStringLiteral("Recently seen"), QStringLiteral("App version")});
    sort->setCurrentIndex(sort_);
    box->addWidget(row({search, sort}));
    std::ranges::stable_sort(peers, [this](const p2p::PeerInfo& a, const p2p::PeerInfo& b) {
        const auto by_name = [&] { return std::pair(node_->peer_name(a.key), a.key.to_string()) < std::pair(node_->peer_name(b.key), b.key.to_string()); };
        switch (sort_) {
        case 1: return a.online != b.online ? a.online : by_name();
        case 2: return a.last_seen_ms != b.last_seen_ms ? a.last_seen_ms > b.last_seen_ms : by_name();
        case 3: return a.app_version != b.app_version ? a.app_version > b.app_version : by_name();
        default: return by_name();
        }
    });
    std::vector<std::pair<QWidget*, QString>> rows;
    for (const auto& peer : peers) {
        auto* r = peer_row(peer);
        rows.emplace_back(r, qs(node_->peer_name(peer.key) + " " + peer.key.to_string() + " " + source_text(peer.source)).toLower());
        box->addWidget(r);
    }
    const auto apply = [rows](const QString& text) {
        for (const auto& [r, hay] : rows) r->setVisible(hay.contains(text.trimmed().toLower()));
    };
    apply(filter_);
    connect(search, &QLineEdit::textChanged, w, [this, apply](const QString& text) {
        filter_ = text;
        apply(text);
    });
    connect(sort, &QComboBox::currentIndexChanged, w, [this](int i) {
        sort_ = i;
        publish();
    });
    return w;
}

QWidget* Peers::peer_row(const p2p::PeerInfo& peer) {
    const auto key = peer.key.to_string();
    const auto name = node_->peer_name(peer.key);
    QStringList detail{qs(p2p::short_key(peer.key)), qs(source_text(peer.source)), transport_text(peer.transport)};
    if (peer.app_version) detail << QStringLiteral("v") + qs(*peer.app_version);
    if (peer.shared_protocol == false) detail << QStringLiteral("no shared protocol");
    if (peer.last_seen_ms) detail << QStringLiteral("seen ") + format_age(*peer.last_seen_ms);
    QWidget* title = titled(qs(name), detail.join(QStringLiteral(" · ")));
    if (renaming_ == key) {
        auto* edit = new QLineEdit(qs(name));
        connect(edit, &QLineEdit::returnPressed, edit, [this, edit, key] {
            renaming_.clear();
            run(QStringLiteral("Rename"), [key, name = str(edit->text())](p2p::Node& node) -> p2p::Result<QString> {
                if (auto r = node.rename_peer(key, name); !r) return std::unexpected(r.error());
                return QString();
            });
        });
        title = edit;
    }
    auto* grants = button(QStringLiteral("Grants"), selected_ == key ? "accent" : "ghost", [this, key] {
        selected_ = key;
        publish();
    });
    auto* rename = button(QStringLiteral("Rename"), "ghost", [this, key] {
        renaming_ = renaming_ == key ? std::string() : key;
        publish();
    });
    auto* copy = icon_button(Icon::Files, QStringLiteral("Copy key"), [key] { QApplication::clipboard()->setText(qs(key)); });
    auto* remove = icon_button(Icon::X, QStringLiteral("Remove peer"), [this, key, name] {
        ask(QStringLiteral("Remove %1? Grants given to it stay until revoked.").arg(qs(name)), [this, key] {
            run(QStringLiteral("Remove"), [key](p2p::Node& node) -> p2p::Result<QString> {
                if (auto r = node.remove_peer(key); !r) return std::unexpected(r.error());
                return QString();
            });
        });
    });
    return row({dot(peer.online ? Role::ok : Role::text3), title, grants, rename, copy, remove}, 1);
}

QWidget* Peers::nearby_list() {
    auto* w = new QWidget;
    auto* box = stack(w);
    const auto nearby = node_->nearby();
    if (nearby.empty()) box->addWidget(label(QStringLiteral("No unsaved nodes seen on the LAN or tailnet"), "caption", "muted"));
    for (const auto& near : nearby) {
        static constexpr std::array<const char*, 3> sources{"LAN", "tailnet", "connected here"};
        QStringList detail{qs(p2p::short_key(near.key)), QLatin1String(sources[static_cast<int>(near.source)]),
                           QStringLiteral("seen ") + format_age(near.seen_ms)};
        if (near.app_version) detail << QStringLiteral("v") + qs(*near.app_version);
        const auto key = near.key.to_string();
        box->addWidget(row({titled(qs(near.name.value_or(p2p::short_key(near.key))), detail.join(QStringLiteral(" · "))),
                            button(QStringLiteral("Add"), "secondary", [this, key] {
                                run(QStringLiteral("Add peer"), [key](p2p::Node& node) -> p2p::Result<QString> {
                                    if (auto r = node.add_nearby(key); !r) return std::unexpected(r.error());
                                    return QString();
                                });
                            })}));
    }
    return w;
}

QWidget* Peers::add_form() {
    auto* w = new QWidget;
    auto* box = stack(w);
    auto* key = new QLineEdit;
    key->setPlaceholderText(QStringLiteral("Public key (64 hex or 52 base32 characters)"));
    auto* address = new QLineEdit;
    address->setPlaceholderText(QStringLiteral("host[:port] (optional)"));
    auto* verdict = label({}, "caption", "danger");
    QPushButton* add = nullptr;
    add = button(QStringLiteral("Add peer"), "primary", [this, key, address] {
        run(QStringLiteral("Add peer"), [k = str(key->text()), a = str(address->text())](p2p::Node& node) -> p2p::Result<QString> {
            auto r = node.add_peer(k, a.empty() ? std::nullopt : std::optional<std::string_view>(a));
            if (!r) return std::unexpected(r.error());
            return QStringLiteral("Peer added");
        });
        key->clear();
        address->clear();
    });
    add->setEnabled(false);
    connect(key, &QLineEdit::textChanged, w, [this, verdict, add](const QString& text) {
        const auto parsed = p2p::Node::parse_key(str(text));
        const bool valid = parsed && node_ && *parsed != node_->key();
        verdict->setText(text.trimmed().isEmpty() || valid ? QString() : parsed ? QStringLiteral("That is this node's key") : QStringLiteral("Not a node key"));
        add->setEnabled(valid);
    });
    box->addWidget(key);
    box->addWidget(row({address, add}));
    box->addWidget(verdict);
    return w;
}

QWidget* Peers::shared_list() {
    auto* w = new QWidget;
    auto* box = stack(w);
    const auto peers = node_->peers();
    const auto online = [&](const p2p::NodeId& key) {
        return std::ranges::any_of(peers, [&](const p2p::PeerInfo& p) { return p.key == key && p.online; });
    };
    const auto sessions = node_->remote_sessions();
    const auto folders = node_->shared_folders();
    if (sessions.empty() && folders.empty()) box->addWidget(label(QStringLiteral("No peer shares anything with this node"), "caption", "muted"));
    for (const auto& s : sessions) {
        QStringList access;
        for (auto a : s.actions) access << qs(trust::as_str(a));
        const auto detail = QStringLiteral("%1 · %2 · %3").arg(qs(node_->peer_name(s.peer)), qs(s.harness),
                                                               access.isEmpty() ? QStringLiteral("some prompts") : access.join(QStringLiteral(", ")));
        const bool drive = std::ranges::contains(s.actions, Action::drive), fork = std::ranges::contains(s.actions, Action::fork);
        const auto peer = s.peer.to_string();
        auto* prompt = button(QStringLiteral("Prompt"), "ghost", drive ? Callback([this, peer, id = s.id] {
            bool ok = false;
            const auto text = QInputDialog::getMultiLineText(this, QStringLiteral("Prompt a peer's session"), QStringLiteral("Prompt"), {}, &ok);
            if (!ok || text.trimmed().isEmpty()) return;
            run(QStringLiteral("Prompt"), [peer, id, t = text.toStdString()](p2p::Node& node) -> p2p::Result<QString> {
                if (auto r = node.prompt_remote(peer, id, t); !r) return std::unexpected(r.error());
                return QStringLiteral("Prompt sent");
            });
        }) : Callback{});
        auto* forked = button(QStringLiteral("Fork"), "ghost", fork ? Callback([this, peer, id = s.id] {
            if (!node_) return;
            async(this, [node = node_, peer, id] { return node->fork_remote(peer, id); }, [this](p2p::Result<std::string> r) {
                if (!r) return notify(QStringLiteral("Fork: ") + qs(r.error().to_string()));
                if (wb_.sessions) wb_.sessions->open(*r);
                notify(QStringLiteral("Forked into a session on this node; it runs on this node's harness and keys"));
            });
        }) : Callback{});
        box->addWidget(row({dot(online(s.peer) ? Role::ok : Role::text3), titled(qs(s.title.empty() ? "Session " + s.id : s.title), detail), prompt, forked}, 1));
    }
    for (const auto& f : folders)
        box->addWidget(row({dot(online(f.peer) ? Role::ok : Role::text3),
                            titled(QStringLiteral("Folder ") + qs(f.path), qs(node_->peer_name(f.peer)) + (f.can_write ? QStringLiteral(" · read and write") : QStringLiteral(" · read only"))),
                            button(QStringLiteral("Browse"), "ghost", [this, f] { browse(f); })}, 1));
    return w;
}

QWidget* Peers::grants_given() {
    const auto peers = node_->peers();
    if (std::ranges::none_of(peers, [&](const p2p::PeerInfo& p) { return p.key.to_string() == selected_; })) selected_.clear();
    if (selected_.empty()) return section(QStringLiteral("Grants"), label(QStringLiteral("Pick a peer's Grants to see and give access"), "caption", "muted"));
    auto* w = new QWidget;
    auto* box = stack(w);
    const auto labels = node_->resources();
    bool any = false;
    for (const auto& g : node_->grant_infos()) {
        if (g.direction != p2p::GrantDirection::given || g.peer.to_string() != selected_ || g.scopes.empty()) continue;
        any = true;
        const auto& scope = g.scopes.front();
        QString detail = permission_name(scope.actions) + (g.until_ms ? QStringLiteral(" · until ") + when(*g.until_ms) : QStringLiteral(" · no end"));
        if (g.scopes.size() > 1) detail += QStringLiteral(" · and every future session");
        if (g.reshare) detail += QStringLiteral(" · may re-share");
        if (g.ended) detail += QStringLiteral(" · revoked");
        const auto id = g.id;
        auto* renew = button(QStringLiteral("Renew"), "ghost", g.ended ? Callback{} : Callback([this, id] {
            run(QStringLiteral("Renew"), [id](p2p::Node& node) -> p2p::Result<QString> {
                auto issued = node.grant_store()->issued();
                if (!issued) return std::unexpected(issued.error());
                auto record = std::ranges::find_if(*issued, [&](const trust::IssuedRecord& r) { return r.id == id; });
                if (record == issued->end()) return loa::fail(Errc::not_found, "unknown grant");
                // Renewing gives the grant its original length again from now.
                std::optional<std::int64_t> until;
                if (record->until_ms) until = runtime::time::now_ms() + std::max<std::int64_t>(*record->until_ms - record->created_ms, 60'000);
                if (auto r = node.renew_grant(id, until); !r) return std::unexpected(r.error());
                return QStringLiteral("Grant renewed");
            });
        }));
        auto* revoke = button(QStringLiteral("Revoke"), "danger", g.ended ? Callback{} : Callback([this, id] {
            ask(QStringLiteral("Revoke this grant? The peer loses the access now."), [this, id] {
                run(QStringLiteral("Revoke"), [id](p2p::Node& node) -> p2p::Result<QString> {
                    if (auto r = node.revoke_grant(id); !r) return std::unexpected(r.error());
                    return QStringLiteral("Grant revoked");
                });
            });
        }));
        box->addWidget(row({titled(resource_label(scope.resource, labels), detail), renew, revoke}));
    }
    if (!any) box->addWidget(label(QStringLiteral("Nothing granted yet"), "caption", "muted"));
    auto* out = new QWidget;
    auto* outer = stack(out);
    const auto name = node_->peer_name(*p2p::Node::parse_key(selected_));
    outer->addWidget(section(QStringLiteral("Grants with ") + qs(name), w));
    outer->addWidget(section(QStringLiteral("Create grant"), grant_form()));
    return out;
}

QWidget* Peers::grant_form() {
    auto* w = new QWidget;
    auto* form = new QFormLayout(w);
    const auto resources = std::make_shared<std::vector<std::pair<trust::Resource, std::string>>>(node_->resources());
    auto* resource = new QComboBox;
    resource->setEditable(true); // typing filters the long session and prompt list
    resource->setInsertPolicy(QComboBox::NoInsert);
    for (const auto& [_, text] : *resources) resource->addItem(qs(text));
    auto* folder = new QLineEdit;
    folder->setPlaceholderText(QStringLiteral("Or a folder of this node: its full path"));
    auto* permission = new QComboBox;
    for (const auto* p : PERMISSIONS) permission->addItem(QLatin1String(p));
    permission->setCurrentIndex(static_cast<int>(Permission::fork));
    auto* hours = new QSpinBox;
    hours->setRange(1, 24 * 365);
    hours->setValue(24);
    auto* reshare = new QCheckBox(QStringLiteral("Allow re-share"));
    auto* future = new QCheckBox(QStringLiteral("Also every future session"));
    form->addRow(QStringLiteral("Resource"), resource);
    form->addRow(QString(), folder);
    form->addRow(QStringLiteral("Permission"), permission);
    form->addRow(QStringLiteral("Lasts (hours)"), hours);
    form->addRow(QString(), reshare);
    form->addRow(QString(), future);
    const auto picked = [resources, resource, folder]() -> std::expected<trust::Resource, QString> {
        if (!folder->text().trimmed().isEmpty()) {
            auto real = local_folder(folder->text());
            if (!real) return std::unexpected(real.error());
            return res::Folder{*real};
        }
        const int i = resource->currentIndex();
        if (i < 0 || i >= static_cast<int>(resources->size()) || resource->currentText() != resource->itemText(i))
            return std::unexpected(QStringLiteral("Pick a resource"));
        trust::Resource r = (*resources)[i].first;
        if (auto* f = std::get_if<res::FutureSessions>(&r)) f->after_ms = runtime::time::now_ms();
        return r;
    };
    // The permission a newly picked resource starts with.
    connect(resource, &QComboBox::currentIndexChanged, w, [resources, permission, future](int i) {
        if (i < 0 || i >= static_cast<int>(resources->size())) return;
        const auto& r = (*resources)[i].first;
        const bool view = std::holds_alternative<res::Surface>(r) || std::holds_alternative<res::Ssh>(r) || std::holds_alternative<res::Folder>(r);
        permission->setCurrentIndex(static_cast<int>(std::holds_alternative<res::Sandbox>(r) ? Permission::drive : view ? Permission::view : Permission::fork));
        future->setEnabled(std::holds_alternative<res::Prompt>(r));
        future->setChecked(false);
    });
    connect(folder, &QLineEdit::textChanged, w, [permission](const QString& text) {
        if (!text.isEmpty() && permission->currentIndex() == static_cast<int>(Permission::fork)) permission->setCurrentIndex(static_cast<int>(Permission::view));
    });
    future->setEnabled(false);
    form->addRow(QString(), button(QStringLiteral("Create grant"), "primary", [this, picked, permission, hours, reshare, future] {
        auto r = picked();
        if (!r) return notify(r.error());
        auto granted = grant_actions(static_cast<Permission>(permission->currentIndex()), *r);
        if (!granted) return notify(granted.error());
        std::vector<trust::Scope> scopes;
        auto scope = trust::Scope::make(*r, *granted);
        if (!scope) return notify(qs(scope.error().to_string()));
        scopes.push_back(std::move(*scope));
        if (future->isEnabled() && future->isChecked())
            if (auto all = trust::Scope::make(res::FutureSessions{runtime::time::now_ms()}, *granted)) scopes.push_back(std::move(*all));
        const auto until = runtime::time::now_ms() + std::int64_t{hours->value()} * 3'600'000;
        const auto issue = [this, scopes = std::move(scopes), until, share = reshare->isChecked()] {
            run(QStringLiteral("Create grant"), [holder = selected_, scopes, until, share](p2p::Node& node) -> p2p::Result<QString> {
                if (auto g = node.issue_grant(holder, scopes, until, share); !g) return std::unexpected(g.error());
                return QStringLiteral("Grant created");
            });
        };
        if (std::holds_alternative<res::Ssh>(*r))
            return ask(QStringLiteral("This gives the peer access to this node's SSH connection. Continue?"), issue);
        issue();
    }));
    return w;
}

QWidget* Peers::grants_received() {
    auto* w = new QWidget;
    auto* box = stack(w);
    auto labels = node_->resources();
    // Received grants name the peer's sessions: label them with the titles it listed.
    for (const auto& s : node_->remote_sessions())
        if (!s.title.empty()) labels.emplace_back(res::Session{s.id}, s.title);
    bool any = false;
    for (const auto& g : node_->grant_infos()) {
        if (g.direction != p2p::GrantDirection::received || g.scopes.empty()) continue;
        any = true;
        const auto& scope = g.scopes.front();
        QString detail = QStringLiteral("From %1 · %2").arg(qs(node_->peer_name(g.peer)), permission_name(scope.actions));
        if (g.expires_ms) detail += QStringLiteral(" · expires ") + when(*g.expires_ms);
        if (g.renews_at_ms) detail += QStringLiteral(" · renews ") + when(*g.renews_at_ms);
        if (g.ended) detail += QStringLiteral(" · ended");
        box->addWidget(titled(resource_label(scope.resource, labels), detail));
    }
    if (!any) box->addWidget(label(QStringLiteral("No peer has granted this node anything"), "caption", "muted"));
    return w;
}

QWidget* peers_section(Workbench& wb) { return wb.peers ? static_cast<QWidget*>(wb.peers) : new Peers(wb); }

} // namespace loa::ui
