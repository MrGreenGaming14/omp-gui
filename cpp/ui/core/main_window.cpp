#include "core/main_window.hpp"

#include <QApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QStyle>
#include <QSplitter>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>

#include "core/commands.hpp"
#include "core/usage.hpp"
#include "kit/widgets.hpp"
#include "panel/tools.hpp"
#include "session/composer.hpp"
#include "session/decisions.hpp"
#include "session/runtime.hpp"
#include "session/sessions.hpp"
#include "settings/settings.hpp"
#include "settings/projects.hpp"

namespace loa::ui {
namespace {

MainWindow* g_window = nullptr;

QString qs(std::string_view s) { return QString::fromUtf8(s.data(), qsizetype(s.size())); }

QLabel* header(const QString& text) {
    auto* l = label(text, "caption", "faint");
    l->setContentsMargins(theme().size(Size::s), theme().size(Size::m), 0, theme().size(Size::xs));
    return l;
}

} // namespace

void notify(const QString& text) {
    if (g_window) g_window->notify(text);
}

void notify_ok(const QString& text) {
    if (g_window) g_window->notify(text, "ok");
}

void report(QStringView what, const Error& error) {
    notify(QStringLiteral("%1: %2").arg(what, QString::fromStdString(error.msg)));
}

// ---- Sidebar ------------------------------------------------------------------------------------

Sidebar::Sidebar(Workbench& wb) : wb_(wb) {
    setAccessibleName(QStringLiteral("sidebar"));
    look(this, "side");
    const auto config = wb.services.read_config();
    pinned_ = {config.pinned.begin(), config.pinned.end()};
    pinned_projects_ = {config.pinned_projects.begin(), config.pinned_projects.end()};
    auto* box = column(this, Size::s, Size::xs);
    machine_button_ = button({}, "row", [this] { machine_menu(); });
    box->addWidget(machine_button_);
    auto* start = button(QStringLiteral("New session"), "accent", [this] { wb_.runtime.show_none(), wb_.runtime.start(); });
    start->setIcon(qicon(Icon::Plus, Size::body, Role::on_accent));
    box->addWidget(start);
    search_ = new QLineEdit;
    search_->setPlaceholderText(QStringLiteral("Search sessions"));
    // A themed clear button, shown while there is text.
    auto* clear_search = search_->addAction(qicon(Icon::X, Size::caption), QLineEdit::TrailingPosition);
    clear_search->setToolTip(QStringLiteral("Clear search"));
    clear_search->setVisible(false);
    connect(clear_search, &QAction::triggered, search_, &QLineEdit::clear);
    connect(search_, &QLineEdit::textChanged, this, [this, clear_search](const QString& text) {
        clear_search->setVisible(!text.isEmpty());
        recent_pages_ = 1, refresh();
    });
    box->addWidget(search_);
    auto* list = new QWidget;
    rows_ = column(list, Size::xs, Size::xs);
    rows_->setContentsMargins(0, 0, 0, 0);
    box->addWidget(scroller(list), 1);
    box->addWidget(rule());
    updates_ = button(QStringLiteral("Updates"), "row", [this] { wb_.settings->open(QStringLiteral("updates")); });
    box->addWidget(updates_);
    auto* usage = button({}, "row", [this] { open_usage(wb_); });
    auto* usage_row = new QHBoxLayout(usage);
    usage_ = label(QStringLiteral("Usage"), "label");
    usage_->setAttribute(Qt::WA_TransparentForMouseEvents);
    meter_ = new Meter;
    meter_->setAttribute(Qt::WA_TransparentForMouseEvents);
    usage_row->addWidget(usage_);
    usage_row->addWidget(meter_, 1);
    usage->setMinimumHeight(usage_row->sizeHint().height());
    box->addWidget(usage);
    box->addWidget(button(QStringLiteral("Configs"), "row", [this] { wb_.settings->open(QStringLiteral("models")); }));
    box->addWidget(button(QStringLiteral("Settings"), "row", [this] { wb_.settings->open(QStringLiteral("general")); }));
    set_updates(0);
    set_usage(std::nullopt);
    refresh();
}

void Sidebar::upsert(const contracts::SessionSummary& s) {
    auto& row = sessions_[s.id] = s;
    row.pinned = pinned_.contains(s.id);
    refresh();
}

void Sidebar::remove(const std::string& id) {
    if (sessions_.erase(id) > 0) refresh();
}

const contracts::SessionSummary* Sidebar::session(std::string_view id) const {
    const auto it = sessions_.find(id);
    return it == sessions_.end() ? nullptr : &it->second;
}

void Sidebar::set_projects(std::vector<std::string> projects) {
    projects_ = std::move(projects);
    refresh();
}

void Sidebar::set_nodes(std::vector<Node> nodes) {
    nodes_ = std::move(nodes);
    refresh();
}

void Sidebar::set_usage(std::optional<std::pair<float, QString>> meter) {
    meter_->setVisible(meter.has_value());
    meter_->set(meter ? meter->first : 0);
    usage_->setText(meter ? QStringLiteral("Usage · %1").arg(meter->second) : QStringLiteral("Usage"));
}

void Sidebar::set_updates(int count) {
    updates_->setText(count > 0 ? QStringLiteral("Updates (%1)").arg(count) : QStringLiteral("Updates"));
}

bool Sidebar::matches(const contracts::SessionSummary& s) const {
    std::string machine = machine_ ? *machine_ : std::string();
    if (!machine_)
        for (const auto& n : nodes_)
            if (n.local) machine = n.key;
    if (!machine.empty() && s.node != machine) return false;
    const auto hay = (qs(s.title) + QLatin1Char('\n') + qs(s.project.value_or("")) + QLatin1Char('\n') + qs(s.node)).toLower();
    for (const auto& term : search_->text().toLower().split(QLatin1Char(' '), Qt::SkipEmptyParts))
        if (!hay.contains(term)) return false;
    return true;
}

std::vector<std::string> Sidebar::order() const {
    std::vector<const contracts::SessionSummary*> pinned, recent;
    for (const auto& [id, s] : sessions_)
        if (matches(s)) (s.pinned ? pinned : recent).push_back(&s);
    const auto newest = [](const auto* a, const auto* b) { return a->updated != b->updated ? a->updated > b->updated : a->id < b->id; };
    std::ranges::sort(pinned, newest);
    std::ranges::sort(recent, newest);
    std::vector<std::string> out;
    for (const auto* s : pinned) out.push_back(s->id);
    for (const auto* s : recent) out.push_back(s->id);
    return out;
}

void Sidebar::toggle_pin(const std::string& id) {
    auto it = sessions_.find(id);
    if (it == sessions_.end()) return;
    it->second.pinned = !it->second.pinned;
    if (it->second.pinned) pinned_.insert(id);
    else pinned_.erase(id);
    wb_.services.edit_config("settings", [&](settings::Config& c) { c.pinned = {pinned_.begin(), pinned_.end()}; });
    refresh();
}

void Sidebar::toggle_project_pin(const std::string& project) {
    if (!pinned_projects_.erase(project)) pinned_projects_.insert(project);
    wb_.services.edit_config("settings", [&](settings::Config& c) { c.pinned_projects = {pinned_projects_.begin(), pinned_projects_.end()}; });
    refresh();
}

void Sidebar::focus_search() { search_->setFocus(), search_->selectAll(); }

void Sidebar::refresh() {
    if (queued_) return;
    queued_ = true;
    QTimer::singleShot(0, this, [this] { queued_ = false, rebuild(); });
}

void Sidebar::add_session_row(QVBoxLayout* box, const contracts::SessionSummary& s, bool indent) {
    // One highlighted row: the active session's first listing, unless a project page is shown.
    const bool active = !shown_project && !marked_ && wb_.runtime.active_id() && wb_.runtime.active_id()->as_str() == s.id;
    marked_ = marked_ || active;
    const bool running = !s.waiting && wb_.runtime.running(s.id);
    auto* row = button(qs(s.title.empty() ? s.id : s.title), "row", [this, id = s.id] { wb_.sessions->open(id); });
    row->setCheckable(true);
    row->setChecked(active);
    if (s.waiting) row->setIcon(qicon(Icon::CircleDot, Size::caption, Role::warn));
    else if (running) row->setIcon(qicon(Icon::LoaderCircle, Size::caption, Role::accent));
    else if (s.pinned) row->setIcon(qicon(Icon::Pin, Size::caption, Role::text3));
    row->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(row, &QWidget::customContextMenuRequested, this, [this, id = s.id] { session_menu(id); });
    if (indent) row->setContentsMargins(theme().size(Size::m), 0, 0, 0);
    box->addWidget(row);
}

void Sidebar::session_menu(const std::string& id) {
    const auto* s = session(id);
    if (!s) return;
    QMenu menu(this);
    menu.addAction(s->pinned ? QStringLiteral("Unpin") : QStringLiteral("Pin"), [this, id] { toggle_pin(id); });
    auto* move = menu.addMenu(QStringLiteral("Move to project"));
    move->addAction(QStringLiteral("No project"), [this, id] { wb_.projects->move(id, std::nullopt); });
    for (const auto& p : projects_) move->addAction(qs(p), [this, id, p] { wb_.projects->move(id, p); });
    menu.addAction(QStringLiteral("Delete"), [this, id] { wb_.sessions->remove(id); });
    menu.exec(QCursor::pos());
}

void Sidebar::machine_menu() {
    QMenu menu(this);
    menu.addAction(QStringLiteral("All machines"), [this] { machine_ = std::string(), refresh(); });
    for (const auto& n : nodes_)
        menu.addAction(qs(n.name) + (n.local ? QStringLiteral(" · this computer") : n.online ? QStringLiteral(" · online") : QStringLiteral(" · offline")),
                       [this, key = n.key] { machine_ = key, refresh(); });
    menu.addSeparator();
    menu.addAction(QStringLiteral("Peers…"), [this] { wb_.settings->open(QStringLiteral("peers")); });
    menu.exec(machine_button_->mapToGlobal(QPoint(0, machine_button_->height())));
}

void Sidebar::rebuild() {
    clear(rows_);
    marked_ = false;
    QString machine = QStringLiteral("This computer");
    if (machine_ && machine_->empty()) machine = QStringLiteral("All machines");
    for (const auto& n : nodes_)
        if (machine_ && *machine_ == n.key) machine = qs(n.name);
    machine_button_->setText(machine);
    // Projects: pinned first by name, then the rest; the highlighted one lists its sessions.
    auto* head = new QWidget;
    auto* h = new QHBoxLayout(head);
    h->setContentsMargins(0, 0, 0, 0);
    h->addWidget(header(QStringLiteral("Projects")), 1);
    h->addWidget(icon_button(Icon::Plus, QStringLiteral("New project"), [this] { wb_.projects->create(); }));
    rows_->addWidget(head);
    const auto query = search_->text().toLower();
    std::vector<std::string> projects;
    for (const auto& p : pinned_projects_)
        if (std::ranges::find(projects_, p) != projects_.end()) projects.push_back(p);
    for (const auto& p : projects_)
        if (!pinned_projects_.contains(p)) projects.push_back(p);
    // The expanded project: the shown project page, else the active session's, else the current one.
    const auto* live = wb_.runtime.active();
    std::optional<std::string> active_project = live && live->summary ? live->summary->project : std::nullopt;
    std::optional<std::string> highlighted = shown_project ? shown_project : live ? active_project : wb_.runtime.project();
    const auto order = this->order();
    std::vector<std::string> listed; // sessions already under the expanded project stay out of Recents
    for (const auto& p : projects) {
        if (!query.isEmpty() && !qs(p).toLower().contains(query)) continue;
        auto* row = button(qs(p), "row", [this, p] { wb_.projects->open(p); });
        row->setCheckable(true);
        // A project row is highlighted only as the shown page, or when no session is open.
        row->setChecked(shown_project ? shown_project == p : !live && highlighted == p);
        row->setIcon(qicon(pinned_projects_.contains(p) ? Icon::Pin : Icon::Folder, Size::caption));
        row->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(row, &QWidget::customContextMenuRequested, this, [this, p] {
            QMenu menu(this);
            menu.addAction(pinned_projects_.contains(p) ? QStringLiteral("Unpin") : QStringLiteral("Pin"), [this, p] { toggle_project_pin(p); });
            menu.addAction(QStringLiteral("New session here"), [this, p] { wb_.projects->new_session_in(p); });
            menu.addAction(QStringLiteral("Delete project"), [this, p] { wb_.projects->ask_delete(p); });
            menu.exec(QCursor::pos());
        });
        rows_->addWidget(row);
        if (highlighted != p) continue;
        int shown = 0, more = 0;
        for (const auto& id : order)
            if (const auto* s = session(id); s && s->project == p) (shown < 8 ? (add_session_row(rows_, *s, true), listed.push_back(id), ++shown) : ++more);
        if (more > 0) rows_->addWidget(button(QStringLiteral("%1 more").arg(more), "ghost", [this, p] { wb_.projects->open(p); }));
    }
    int pinned = 0, recent = 0;
    for (const auto& id : order) {
        const auto& s = *session(id);
        if (s.pinned) {
            if (pinned++ == 0) rows_->addWidget(header(QStringLiteral("Pinned")));
            add_session_row(rows_, s, false);
        } else if (std::ranges::find(listed, id) != listed.end()) {
            continue;
        } else if (recent < recent_pages_ * 50) {
            if (recent++ == 0) rows_->addWidget(header(QStringLiteral("Recents")));
            add_session_row(rows_, s, false);
        } else {
            rows_->addWidget(button(QStringLiteral("Show more"), "ghost", [this] { ++recent_pages_, refresh(); }));
            break;
        }
    }
    if (order.empty()) rows_->addWidget(label(search_->text().isEmpty() ? QStringLiteral("No sessions yet") : QStringLiteral("No matches"), "label", "faint"));
    rows_->addStretch(1);
}

// ---- MainWindow ---------------------------------------------------------------------------------

MainWindow::MainWindow(Workbench& wb, QWidget* session_page) : wb_(wb), session_page_(session_page) {
    g_window = this;
    wb.window = this;
    setWindowTitle(QStringLiteral("Loa"));
    setAccessibleName(QStringLiteral("main window"));
    resize(theme().size(Size::window_width), theme().size(Size::window_height));
    setMinimumSize(std::max(theme().size(Size::min_width), 720), std::max(theme().size(Size::min_height), 480));
    qApp->installEventFilter(this);
    auto* root = new QHBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    split_ = new QSplitter;
    root->addWidget(split_);
    sidebar_ = new Sidebar(wb);
    split_->addWidget(sidebar_);
    center_ = new QWidget;
    auto* center = column(center_, Size::xs, Size::xs);
    center->setContentsMargins(0, 0, 0, 0);
    topbar_ = new QHBoxLayout;
    topbar_->setContentsMargins(theme().size(Size::m), theme().size(Size::xs), theme().size(Size::s), theme().size(Size::xs));
    center->addLayout(topbar_);
    project_bar_ = new QWidget;
    project_strip_ = new QHBoxLayout(project_bar_);
    project_strip_->setContentsMargins(theme().size(Size::s), 0, theme().size(Size::s), 0);
    center->addWidget(project_bar_);
    pages_ = new QStackedWidget;
    pages_->addWidget(session_page_);
    center->addWidget(pages_, 1);
    notice_ = label({}, "label", "warn");
    // The line keeps its height while empty, so the content above never jumps.
    // ...and never widens the window: the text elides, the tooltip holds it whole.
    auto keep = notice_->sizePolicy();
    keep.setRetainSizeWhenHidden(true);
    keep.setHorizontalPolicy(QSizePolicy::Ignored);
    notice_->setSizePolicy(keep);
    notice_->hide();
    notice_timer_ = new QTimer(this);
    notice_timer_->setSingleShot(true);
    connect(notice_timer_, &QTimer::timeout, this, [this] { notify({}); });
    center->addWidget(notice_);
    split_->addWidget(center_);
    panel_ = new QWidget;
    look(panel_, "side");
    auto* panel = column(panel_, Size::xs, Size::xs);
    panel->setContentsMargins(0, 0, 0, 0);
    auto* strip = new QHBoxLayout;
    strip->setContentsMargins(theme().size(Size::s), theme().size(Size::xs), theme().size(Size::s), 0);
    // Tabs keep their labels and scroll sideways when the panel is narrow.
    auto* tabs = new QWidget;
    tab_strip_ = new QHBoxLayout(tabs);
    tab_strip_->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scroll->setWidget(tabs);
    tab_scroll_ = scroll;
    strip->addWidget(scroll, 1);
    tab_tools_ = new QHBoxLayout;
    strip->addLayout(tab_tools_);
    panel->addLayout(strip);
    tab_stack_ = new QStackedWidget;
    panel->addWidget(tab_stack_, 1);
    split_->addWidget(panel_);
    split_->setStretchFactor(1, 1);
    split_->setChildrenCollapsible(false);
    // The sidebar keeps its width; the chat and panel give way first.
    sidebar_->setMinimumWidth(theme().size(Size::nav_width) * 3 / 4);
    split_->setStretchFactor(0, 0);
    split_->setStretchFactor(2, 0);
    // The panel keeps the width it was dragged to across restarts.
    const auto layout_file = QString::fromStdString((wb.services.data / "window.ini").string());
    const int panel_width = QSettings(layout_file, QSettings::IniFormat).value(QStringLiteral("panel_width"), theme().size(Size::panel_width)).toInt();
    split_->setSizes({theme().size(Size::nav_width), theme().size(Size::window_width), panel_width});
    connect(split_, &QSplitter::splitterMoved, this, [this, layout_file] {
        if (panel_->isVisible() && split_->sizes().size() == 3)
            QSettings(layout_file, QSettings::IniFormat).setValue(QStringLiteral("panel_width"), split_->sizes()[2]);
    });
    palette_ = new Palette(wb.commands, this);
    const auto config = wb.services.read_config();
    set_project_tabs(config.project_tabs);
    connect(&wb.runtime, &SessionRuntime::sessionEvent, this, [this](const SessionEvent& e) {
        if (e.kind == SessionEvent::Kind::Activated && e.id) close_screen();
        if (e.kind == SessionEvent::Kind::Activated || e.kind == SessionEvent::Kind::Busy || e.kind == SessionEvent::Kind::TurnEnded ||
            e.kind == SessionEvent::Kind::Summary)
            rebuild_topbar(), sidebar_->refresh();
        if (e.kind == SessionEvent::Kind::Activated || e.kind == SessionEvent::Kind::Summary) rebuild_project_tabs();
    });
    connect(&wb.runtime, &SessionRuntime::notice, this, [this](const QString& text) { notify(text); });
    register_commands();
    rebuild_topbar();
}

MainWindow::~MainWindow() {
    if (g_window == this) g_window = nullptr;
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() == QEvent::ShortcutOverride) {
        auto* key = static_cast<QKeyEvent*>(event);
        // Left unaccepted so the window shortcut fires instead of the focused field taking the key.
        if (key->modifiers() == Qt::ControlModifier && (key->key() == Qt::Key_PageUp || key->key() == Qt::Key_PageDown))
            return key->ignore(), true;
    }
    return QWidget::eventFilter(watched, event);
}

