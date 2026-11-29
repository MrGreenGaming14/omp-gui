// First: it declares a member named `emit`, which the Qt headers define away.
#include "loa/p2p/node.hpp"

#include "sandbox/sandbox.hpp"

#include <algorithm>
#include <mutex>
#include <string>

#include <QCheckBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPointer>
#include <QPushButton>
#include <QSplitter>
#include <QStackedWidget>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "core/main_window.hpp"
#include "kit/widgets.hpp"
#include "panel/diff.hpp"
#include "panel/tools.hpp"
#include "session/runtime.hpp"

namespace loa::ui {

namespace sb = loa::sandbox;

namespace {

constexpr auto TAB = "sandbox";
constexpr auto SETTINGS_FILE = "sandbox.json";
constexpr qsizetype TASK_CHARS = 72;

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

QString kind_label(sb::Kind kind) {
    switch (kind) {
    case sb::Kind::local: return QStringLiteral("Local");
    case sb::Kind::docker: return QStringLiteral("Docker");
    case sb::Kind::firecracker: return QStringLiteral("Firecracker");
    case sb::Kind::vm: return QStringLiteral("VM (qemu)");
    case sb::Kind::ssh: return QStringLiteral("SSH host");
    case sb::Kind::peer: return QStringLiteral("Peer");
    }
    return {};
}

bool built(sb::Kind kind) { return sb::find_provider(kind) != nullptr; }

std::optional<std::filesystem::path> path_of(const QLineEdit* edit) {
    const auto text = edit->text().trimmed();
    if (text.isEmpty()) return std::nullopt;
    return std::filesystem::path(text.toStdString());
}

QString shown(const std::optional<std::filesystem::path>& p) { return p ? qs(p->string()) : QString(); }

// The run list's one-line summary of a run's state.
QString summary(const sb::RunEntry& entry) {
    if (std::holds_alternative<sb::Running>(entry.state)) return QStringLiteral("Running…");
    if (std::holds_alternative<sb::Failed>(entry.state)) return QStringLiteral("Failed");
    const auto& f = std::get<sb::Finished>(entry.state);
    if (!f.patch) return QStringLiteral("Done in the workspace");
    if (f.files.empty()) return QStringLiteral("Done, no changes");
    std::size_t added = 0, removed = 0;
    for (const auto& file : f.files) added += file.added, removed += file.removed;
    return QStringLiteral("+%1 −%2 · %3 %4 · %5")
        .arg(added)
        .arg(removed)
        .arg(f.files.size())
        .arg(f.files.size() == 1 ? QStringLiteral("file") : QStringLiteral("files"))
        .arg(f.applied ? QStringLiteral("applied") : QStringLiteral("patch"));
}

constexpr std::uint32_t PEER_VERSION = 1;
const std::pair<trust::Resource, trust::Action> PEER_REQUIRED{trust::resource::Sandbox{}, trust::Action::exec};

// The p2p stream halves as a sandbox byte channel.
sb::Channel channel(p2p::Stream stream) {
    std::shared_ptr<p2p::RecvHalf> recv = std::move(stream.recv);
    std::shared_ptr<p2p::SendHalf> send = std::move(stream.send);
    return {.read = [recv](std::span<char> b) { return recv->read({reinterpret_cast<std::uint8_t*>(b.data()), b.size()}); },
            .write = [send](std::string_view s) { return send->write_all({reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}); },
            .close = [send] { (void)send->shutdown(); }};
}

} // namespace

// The current peer node, read by sandbox workers off the GUI thread.
struct SandboxTab::PeerNode {
    std::mutex mutex;
    std::shared_ptr<p2p::Node> node;
    std::shared_ptr<p2p::Node> get() {
        std::scoped_lock lock(mutex);
        return node;
    }
};

SandboxTab::SandboxTab(Workbench& wb) : wb_(wb), file_(wb.services.data / SETTINGS_FILE) {
    setObjectName(QStringLiteral("Sandbox"));
    setAccessibleName(QStringLiteral("Sandbox"));
    auto config = sb::Config::load(file_);
    if (!config) {
        report(QStringLiteral("sandbox settings %1 (using the defaults)").arg(qs(file_.string())), config.error());
        config = sb::Config{};
    }
    auto library = wb.services.library;
    service_ = std::make_shared<sb::Service>(std::move(*config), [library](std::string_view id) -> Result<std::shared_ptr<core::PatchSink>> {
        auto live = library->create(id);
        if (!live) return std::unexpected(live.error());
        return std::shared_ptr<core::PatchSink>(std::move(*live));
    });
    service_->set_stub(sb::find_stub());
    serve_peers();
    service_->runs().on_change([self = QPointer<SandboxTab>(this)](const sb::RunEntry& entry) {
        post(self.data(), [self, entry] {
            if (self) self->changed(entry);
        });
    });
    wb.runtime.contribute.push_back(
        [this](contracts::SessionConfig& c, const Target& t) { contribute(c, t); });

    // Runs and Settings switch with the kit's pill tabs, like the other panel tabs.
    tabs_ = new QStackedWidget;
    tabs_->addWidget(build_runs());
    tabs_->addWidget(build_settings());
    auto* layout = column(this, Size::xs, Size::xs);
    auto* pills = new QHBoxLayout;
    for (int i = 0; i < 2; ++i) {
        pills_[i] = button(i ? QStringLiteral("Settings") : QStringLiteral("Runs"), "tab", [this, i] { open(i == 1); });
        pills_[i]->setCheckable(true);
        pills->addWidget(pills_[i]);
    }
    pills->addStretch(1);
    layout->addLayout(pills);
    layout->addWidget(tabs_, 1);
    show_page(false);

    wb.commands.add({.id = QStringLiteral("sandbox.refresh"), .title = QStringLiteral("Recheck sandbox availability"),
                     .section = QStringLiteral("Sandbox"), .run = [this](const QString&) {
                         open(true);
                         probe();
                     }});
    wb.commands.add({.id = QStringLiteral("sandbox.settings"), .title = QStringLiteral("Sandbox settings"),
                     .section = QStringLiteral("Sandbox"), .run = [this](const QString&) { open(true); }});
    if (wb.window) wb.window->add_tab(QString::fromLatin1(TAB), QStringLiteral("Sandbox"), Icon::Shield, this);
    rebuild_runs();
    probe();
}

// Runs sandboxes on peers that granted this node `sandbox exec`, and serves this machine's stub to
// peers this node granted it.
void SandboxTab::serve_peers() {
    node_ = std::make_shared<PeerNode>();
    auto ref = node_;
    service_->set_peers(sb::PeerLink{
        .peers = [ref] {
            std::vector<std::string> out;
            auto node = ref->get();
            if (node && std::holds_alternative<p2p::endpoint::Listening>(node->status().endpoint))
                for (const auto& key : node->granting_peers(PEER_REQUIRED)) out.push_back(key.to_string());
            return out;
        },
        .name = [ref](std::string_view peer) -> std::optional<std::string> {
            auto node = ref->get();
            if (!node) return std::nullopt;
            auto key = p2p::Node::parse_key(peer);
            if (!key) return std::nullopt;
            auto name = node->peer_name(*key);
            if (name == peer) return std::nullopt;
            return name;
        },
        .open = [ref](const std::string& peer) -> Result<sb::Channel> {
            auto node = ref->get();
            if (!node) return fail(Errc::closed, "peer networking is not running");
            auto key = p2p::Node::parse_key(peer);
            if (!key) return std::unexpected(key.error());
            auto stream = node->open_stream(*key, sb::PEER_PROTOCOL, PEER_VERSION);
            if (!stream) return std::unexpected(stream.error());
            return channel(std::move(*stream));
        },
    });
    wb_.services.node_setup.push_back([ref, stub = service_->stub(), self = QPointer<SandboxTab>(this)](const std::shared_ptr<p2p::Node>& node) {
        {
            std::scoped_lock lock(ref->mutex);
            ref->node = node;
        }
        if (!node) return;
        node->add(p2p::AddedProtocol{
            .name = std::string(sb::PEER_PROTOCOL),
            .version = PEER_VERSION,
            .required = PEER_REQUIRED,
            .serve = [stub, self](const p2p::NodeId& peer, p2p::Stream stream) {
                auto served = stub ? sb::serve_stub(channel(std::move(stream)), *stub) : fail(Errc::not_found, std::string(sb::NO_STUB));
                if (served) return;
                post(self.data(), [name = peer.to_string(), message = served.error().to_string()] {
                    notify(QStringLiteral("A peer's sandbox run failed (%1): %2").arg(qs(name), qs(message)));
                });
            },
        });
    });
    if (wb_.services.node) wb_.services.node_setup.back()(wb_.services.node);
}

void SandboxTab::open(bool settings) {
    show_page(settings);
    if (wb_.window) wb_.window->open_tab(QString::fromLatin1(TAB));
}

void SandboxTab::show_page(bool settings) {
    tabs_->setCurrentIndex(settings ? 1 : 0);
    for (int i = 0; i < 2; ++i) pills_[i]->setChecked(i == int(settings));
}

void SandboxTab::contribute(contracts::SessionConfig& config, const Target& target) const {
    // The worker runs on the session's harness, through its host tools.
    if (!target.caps || !target.caps->host_tools) return;
    const auto* harness = wb_.runtime.harness(target.harness);
    if (!harness || !harness->row) return;
    if (auto tool = service_->host_tool(*harness->row, config)) config.host_tools.push_back(std::move(*tool));
}

void SandboxTab::changed(const sb::RunEntry& entry) {
    rebuild_runs();
    if (std::holds_alternative<sb::Running>(entry.state)) return;
    // The worker is done: release its journal unless the user opened it.
    const auto& worker = entry.run.worker;
    if (!wb_.runtime.get(worker))
        async(this, [library = wb_.services.library, worker] { library->close(worker); }, [] {});
    const auto& active = wb_.runtime.active_id();
    if (!entry.pending_patch() || !active || active->as_str() != entry.run.parent) return;
    selected_ = entry.run.run;
    rebuild_runs();
    open(false);
}

void SandboxTab::probe() {
    probing_ = true;
    rebuild_status();
    async(this, [service = service_] { return service->probe(); }, [this](std::vector<sb::ProviderStatus> statuses) {
        probing_ = false;
        statuses_ = std::move(statuses);
        rebuild_status();
        rebuild_runs();
    });
}

void SandboxTab::apply(std::uint64_t run) {
    const auto entry = service_->runs().get(run);
    const auto patch = entry ? entry->pending_patch() : std::nullopt;
    if (!patch) return notify(QStringLiteral("This run has no patch left to apply"));
    applying_ = run;
    rebuild_detail();
    async(this, [workspace = entry->run.workspace, patch = std::string(*patch)] { return sb::apply_patch(workspace, patch); },
          [this, run, workspace = entry->run.workspace](Result<> applied) {
              applying_.reset();
              if (!applied) {
                  report(u"Can't apply the sandbox patch", applied.error());
              } else {
                  service_->runs().mark_applied(run);
                  notify_ok(QStringLiteral("Applied the sandbox patch to %1").arg(qs(workspace.string())));
              }
              rebuild_runs();
          });
}

// ---- runs ------------------------------------------------------------------------------------

QWidget* SandboxTab::build_runs() {
    auto* split = new QSplitter(Qt::Vertical);
    auto* top = new QWidget;
    auto* layout = column(top, Size::s, Size::xs);
    empty_ = label({}, "label", "muted");
    empty_->setWordWrap(true);
    runs_ = new QListWidget;
    runs_->setAccessibleName(QStringLiteral("Sandbox runs"));
    connect(runs_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row < 0) return;
        const auto id = runs_->item(row)->data(Qt::UserRole).toULongLong();
        if (selected_ == id) return;
        selected_ = id;
        rebuild_detail();
    });
    detail_ = new QWidget;
    detail_layout_ = column(detail_, Size::xs, Size::xs);
    layout->addWidget(empty_);
    layout->addWidget(runs_, 1);
    layout->addWidget(detail_);
    diff_ = new DiffPane;
    diff_->set_empty(Icon::Shield, QStringLiteral("Select a run to see its patch"));
    split->addWidget(top);
    split->addWidget(diff_);
    split->setStretchFactor(1, 1);
    return split;
}

