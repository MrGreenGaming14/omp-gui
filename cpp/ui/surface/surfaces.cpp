#include "surface/surfaces.hpp"

#include <array>

#include <QButtonGroup>
#include <QDir>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTabBar>
#include <QTabWidget>
#include <QVBoxLayout>

#include "core/async.hpp"
#include "core/commands.hpp"
#include "core/main_window.hpp"
#include "core/workbench.hpp"
#include "kit/widgets.hpp"
#include "loa/core/schema.hpp"
#include "loa/mcp/mcp.hpp"
#include "loa/surfaces/proto.hpp"
#include "session/runtime.hpp"
#include "surface/view.hpp"

namespace loa::ui {

namespace {

using surfaces::CaptureMode;
namespace open_request = surfaces::open_request;

// Characters of a surface name shown on its tab.
constexpr qsizetype TAB_LABEL_CHARS = 18;

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

Icon kind_icon(surfaces::Origin::Kind kind) {
    switch (kind) {
    case surfaces::Origin::Kind::Browser: return Icon::Globe;
    case surfaces::Origin::Kind::Document: return Icon::FileText;
    case surfaces::Origin::Kind::Vm: return Icon::Monitor;
    case surfaces::Origin::Kind::Mcp: return Icon::Wrench;
    }
    return Icon::Square;
}

// Playwright's builds by their kind, other browsers by their executable name.
QString browser_name(const std::filesystem::path& executable) {
    const std::string path = executable.generic_string();
    if (path.find("ms-playwright/chromium_headless_shell") != std::string::npos) return QStringLiteral("Chromium headless shell (Playwright)");
    if (path.find("ms-playwright/chromium") != std::string::npos) return QStringLiteral("Chromium (Playwright)");
    return qs(executable.has_filename() ? executable.filename().string() : path);
}

// A section of the launcher: a title over `rows`.
QVBoxLayout* section(QVBoxLayout* into, const QString& title, std::vector<QWidget*> actions = {}) {
    auto* w = new QWidget;
    auto* col = column(w, Size::s, Size::s);
    col->setContentsMargins(0, 0, 0, 0);
    col->addWidget(section_header(title, actions));
    into->addWidget(w);
    return col;
}

QLineEdit* field(const QString& placeholder) {
    auto* e = new QLineEdit;
    e->setPlaceholderText(placeholder);
    e->setClearButtonEnabled(true);
    return e;
}

// `field` with a primary button after it, enabled while the field isn't blank; Enter presses it.
QWidget* submit_row(QLineEdit* edit, const QString& text, std::function<void()> on) {
    auto* row = new QWidget;
    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(0, 0, 0, 0);
    h->addWidget(edit, 1);
    auto* go = button(text, "primary", on);
    go->setEnabled(false);
    h->addWidget(go);
    QObject::connect(edit, &QLineEdit::textChanged, go, [go](const QString& t) { go->setEnabled(!t.trimmed().isEmpty()); });
    QObject::connect(edit, &QLineEdit::returnPressed, go, [go] {
        if (go->isEnabled()) go->click();
    });
    return row;
}

} // namespace

Surfaces::Surfaces(Workbench& wb) : wb_(wb) {
    wb.surfaces = this;
    setAccessibleName(QStringLiteral("surfaces"));
    auto config = surfaces::HubConfig::discover(wb.services.data / "surfaces");
    const auto saved = wb.services.read_config().surfaces;
#if defined(LOA_SURFACES_REMOTE_VIDEO)
    config.video = saved.video;
#endif
    if (saved.browser_capture == decltype(saved.browser_capture)::VirtualDisplay &&
        std::holds_alternative<std::pair<std::filesystem::path, std::filesystem::path>>(config.virtual_display))
        config.capture = CaptureMode::VirtualDisplay;
    hub_ = surfaces::SurfaceHub::make(executor(), std::move(config));

    QPointer<Surfaces> self(this);
    subscription_ = hub_->subscribe([self](const surfaces::HubEvent& e) { post(self.data(), [self, e] { self->hub_event(e); }); });
    // Server starts and tool changes don't change the surfaces a server declares.
    if (wb.services.mcp)
        wb.services.mcp->subscribe([self](const mcp::Event& e) {
            if (e.kind == mcp::Event::Kind::tools_changed) return;
            if (e.kind == mcp::Event::Kind::status && e.status.kind == mcp::Status::Kind::starting) return;
            post(self.data(), [self] { self->refresh_declared(); });
        });
    async(this, [hub = hub_] { return surfaces::McpEndpoint::start(hub); }, [this](Result<std::shared_ptr<surfaces::McpEndpoint>> started) {
        if (started) endpoint_ = std::move(*started);
        else notify(QStringLiteral("The surface MCP servers didn't start: ") + qs(started.error().msg));
    });
    // Harnesses that take host tools get the surface tools; those that only take MCP servers, the endpoint.
    wb.runtime.contribute.push_back([this](contracts::SessionConfig& c, const Target& t) {
        if (!t.caps) return;
        if (t.caps->host_tools) {
            for (auto& spec : surfaces::tools(hub_, std::nullopt)) c.host_tools.push_back(std::move(spec));
        } else if (t.caps->mcp_servers && endpoint_) {
            for (auto& spec : endpoint_->specs()) c.mcp_servers.push_back(std::move(spec));
        }
    });
    connect(&wb.runtime, &SessionRuntime::sessionEvent, this, [this](const SessionEvent& e) { session_event(e); });

    auto* col = column(this, Size::s, Size::s);
    col->setContentsMargins(0, 0, 0, 0);
    tabs_ = new QTabWidget;
    tabs_->setDocumentMode(true);
    tabs_->setTabsClosable(true);
    tabs_->tabBar()->setElideMode(Qt::ElideRight);
    // The style's base line under document-mode tabs draws bright in the dark theme.
    tabs_->tabBar()->setDrawBase(false);
    tabs_->addTab(scroller(build_launcher()), qicon(Icon::Plus), QString());
    tabs_->setTabToolTip(0, QStringLiteral("Open a surface"));
    // The launcher stays; the close button side differs per platform.
    tabs_->tabBar()->setTabButton(0, QTabBar::RightSide, nullptr);
    tabs_->tabBar()->setTabButton(0, QTabBar::LeftSide, nullptr);
    connect(tabs_, &QTabWidget::tabCloseRequested, this, [this](int i) { close_tab(i); });
    col->addWidget(tabs_);

    const QString cmd_section = QStringLiteral("Surfaces");
    const auto open = [this](QString field) { return [this, field](const QString&) { launcher(field); }; };
    wb.commands.add({.id = "surfaces.browser", .title = "Open browser surface", .section = cmd_section, .run = open("url")});
    wb.commands.add({.id = "surfaces.document", .title = "Open document surface", .section = cmd_section, .run = open("path")});
    wb.commands.add({.id = "surfaces.vm", .title = "Open VNC surface", .section = cmd_section, .run = open("address")});
    wb.window->add_tab(QStringLiteral("surfaces"), QStringLiteral("Surfaces"), Icon::Globe, this, /*listed=*/true);

    refresh_declared();
    list();
#if defined(LOA_SURFACES_REMOTE_VIDEO) && defined(LOA_REMOTE_VIDEO)
    // Tries this machine's encoders for the launcher's live video status.
    async(this, [hub = hub_] { return hub->encoders(); }, [this](std::shared_ptr<const surfaces::video::LiveVideo> e) {
        encoders_ = std::move(e);
        render_video();
    });
#endif
}

Surfaces::~Surfaces() { hub_->unsubscribe(subscription_); }

void Surfaces::launcher(const QString& field) {
    wb_.window->open_tab(QStringLiteral("surfaces"));
    tabs_->setCurrentIndex(0);
    QLineEdit* focus = field == QLatin1String("path") ? path_ : field == QLatin1String("address") ? address_ : url_;
    if (!field.isEmpty()) focus->setFocus();
}

// ---- launcher --------------------------------------------------------------------------------

QWidget* Surfaces::build_launcher() {
    auto* w = new QWidget;
    auto* col = column(w, Size::m, Size::l);
    status_ = label({}, "caption", "muted");
    status_->setWordWrap(true);
    status_->hide();
    col->addWidget(status_);
    col->addWidget(browser_section());
#if defined(LOA_SURFACES_REMOTE_VIDEO) && defined(LOA_REMOTE_VIDEO)
    col->addWidget(video_section());
#endif
    col->addWidget(document_section());
    col->addWidget(vm_section());
    declared_ = section(col, QStringLiteral("From MCP servers"));
    col->addStretch();
    // The launcher takes the pane's width: no row's minimum may widen it past the viewport.
    col->setSizeConstraint(QLayout::SetNoConstraint);
    w->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    return w;
}

QWidget* Surfaces::browser_section() {
    auto* w = new QWidget;
    auto* col = column(w, Size::s, Size::s);
    col->setContentsMargins(0, 0, 0, 0);
    col->addWidget(section_header(QStringLiteral("Browser")));
    url_ = field(QStringLiteral("Search or enter a URL"));
    col->addWidget(submit_row(url_, QStringLiteral("Open"), [this] {
        const auto url = url_->text().trimmed();
        start(QStringLiteral("Opening ") + url, open_request::Url{url.toStdString()});
    }));
    if (!hub_->config().browser) url_->setEnabled(false);
    browser_note_ = label({}, "caption", "muted");
    browser_note_->setWordWrap(true);
    col->addWidget(browser_note_);
    // Stacked, so the launcher fits a narrow pane.
    auto* row = new QVBoxLayout;
    row->setSpacing(theme().size(Size::xs));
    row->addWidget(label(QStringLiteral("Capture"), "caption", "muted"));
    capture_ = new QButtonGroup(w);
    for (auto [mode, text] : {std::pair{CaptureMode::Screencast, "Headless screencast"},
                              std::pair{CaptureMode::VirtualDisplay, "Headed on a virtual display"}}) {
        auto* b = button(QString::fromLatin1(text), "row", [this, mode] { set_capture(mode); });
        b->setCheckable(true);
        capture_->addButton(b, static_cast<int>(mode));
        row->addWidget(b);
    }
    col->addLayout(row);
    capture_note_ = label({}, "caption", "muted");
    capture_note_->setWordWrap(true);
    col->addWidget(capture_note_);
    render_capture(hub_->capture_pending());
    return w;
}

QWidget* Surfaces::video_section() {
    auto* w = new QWidget;
    auto* col = column(w, Size::s, Size::xs);
    col->setContentsMargins(0, 0, 0, 0);
    video_ = new Toggler;
    video_->setAccessibleName(QStringLiteral("Live video"));
#ifdef LOA_SURFACES_REMOTE_VIDEO
    video_->setChecked(hub_->video_enabled());
#endif
    connect(video_, &QAbstractButton::toggled, this, [this](bool on) { set_video(on); });
    col->addWidget(section_header(QStringLiteral("Live video"), {video_}));
    auto* about = label(QStringLiteral("Encode browser and VM frames as video for peers"), "caption", "muted");
    about->setWordWrap(true);
    col->addWidget(about);
    video_note_ = label({}, "caption", "muted");
    video_note_->setWordWrap(true);
    hardware_note_ = label({}, "caption", "muted");
    hardware_note_->setWordWrap(true);
    col->addWidget(video_note_);
    col->addWidget(hardware_note_);
    auto* source = label(QStringLiteral("Tabs here show the source frames: no encode or decode in the way"), "caption", "faint");
    source->setWordWrap(true);
    col->addWidget(source);
    render_video();
    return w;
}

QWidget* Surfaces::document_section() {
    auto* w = new QWidget;
    auto* col = column(w, Size::s, Size::s);
    col->setContentsMargins(0, 0, 0, 0);
    const auto open = [this] {
        auto path = path_->text().trimmed();
        if (path == QLatin1String("~") || path.startsWith(QLatin1String("~/")) || path.startsWith(QLatin1String("~\\")))
            path = QDir::homePath() + path.mid(1);
        start(QStringLiteral("Opening ") + path, open_request::File{std::filesystem::path(path.toStdWString())});
    };
    // The files the document viewer opens, for the system file dialog.
    QStringList patterns;
    for (const auto& format : surfaces::docs::formats())
        for (auto ext : format.exts) patterns << QStringLiteral("*.") + qs(ext);
    auto* browse = button(QStringLiteral("Browse\u2026"), "secondary", [this, open, patterns] {
        const auto dir = QString::fromStdWString(wb_.runtime.cwd().wstring());
        const auto file = QFileDialog::getOpenFileName(this, QStringLiteral("Open a document"), dir,
                                                       QStringLiteral("Documents (%1)").arg(patterns.join(u' ')));
        if (file.isEmpty()) return;
        path_->setText(file);
        open();
    });
    col->addWidget(section_header(QStringLiteral("Document"), {browse}));
    path_ = field(QStringLiteral("PDF, Office or image file path"));
    col->addWidget(submit_row(path_, QStringLiteral("Open"), open));
    return w;
}

QWidget* Surfaces::vm_section() {
    auto* w = new QWidget;
    auto* col = column(w, Size::s, Size::s);
    col->setContentsMargins(0, 0, 0, 0);
    col->addWidget(section_header(QStringLiteral("VM or desktop (VNC)")));
    password_ = field(QStringLiteral("Password (if the server asks)"));
    password_->setEchoMode(QLineEdit::Password);
    address_ = field(QStringLiteral("host:port"));
    col->addWidget(submit_row(address_, QStringLiteral("Connect"), [this] {
        const auto address = address_->text().trimmed();
        std::optional<std::string> password;
        if (!password_->text().isEmpty()) password = password_->text().toStdString();
        start(QStringLiteral("Connecting to ") + address, open_request::Vm{address.toStdString(), std::move(password)});
    }));
    col->addWidget(password_);
    auto* list = new QWidget;
    vms_ = column(list, Size::xs, Size::xs);
    vms_->setContentsMargins(0, 0, 0, 0);
    col->addWidget(list);
    return w;
}

void Surfaces::set_status(const QString& text, const char* tone) {
    status_->setText(text);
    status_->setVisible(!text.isEmpty());
    ui::style(status_, "tone", tone);
}

void Surfaces::render_capture(bool pending) {
    const auto selected = hub_->capture();
    const auto* missing = std::get_if<std::string>(&hub_->config().virtual_display);
    capture_->button(static_cast<int>(selected))->setChecked(true);
    capture_->button(static_cast<int>(CaptureMode::VirtualDisplay))->setEnabled(!missing);
    if (const auto& browser = hub_->config().browser) {
        const auto kind = selected == CaptureMode::VirtualDisplay ? QStringLiteral("Headed") : QStringLiteral("Headless");
        const auto sandbox = browser->sandbox ? QString() : QStringLiteral(", without Chrome's sandbox (this kernel restricts user namespaces)");
        browser_note_->setText(kind + u' ' + browser_name(browser->executable) + sandbox);
        ui::style(browser_note_, "tone", "muted");
    } else {
        browser_note_->setText(QStringLiteral("No Chrome or Chromium installed. Install one, or run `npx playwright install chromium`."));
        ui::style(browser_note_, "tone", "warn");
    }
    QString note;
    if (missing) note = QStringLiteral("Virtual display unavailable: ") + qs(*missing);
    else if (pending) note = QStringLiteral("The open browser tabs keep the current capture; new tabs use this one once they close.");
    else if (selected == CaptureMode::VirtualDisplay) note = QStringLiteral("Each tab runs headed Chrome on its own Xvfb display, captured raw.");
    capture_note_->setText(note);
    capture_note_->setVisible(!note.isEmpty());
    ui::style(capture_note_, "tone", missing ? "warn" : "muted");
}

void Surfaces::set_capture(CaptureMode mode) {
    if (auto set = hub_->set_capture(mode); !set) {
        notify(qs(set.error().msg));
        return render_capture(false);
    }
    wb_.services.edit_config("surface settings", [mode](auto& c) {
        using Capture = decltype(c.surfaces.browser_capture);
        c.surfaces.browser_capture = mode == CaptureMode::Screencast ? Capture::Screencast : Capture::VirtualDisplay;
    });
    list();
}

void Surfaces::set_video(bool enabled) {
#if defined(LOA_SURFACES_REMOTE_VIDEO) && defined(LOA_REMOTE_VIDEO)
    wb_.services.edit_config("surface settings", [enabled](auto& c) { c.surfaces.video = enabled; });
    async(this, [hub = hub_, enabled] { hub->set_video(enabled); }, [] {});
    render_video();
#else
    // The launcher has no live video toggle without the feature.
    (void)enabled;
#endif
}

// The encoder peers get (this app's renderer decodes H.264) and the hardware encoders that work.
void Surfaces::render_video() {
#if defined(LOA_SURFACES_REMOTE_VIDEO) && defined(LOA_REMOTE_VIDEO)
    namespace video = surfaces::video;
    static constexpr std::array ACCEPTED{cs::Encoding::H264};
    std::optional<cs::StreamInfo> encoder;
    QStringList hardware;
    if (encoders_) {
        if (auto info = encoders_->choose(ACCEPTED)) encoder = video::stream_info(*info);
        for (const auto& probe : encoders_->encoders())
            if (probe.works() && video::is_hardware(probe.info.accel))
                hardware << (probe.info.name.starts_with("ffmpeg ") ? qs(probe.info.name).mid(7) : qs(probe.info.name));
    }
    QString note;
    const auto codec = encoder ? qs(surfaces::proto::encoding_name(encoder->encoding)) : QString();
    if (!video_->isChecked()) note = QStringLiteral("Off: peers get frames as their source makes them (raw pixels, JPEG screencast)");
    else if (!encoders_) note = QStringLiteral("Trying this machine's encoders\u2026");
    else if (!encoder) note = QStringLiteral("No encoder works here");
    else if (encoder->hardware) note = QStringLiteral("%1 with %2, hardware encoded").arg(codec, qs(encoder->encoder));
    else note = QStringLiteral("No hardware encoder works here: %1 with %2, software encoded").arg(codec, qs(encoder->encoder));
    video_note_->setText(note);
    hardware_note_->setVisible(hardware.size() > 1);
    hardware_note_->setText(QStringLiteral("Hardware encoders: ") + hardware.join(QStringLiteral(", ")));
#endif
}

// ---- opening and closing ---------------------------------------------------------------------

void Surfaces::start(const QString& what, surfaces::OpenRequest request) {
    set_status(what, "muted");
    async(this, [hub = hub_, request = std::move(request)] { return hub->open(request); }, [this](Result<surfaces::Opened> opened) {
        if (!opened) return set_status(qs(opened.error().msg), "danger");
        set_status({}, nullptr);
        show(*opened);
        list();
    });
}

void Surfaces::show(const surfaces::Opened& opened) {
    const auto& uri = opened.info.uri;
    if (auto it = views_.find(uri); it != views_.end()) {
        tabs_->setCurrentWidget(it->second);
    } else {
        auto* view = new SurfaceView(opened.surface, hub_->config().fonts);
        auto name = qs(opened.info.name);
        if (name.size() > TAB_LABEL_CHARS) name = name.left(TAB_LABEL_CHARS - 1) + u'\u2026';
        const int index = tabs_->addTab(view, qicon(kind_icon(opened.origin.kind)), name);
        tabs_->setTabToolTip(index, qs(uri.as_str()));
        tabs_->setCurrentIndex(index);
        views_.emplace(uri, view);
    }
    if (!recorded_.contains(uri)) record(opened);
}

void Surfaces::close_tab(int index) {
    auto* view = dynamic_cast<SurfaceView*>(tabs_->widget(index));
    if (!view) return;
    async(this, [hub = hub_, uri = view->info().uri] { return hub->close(uri); }, [this](Result<> closed) {
        if (!closed) report(u"Closing the surface failed", closed.error());
        list();
    });
}

void Surfaces::detach(const cs::SurfaceUri& uri) {
    auto it = views_.find(uri);
    if (it == views_.end()) return;
    tabs_->removeTab(tabs_->indexOf(it->second));
    it->second->deleteLater();
    views_.erase(it);
}

void Surfaces::hub_event(const surfaces::HubEvent& event) {
    if (const auto* o = std::get_if<surfaces::hub_event::Opened>(&event)) {
        auto opened = hub_->opened(o->info.uri);
        if (!opened) return;
        // Opened by an agent: show it.
        if (!views_.contains(o->info.uri)) wb_.window->open_tab(QStringLiteral("surfaces"));
        show(*opened);
    } else if (const auto* c = std::get_if<surfaces::hub_event::Closed>(&event)) {
        detach(c->uri);
        record_closed(c->uri);
    }
    list();
}

void Surfaces::list() {
    async(this, [hub = hub_] { return hub->list(); }, [this](std::vector<surfaces::Listed> l) { listed(std::move(l)); });
}

// The VM endpoints and MCP-declared surfaces not open, for the launcher.
void Surfaces::listed(std::vector<surfaces::Listed> listed) {
    render_capture(hub_->capture_pending());
    clear(vms_);
    clear(declared_);
    bool declared = false;
    for (const auto& l : listed) {
        if (l.open) continue;
        const auto& info = l.info;
        const auto size = info.width > 0 ? QStringLiteral("%1\u00d7%2").arg(info.width).arg(info.height) : qs(core::as_str(info.mode));
        auto* row = row_button(qs(info.name), qs(l.origin.server()) + QStringLiteral(" \u00b7 ") + size, false, [this, uri = info.uri] {
            start(QStringLiteral("Opening ") + qs(uri.as_str()), open_request::Uri{uri});
        });
        row->setAccessibleName(qs(info.name));
        const bool vm = l.origin.kind == surfaces::Origin::Kind::Vm;
        declared = declared || !vm;
        (vm ? vms_ : declared_)->addWidget(row);
    }
    if (!declared) {
        auto* note = label(QStringLiteral("No MCP server declares a surface. Surface servers added in Tools show up here."),
                           "caption", "muted");
        note->setWordWrap(true);
        declared_->addWidget(note);
    }
}

void Surfaces::refresh_declared() {
    if (!wb_.services.mcp) return;
    async(this, [hub = hub_, mcp = *wb_.services.mcp] { return hub->refresh_declared(mcp); }, [](std::vector<std::pair<std::string, std::string>> failed) {
        if (failed.empty()) return;
        QStringList parts;
        for (const auto& [server, error] : failed) parts << qs(server) + QStringLiteral(": ") + qs(error);
        notify(QStringLiteral("Can't list the surfaces of MCP servers (%1)").arg(parts.join(QStringLiteral("; "))));
    });
}

// ---- session records -------------------------------------------------------------------------

// Records `opened` under the running turn of the shown session, else under its root.
void Surfaces::record(const surfaces::Opened& opened) {
    const auto& uri = opened.info.uri;
    const auto* session = wb_.runtime.active();
    if (!session) {
        if (std::ranges::find(unrecorded_, uri) == unrecorded_.end()) unrecorded_.push_back(uri);
        return;
    }
    const auto* root = session->dom.root();
    if (!root || !session->writer) return;
    auto parent = root->id;
    if (const auto turns = dom_turns(session->dom); !turns.empty()) {
        const auto status = turns.back()->str_attr(core::attr::STATUS).and_then([](auto s) { return core::parse<core::TurnStatus>(s); });
        if (status == core::TurnStatus::Running || status == core::TurnStatus::Waiting) parent = turns.back()->id;
    }
    auto patch = session->writer->commit(surfaces::dom_opened(parent, opened.info, opened.origin));
    if (!patch) return notify(QStringLiteral("Can't record %1 in the session: %2").arg(qs(uri.as_str()), qs(patch.error().msg)));
    recorded_[uri].emplace_back(session->id, patch->node);
}

void Surfaces::record_closed(const cs::SurfaceUri& uri) {
    std::erase(unrecorded_, uri);
    auto nodes = recorded_.extract(uri);
    if (nodes.empty()) return;
    for (const auto& [id, node] : nodes.mapped()) {
        const auto* session = wb_.runtime.get(id.as_str());
        if (!session || !session->writer) continue;
        if (auto closed = session->writer->commit(surfaces::dom_closed(node)); !closed)
            notify(QStringLiteral("Can't record %1 closed in the session: %2").arg(qs(uri.as_str()), qs(closed.error().msg)));
    }
}

void Surfaces::session_event(const SessionEvent& e) {
    if (e.kind == SessionEvent::Kind::Activated && e.id) {
        for (const auto& uri : std::exchange(unrecorded_, {}))
            if (auto opened = hub_->opened(uri)) record(*opened);
    } else if (e.kind == SessionEvent::Kind::Closed && e.id) {
        for (auto& [_, nodes] : recorded_) std::erase_if(nodes, [&](const auto& entry) { return entry.first == *e.id; });
    }
}

} // namespace loa::ui