std::optional<std::string> MainWindow::current_project() const {
    // A shown session decides (even one without a project); otherwise the project in use.
    if (const auto* s = wb_.runtime.active(); screen_id_ != QStringLiteral("project") && s && s->summary) return s->summary->project;
    return wb_.runtime.project();
}

void MainWindow::full_screen(const QString& what) {
    if (full_.isEmpty()) panel_was_ = panel_->isVisible();
    full_ = full_ == what ? QString() : what;
    sidebar_->setVisible(full_.isEmpty());
    center_->setVisible(full_ != QStringLiteral("panel"));
    panel_->setVisible(full_.isEmpty() ? panel_was_ : full_ == QStringLiteral("panel"));
    rebuild_topbar();
    rebuild_tabs();
}

void MainWindow::notify(const QString& text, const char* tone) {
    notice_->setText(notice_->fontMetrics().elidedText(text, Qt::ElideRight, std::max(center_->width() - theme().size(Size::s) * 2, 80)));
    notice_->setProperty("tone", QString::fromLatin1(tone));
    notice_->style()->unpolish(notice_);
    notice_->style()->polish(notice_);
    notice_->setVisible(!text.isEmpty());
    notice_->setToolTip(text);
    // A notice goes stale: it clears after a while unless a newer one replaced it.
    if (text.isEmpty()) notice_timer_->stop();
    else notice_timer_->start(8000);
}