void SandboxTab::rebuild_runs() {
    const auto entries = service_->runs().entries();
    QString ready;
    if (statuses_)
        for (const auto& s : *statuses_)
            if (s.availability == sb::Availability::ready) ready += (ready.isEmpty() ? "" : ", ") + kind_label(s.kind);
    empty_->setText(!statuses_          ? QStringLiteral("Checking which sandboxes this machine can run…")
                    : ready.isEmpty()   ? QStringLiteral("No sandbox provider can run on this machine, so sessions don't get "
                                                         "sandbox_task. The settings say what each one needs.")
                                        : QStringLiteral("No sandbox_task runs yet. Sessions on harnesses with host tools can "
                                                         "call it; ready here: %1.").arg(ready));
    empty_->setVisible(entries.empty());
    runs_->setVisible(!entries.empty());
    const QSignalBlocker block(runs_);
    runs_->clear();
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        const auto& run = it->run;
        const auto* open = wb_.runtime.get(run.parent);
        const auto session = open && open->summary ? qs(open->summary->title) : qs(run.parent);
        auto task = qs(run.task).section(QLatin1Char('\n'), 0, 0);
        if (task.size() > TASK_CHARS) task = task.left(TASK_CHARS - 1) + QStringLiteral("…");
        auto* item = new QListWidgetItem(QStringLiteral("[%1] %2\n%3 · %4").arg(kind_label(run.kind), task, summary(*it), session), runs_);
        item->setData(Qt::UserRole, QVariant::fromValue<qulonglong>(run.run));
        const auto icon = std::holds_alternative<sb::Running>(it->state)  ? Icon::CircleDot
                          : std::holds_alternative<sb::Failed>(it->state) ? Icon::TriangleAlert
                                                                         : Icon::Check;
        const auto role = std::holds_alternative<sb::Running>(it->state)  ? Role::accent
                          : std::holds_alternative<sb::Failed>(it->state) ? Role::danger
                                                                         : Role::ok;
        item->setIcon(qicon(icon, Size::body, role));
        if (selected_ == run.run) runs_->setCurrentItem(item);
    }
    rebuild_detail();
}

void SandboxTab::rebuild_detail() {
    clear(detail_layout_);
    const auto entry = selected_ ? service_->runs().get(*selected_) : std::nullopt;
    detail_->setVisible(entry.has_value());
    if (!entry) return diff_->show_diff(std::vector<FileDiff>{});
    const auto& run = entry->run;
    auto* task = label(qs(run.task), "label");
    task->setWordWrap(true);
    detail_layout_->addWidget(task);
    const auto where = run.isolated ? QStringLiteral("isolated %1 checkout of").arg(qs(sb::checkout_backend())) : QStringLiteral("directly in");
    detail_layout_->addWidget(label(QStringLiteral("%1 sandbox, %2 %3").arg(kind_label(run.kind), where, qs(run.workspace.string())), "mono", "muted"));
    const auto* finished = std::get_if<sb::Finished>(&entry->state);
    if (const auto* failed = std::get_if<sb::Failed>(&entry->state)) {
        detail_layout_->addWidget(label(qs(failed->error), "label", "danger"));
    } else if (finished && finished->final_message && !QString::fromStdString(*finished->final_message).trimmed().isEmpty()) {
        auto* message = label(qs(*finished->final_message), "label", "muted");
        message->setWordWrap(true);
        detail_layout_->addWidget(message);
    }
    auto* bar = new QHBoxLayout;
    if (finished && finished->applied) {
        bar->addWidget(label(QStringLiteral("Patch applied"), "label", "ok"));
    } else if (entry->pending_patch()) {
        const bool busy = applying_ == run.run;
        bar->addWidget(button(busy ? QStringLiteral("Applying…") : QStringLiteral("Apply patch"), "secondary",
                              busy ? Callback{} : Callback{[this, id = run.run] { apply(id); }}));
    }
    bar->addWidget(button(QStringLiteral("Open worker session"), "secondary", [this, worker = run.worker] {
        if (auto opened = wb_.runtime.open(SessionId(worker)); !opened) report(u"Can't open the worker session", opened.error());
    }));
    bar->addStretch(1);
    detail_layout_->addLayout(bar);
    diff_->show_diff(finished && finished->patch ? parse_unified(*finished->patch) : Result<std::vector<FileDiff>>{});
}