void MainWindow::show_screen(const QString& id, QWidget* screen) {
    if (screen_ && screen_ != screen) pages_->removeWidget(screen_);
    screen_id_ = id;
    screen_ = screen;
    if (pages_->indexOf(screen) < 0) pages_->addWidget(screen);
    pages_->setCurrentWidget(screen);
    screen->show();
    if (id == QStringLiteral("project")) rebuild_project_tabs();
    rebuild_topbar();
}

void MainWindow::close_screen() {
    if (screen_) pages_->removeWidget(screen_);
    screen_ = nullptr;
    screen_id_.clear();
    sidebar_->shown_project.reset();
    sidebar_->refresh();
    pages_->setCurrentWidget(session_page_);
    rebuild_topbar();
    rebuild_project_tabs();
}

void MainWindow::add_tab(const QString& id, const QString& title, Icon icon, QWidget* body, bool listed) {
    tabs_.insert_or_assign(id, Tab{title, icon, body, listed, nullptr});
    tab_stack_->addWidget(body);
    if (listed && !order_.contains(id)) order_.append(id);
    if (current_tab_.isEmpty() && listed) current_tab_ = id;
    rebuild_tabs();
}

QStringList MainWindow::tabs() const { return order_; }

void MainWindow::open_tab(const QString& id) {
    const auto it = tabs_.find(id);
    if (it == tabs_.end()) return notify(QStringLiteral("There is no %1 tab").arg(id));
    if (it->second.window) return it->second.window->raise(), it->second.window->activateWindow();
    if (!order_.contains(id)) order_.append(id);
    current_tab_ = id;
    panel_->show();
    rebuild_tabs();
}