// ---- settings --------------------------------------------------------------------------------

QWidget* SandboxTab::build_settings() {
    auto* content = new QWidget;
    auto* layout = column(content, Size::m, Size::s);
    stub_ = label({}, "caption", "muted");
    stub_->setWordWrap(true);
    layout->addWidget(stub_);
    status_ = new QVBoxLayout;
    layout->addLayout(status_);
    auto line = [](const QString& hint) {
        auto* edit = new QLineEdit;
        edit->setPlaceholderText(hint);
        return edit;
    };
    auto* form = new QFormLayout;
    image_ = line(QStringLiteral("debian:stable-slim"));
    form->addRow(QStringLiteral("Docker image"), image_);
    network_ = new QCheckBox(QStringLiteral("Containers may use the network"));
    form->addRow(QString(), network_);
    if (built(sb::Kind::firecracker)) {
        form->addRow(QStringLiteral("Firecracker kernel"), fc_kernel_ = line(QStringLiteral("/path/to/vmlinux")));
        form->addRow(QStringLiteral("Firecracker rootfs"), fc_rootfs_ = line(QStringLiteral("/path/to/rootfs.ext4")));
    }
    if (built(sb::Kind::vm)) {
        form->addRow(QStringLiteral("VM disk image"), vm_disk_ = line(QStringLiteral("/path/to/disk.img")));
        form->addRow(QStringLiteral("VM kernel (optional)"), vm_kernel_ = line(QStringLiteral("boot from the disk")));
    }
    hosts_ = new ListEditor(QStringLiteral("SSH host (empty list: the hosts of ~/.ssh/config)"));
    form->addRow(QStringLiteral("SSH hosts"), hosts_);
    layout->addLayout(form);
    auto* bar = new QHBoxLayout;
    bar->addStretch(1);
    recheck_ = button(QStringLiteral("Recheck"), "secondary", [this] { probe(); });
    save_ = button(QStringLiteral("Save"), "primary", [this] { save(); });
    bar->addWidget(recheck_);
    bar->addWidget(save_);
    layout->addLayout(bar);
    layout->addStretch(1);
    fill_settings();
    auto* scroll = scroller(content);
    scroll->setAccessibleName(QStringLiteral("Sandbox settings"));
    return scroll;
}