void MainWindow::reveal_tab(const QString& id) {
    if (!panel_->isVisible()) return open_tab(id);
    if (!order_.contains(id) && tabs_.contains(id)) order_.append(id), rebuild_tabs();
}

void MainWindow::toggle_panel() {
    panel_->setVisible(!panel_->isVisible());
    // Closing the panel gives its width to the chat, and the sidebar its default width back.
    if (!panel_->isVisible() && split_->count() == 3)
        split_->setSizes({theme().size(Size::nav_width), std::max(0, split_->width() - theme().size(Size::nav_width)), 0});
}

void MainWindow::rebuild_tabs() {
    clear(tab_strip_);
    // Measured from the buttons: a rebuild on a shown window adds them hidden (Qt shows them on the
    // next event-loop turn), and the layout leaves hidden widgets out of its size hint.
    int row = 0;
    for (const auto& id : order_) {
        auto& tab = tabs_.at(id);
        if (tab.window) continue;
        auto* b = button(tab.title, "tab", [this, id] { current_tab_ = id, rebuild_tabs(); });
        b->setIcon(qicon(tab.icon, Size::caption));
        b->setCheckable(true);
        b->setChecked(id == current_tab_);
        // Never squeezed below the label; the strip scrolls instead.
        b->setMinimumWidth(b->sizeHint().width());
        row = std::max(row, b->sizeHint().height());
        tab_strip_->addWidget(b);
    }
    tab_strip_->addStretch(1);
    // A fixed row: the pills never scroll vertically, and the sideways scrollbar sits below them.
    const auto margins = tab_strip_->contentsMargins();
    row += margins.top() + margins.bottom();
    tab_strip_->parentWidget()->setFixedHeight(row);
    tab_scroll_->setFixedHeight(row + style()->pixelMetric(QStyle::PM_ScrollBarExtent));
    clear(tab_tools_);
    const bool full = full_ == QStringLiteral("panel");
    tab_tools_->addWidget(icon_button(full ? Icon::Minimize : Icon::Maximize, full ? QStringLiteral("Exit full screen") : QStringLiteral("Full-screen panel"),
                                      [this] { full_screen(QStringLiteral("panel")); }));
    tab_tools_->addWidget(icon_button(Icon::ExternalLink, QStringLiteral("Open in a window"), [this] { detach_tab(current_tab_); }));
    tab_tools_->addWidget(icon_button(Icon::PanelRightClose, QStringLiteral("Hide panel"), [this] { toggle_panel(); }));
    if (const auto it = tabs_.find(current_tab_); it != tabs_.end() && !it->second.window) tab_stack_->setCurrentWidget(it->second.body);
}