void SandboxTab::fill_settings() {
    const auto& c = service_->config();
    image_->setText(qs(c.docker_image));
    network_->setChecked(c.docker_network);
    if (fc_kernel_) fc_kernel_->setText(shown(c.firecracker_kernel)), fc_rootfs_->setText(shown(c.firecracker_rootfs));
    if (vm_disk_) vm_disk_->setText(shown(c.vm_disk)), vm_kernel_->setText(shown(c.vm_kernel));
    QStringList hosts;
    for (const auto& h : c.ssh_hosts) hosts << qs(h);
    hosts_->set_items(hosts);
}

sb::Config SandboxTab::draft() const {
    auto c = service_->config(); // keeps the settings of providers this build lacks
    const auto image = image_->text().trimmed();
    c.docker_image = image.isEmpty() ? sb::Config{}.docker_image : image.toStdString();
    c.docker_network = network_->isChecked();
    if (fc_kernel_) c.firecracker_kernel = path_of(fc_kernel_), c.firecracker_rootfs = path_of(fc_rootfs_);
    if (vm_disk_) c.vm_disk = path_of(vm_disk_), c.vm_kernel = path_of(vm_kernel_);
    c.ssh_hosts.clear();
    for (const auto& h : hosts_->items())
        if (!h.trimmed().isEmpty()) c.ssh_hosts.push_back(h.trimmed().toStdString());
    return c;
}

void SandboxTab::save() {
    auto config = draft();
    if (auto saved = config.save(file_); !saved)
        return report(QStringLiteral("Can't save the sandbox settings %1").arg(qs(file_.string())), saved.error());
    service_->set_config(std::move(config));
    fill_settings();
    notify_ok(QStringLiteral("Sandbox settings saved; new sessions use them"));
    probe();
}

void SandboxTab::rebuild_status() {
    stub_->setText(service_->stub() ? QStringLiteral("Stub: %1").arg(qs(service_->stub()->string())) : qs(sb::NO_STUB));
    recheck_->setText(probing_ ? QStringLiteral("Checking…") : QStringLiteral("Recheck"));
    recheck_->setEnabled(!probing_);
    AppTool tool{.name = std::string(sb::TASK_TOOL),
                 .description = "Runs a task as a worker agent inside a sandbox; its model calls stay on this machine. With isolation it "
                                "works on a checkout and returns a patch.",
                 .details = {}};
    clear(status_);
    for (const auto& provider : sb::providers()) {
        const sb::ProviderStatus* s = nullptr;
        if (statuses_)
            if (auto it = std::ranges::find(*statuses_, provider.kind, &sb::ProviderStatus::kind); it != statuses_->end()) s = &*it;
        auto role = Role::text3;
        auto word = QStringLiteral("Checking…");
        if (s) switch (s->availability) {
            case sb::Availability::ready: role = Role::ok, word = QStringLiteral("Ready"); break;
            case sb::Availability::not_configured: role = Role::warn, word = QStringLiteral("Not configured"); break;
            case sb::Availability::unavailable: role = Role::danger, word = QStringLiteral("Unavailable"); break;
            }
        if (statuses_) tool.details.push_back({kind_label(provider.kind), word, s ? qs(s->detail) : QString(), role});
        auto* box = new QWidget;
        box->setAccessibleName(kind_label(provider.kind));
        auto* col = column(box, Size::xs, Size::xs);
        col->setContentsMargins(0, 0, 0, 0);
        auto* head = new QHBoxLayout;
        head->addWidget(dot(role));
        head->addWidget(label(kind_label(provider.kind), "body"));
        head->addWidget(label(word, "label", "muted"));
        head->addStretch(1);
        col->addLayout(head);
        if (s) {
            auto* detail = label(qs(s->detail), "caption", "muted");
            detail->setWordWrap(true);
            col->addWidget(detail);
        }
        status_->addWidget(card(box));
    }
    if (wb_.tools) wb_.tools->set_app_tool(std::move(tool));
}

} // namespace loa::ui