void MainWindow::detach_tab(const QString& id) {
    const auto it = tabs_.find(id);
    if (it == tabs_.end() || it->second.window) return;
    auto* window = new QWidget(nullptr, Qt::Window);
    window->setAttribute(Qt::WA_DeleteOnClose);
    window->setWindowTitle(QStringLiteral("%1 — Loa").arg(it->second.title));
    window->resize(theme().size(Size::detach_width), theme().size(Size::detach_height));
    auto* box = new QVBoxLayout(window);
    box->setContentsMargins(0, 0, 0, 0);
    box->addWidget(it->second.body);
    it->second.body->show();
    it->second.window = window;
    // Closing the window gives the tab back to the panel.
    connect(window, &QObject::destroyed, this, [this, id] {
        auto& tab = tabs_.at(id);
        tab_stack_->addWidget(tab.body);
        tab.window = nullptr;
        rebuild_tabs();
    });
    connect(this, &QObject::destroyed, window, &QWidget::close);
    window->show();
    if (current_tab_ == id)
        for (const auto& other : order_)
            if (!tabs_.at(other).window) current_tab_ = other;
    rebuild_tabs();
}

void MainWindow::rebuild_topbar() {
    clear(topbar_);
    const auto* s = wb_.runtime.active();
    QString title = QStringLiteral("New session");
    if (s && s->summary) title = qs(s->summary->title.empty() ? s->id.as_str() : s->summary->title);
    if (screen_id_ == QStringLiteral("project") && wb_.runtime.project()) title = qs(*wb_.runtime.project());
    else if (screen_id_ == QStringLiteral("new-project")) title = QStringLiteral("New project");
    else if (screen_id_ == QStringLiteral("settings")) title = QStringLiteral("Settings");
    else if (screen_id_ == QStringLiteral("usage")) title = QStringLiteral("Usage");
    topbar_->addWidget(label(title, "heading"));
    if (s && screen_id_.isEmpty())
        if (auto status = turn_status(s->dom)) topbar_->addWidget(label(qs(*status), "label", *status == "Error" ? "danger" : "muted"));
    if (const auto p = current_project(); p && screen_id_ != QStringLiteral("project")) topbar_->addWidget(label(qs(*p), "label", "faint"));
    topbar_->addStretch(1);
    topbar_->addWidget(icon_button(Icon::Search, QStringLiteral("Command palette"), [this] { palette_->toggle(); }));
    const bool full = full_ == QStringLiteral("chat");
    topbar_->addWidget(icon_button(full ? Icon::Minimize : Icon::Maximize, full ? QStringLiteral("Exit full screen") : QStringLiteral("Full-screen chat"),
                                   [this] { full_screen(QStringLiteral("chat")); }));
    topbar_->addWidget(icon_button(Icon::PanelRight, QStringLiteral("Toggle right panel"), [this] { toggle_panel(); }));
}

void MainWindow::set_project_tabs(bool on) {
    project_tabs_ = on;
    project_bar_->setVisible(on);
    rebuild_project_tabs();
}

void MainWindow::rebuild_project_tabs() {
    if (!project_tabs_) return;
    if (const auto& p = wb_.runtime.project(); p && std::ranges::find(open_projects_, *p) == open_projects_.end()) open_projects_.push_back(*p);
    if (const auto* s = wb_.runtime.active(); s && s->summary && s->summary->project &&
                                              std::ranges::find(open_projects_, *s->summary->project) == open_projects_.end())
        open_projects_.push_back(*s->summary->project);
    clear(project_strip_);
    for (const auto& p : open_projects_) {
        auto* b = button(qs(p), "tab", [this, p] { wb_.projects->open(p); });
        b->setCheckable(true);
        b->setChecked(current_project() == p);
        project_strip_->addWidget(b);
        project_strip_->addWidget(icon_button(Icon::X, QStringLiteral("Close project tab"), [this, p] {
            std::erase(open_projects_, p);
            rebuild_project_tabs();
        }));
    }
    project_strip_->addStretch(1);
}

void MainWindow::step_project_tab(bool forward) {
    if (open_projects_.empty()) return notify(QStringLiteral("No project tabs"));
    const auto current = current_project();
    auto it = current ? std::ranges::find(open_projects_, *current) : open_projects_.end();
    const auto n = std::ptrdiff_t(open_projects_.size());
    std::ptrdiff_t at = it == open_projects_.end() ? (forward ? 0 : n - 1) : ((it - open_projects_.begin()) + (forward ? 1 : n - 1)) % n;
    wb_.projects->open(open_projects_[std::size_t(at)]);
}

void MainWindow::escape() {
    if (palette_->isVisible()) return palette_->hide();
    if (wb_.decisions && wb_.decisions->dismiss()) return;
    if (!screen_id_.isEmpty()) return close_screen();
    if (!full_.isEmpty()) return full_screen(full_);
    wb_.runtime.interrupt();
}

void MainWindow::register_commands() {
    auto& t = wb_.commands;
    const auto add = [&](const char* id, const char* title, QKeySequence keys, std::function<void()> run) {
        t.add({QString::fromLatin1(id), QString::fromUtf8(title), QStringLiteral("Commands"), keys, {}, {}, {},
               [run = std::move(run)](const QString&) { run(); }, {}});
    };
    const auto go = [this](const std::string& id) { wb_.sessions->open(id); };
    const auto step = [this, go](bool forward) {
        const auto order = sidebar_->order();
        if (order.empty()) return notify(QStringLiteral("No sessions yet"));
        const auto& active = wb_.runtime.active_id();
        auto it = active ? std::ranges::find(order, active->str()) : order.end();
        const auto n = std::ptrdiff_t(order.size());
        const auto at = it == order.end() ? (forward ? 0 : n - 1) : ((it - order.begin()) + (forward ? 1 : n - 1)) % n;
        go(order[std::size_t(at)]);
    };
    t.add({QStringLiteral("session.new"), QStringLiteral("New session"), QStringLiteral("Commands"), QKeySequence(QStringLiteral("Ctrl+N")),
           QStringLiteral("new"), QStringLiteral("Start a new session"), {},
           [this](const QString&) { wb_.runtime.show_none(), wb_.runtime.start(); }, {}});
    add("palette.toggle", "Command palette", QKeySequence(QStringLiteral("Ctrl+K")), [this] { palette_->toggle(); });
    add("keymap.show", "Keyboard shortcuts", QKeySequence(QStringLiteral("Ctrl+/")), [this] { palette_->open(true); });
    add("panel.toggle", "Toggle right panel", QKeySequence(QStringLiteral("Ctrl+B")), [this] { toggle_panel(); });
    add("panel.agents", "Open Agents tab", QKeySequence(QStringLiteral("Alt+A")), [this] { open_tab(QStringLiteral("agents")); });
    add("view.chat.full", "Toggle full-screen chat", QKeySequence(QStringLiteral("Ctrl+Shift+M")), [this] { full_screen(QStringLiteral("chat")); });
    add("view.panel.full", "Toggle full-screen panel", QKeySequence(QStringLiteral("Ctrl+Shift+B")), [this] { full_screen(QStringLiteral("panel")); });
    add("session.interrupt", "Interrupt session", QKeySequence(Qt::Key_Escape), [this] { escape(); });
    add("session.next", "Next session", QKeySequence(QStringLiteral("Ctrl+Tab")), [step] { step(true); });
    add("session.previous", "Previous session", QKeySequence(QStringLiteral("Ctrl+Shift+Tab")), [step] { step(false); });
    add("project.tab.next", "Next project tab", QKeySequence(QStringLiteral("Ctrl+PgDown")), [this] { step_project_tab(true); });
    add("project.tab.previous", "Previous project tab", QKeySequence(QStringLiteral("Ctrl+PgUp")), [this] { step_project_tab(false); });
    add("composer.focus", "Focus the composer", QKeySequence(QStringLiteral("Ctrl+L")), [this] { close_screen(), wb_.composer->focus(); });
    add("sidebar.search", "Search sessions", QKeySequence(QStringLiteral("Ctrl+Shift+F")), [this] { sidebar_->focus_search(); });
    add("sidebar.tools", "Show tools", {}, [this] { open_tab(QStringLiteral("tools")); });
    add("sidebar.peers", "Show peers", {}, [this] { wb_.settings->open(QStringLiteral("peers")); });
    t.add({QStringLiteral("project.tabs.toggle"), {}, QStringLiteral("Commands"), {}, {}, {}, {}, {}, [this] {
               Command c{QStringLiteral("project.tabs.toggle"), project_tabs_ ? QStringLiteral("Hide project tabs") : QStringLiteral("Show project tabs"),
                         QStringLiteral("Commands"), {}, {}, {}, {}, [this](const QString&) {
                             set_project_tabs(!project_tabs_);
                             wb_.services.edit_config("settings", [&](settings::Config& c) { c.project_tabs = project_tabs_; });
                         }, {}};
               return std::vector<Command>{c};
           }});
    t.add({QStringLiteral("sidebar.pin"), {}, QStringLiteral("Session"), {}, {}, {}, {}, {}, [this] {
               std::vector<Command> out;
               const auto& id = wb_.runtime.active_id();
               const auto* s = id ? sidebar_->session(id->as_str()) : nullptr;
               if (s)
                   out.push_back({QStringLiteral("sidebar.pin"), s->pinned ? QStringLiteral("Unpin session") : QStringLiteral("Pin session"),
                                  QStringLiteral("Session"), {}, {}, {}, {}, [this, id = s->id](const QString&) { sidebar_->toggle_pin(id); }, {}});
               return out;
           }});
    t.add({QStringLiteral("project.pin"), {}, QStringLiteral("Projects"), {}, {}, {}, {}, {}, [this] {
               std::vector<Command> out;
               for (const auto& p : sidebar_->projects())
                   out.push_back({QStringLiteral("project.pin.") + qs(p),
                                  QStringLiteral("%1 project: %2").arg(sidebar_->project_pinned(p) ? QStringLiteral("Unpin") : QStringLiteral("Pin"), qs(p)),
                                  QStringLiteral("Projects"), {}, {}, {}, {}, [this, p](const QString&) { sidebar_->toggle_project_pin(p); }, {}});
               return out;
           }});
    // Ctrl+1…9: the n-th session in the sidebar; Ctrl+Alt+1…9: the n-th panel tab.
    for (int n = 1; n <= 9; ++n) {
        t.add({QStringLiteral("session.goto.%1").arg(n), {}, QStringLiteral("Sessions"), QKeySequence(QStringLiteral("Ctrl+%1").arg(n)), {}, {}, {},
               [this, n, go](const QString&) {
                   const auto order = sidebar_->order();
                   if (std::size_t(n) > order.size()) return notify(QStringLiteral("There is no session %1 in the sidebar").arg(n));
                   go(order[std::size_t(n - 1)]);
               }, {}});
        t.add({QStringLiteral("panel.tab.%1").arg(n), {}, QStringLiteral("Commands"), QKeySequence(QStringLiteral("Ctrl+Alt+%1").arg(n)), {}, {}, {},
               [this, n](const QString&) {
                   if (n > order_.size()) return notify(QStringLiteral("There is no panel tab %1").arg(n));
                   open_tab(order_[n - 1]);
               }, {}});
    }
    t.add({QStringLiteral("session.goto"), {}, QStringLiteral("Sessions"), {}, {}, {}, {}, {}, [this, go] {
               std::vector<Command> out;
               const auto order = sidebar_->order();
               for (std::size_t i = 0; i < order.size() && i < 50; ++i) {
                   const auto* s = sidebar_->session(order[i]);
                   out.push_back({QStringLiteral("session.goto.%1").arg(i + 1), QStringLiteral("Go to session: %1").arg(qs(s ? s->title : order[i])),
                                  QStringLiteral("Sessions"), i < 9 ? QKeySequence(QStringLiteral("Ctrl+%1").arg(i + 1)) : QKeySequence(), {}, {}, {},
                                  [go, id = order[i]](const QString&) { go(id); }, {}});
               }
               return out;
           }});
    t.add({QStringLiteral("tab"), {}, QStringLiteral("Commands"), {}, {}, {}, {}, {}, [this] {
               std::vector<Command> out;
               for (const auto& [id, tab] : tabs_)
                   // Agents has its own keyed command above.
                   if (id != QStringLiteral("agents"))
                       out.push_back({QStringLiteral("tab.") + id, QStringLiteral("Open %1 tab").arg(tab.title), QStringLiteral("Commands"), {}, {}, {}, {},
                                      [this, id](const QString&) { open_tab(id); }, {}});
               return out;
           }});
}

} // namespace loa::ui
