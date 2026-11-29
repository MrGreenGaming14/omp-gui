#include "loa/app/host.hpp"

#include <algorithm>
#include <limits>
#include <cstdio>
#include <cstdlib>
#include <cxxabi.h>
#include <typeinfo>
#include <mutex>
#include <utility>
#include <vector>

#include <asio/any_io_executor.hpp>
#include <asio/io_context.hpp>

#include <QApplication>
#include <QClipboard>
#include <QFrame>
#include <QDir>
#include <QImage>
#include <QImageReader>
#include <QKeyEvent>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMimeData>
#include <QPointer>
#include <QScrollArea>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>

#include "loa/app/panes.hpp"
#include "loa/app/routes.hpp"
#include "loa/app_runtime/session.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/time.hpp"
#include "loa/ui/app/asio_bridge.hpp"
#include "loa/ui/kit/style.hpp"
#include "loa/ui/kit/layout_button.hpp"
#include "loa/ui/kit/qt.hpp"
#include "loa/ui/kit/theme.hpp"
#include "loa/ui/kit/widgets.hpp"
#include "loa/ui/panel/view.hpp"
#include "loa/ui/session/composer/view.hpp"
#include "loa/ui/session/transcript/view.hpp"
#include "loa/ui/shell/view.hpp"
#include "loa/ui/terminal/runner.hpp"
#include "loa/ui/terminal/view.hpp"

namespace loa::app {

namespace {
// A 1px divider, as the shell and panel draw theirs.
constexpr int RULE_WIDTH = 1;

namespace kit = ui::kit;

// What a flush redraws (`AppHost::dirty_`).
constexpr unsigned DIRTY_TERMINAL = 1U << 0U;
constexpr unsigned DIRTY_COMPOSER = 1U << 1U;
constexpr unsigned DIRTY_FULL = 1U << 2U;
// The posted event that runs the queued redraw.
const auto FLUSH_EVENT = static_cast<QEvent::Type>(QEvent::registerEventType());
namespace theme = ui::kit::theme;
namespace widgets = ui::kit::widgets;

template <class... F>
struct overloaded : F... {
    using F::operator()...;
};

using loa::ui::kit::qt::px;

QString q(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

// Removes every child widget of `layout`, hiding them at once (`deleteLater` runs on the next
// event loop turn).
void clear(QVBoxLayout* layout) {
    while (auto* item = layout->takeAt(0)) {
        if (auto* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
}

// A vertical layout on `w` with the gap of `role` and no margins.
QVBoxLayout* column(QWidget* w, theme::SpaceRole role) {
    auto* layout = new QVBoxLayout(w);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(px(theme::sp(role)));
    return layout;
}

// The clipboard's image saved as a PNG in `dir`; `nullopt` when it holds none.
std::expected<std::optional<Pasted>, std::string> read_clipboard_image(const std::filesystem::path& dir) {
    const auto* mime = QApplication::clipboard()->mimeData();
    if (!mime || !mime->hasImage()) return std::optional<Pasted>{};
    const auto image = qvariant_cast<QImage>(mime->imageData());
    if (image.isNull()) return std::optional<Pasted>{};
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return std::unexpected(dir.string() + ": " + ec.message());
    const auto path = dir / (app_runtime::new_session_id() + ".png");
    if (!image.save(QString::fromStdString(path.string()), "PNG")) return std::unexpected(path.string() + ": can't write");
    return std::optional<Pasted>(
        Pasted{path, static_cast<std::uint32_t>(image.width()), static_cast<std::uint32_t>(image.height())});
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> image_size(const std::filesystem::path& path) {
    QImageReader reader(QString::fromStdString(path.string()));
    const auto size = reader.size();
    if (!size.isValid()) return std::nullopt;
    return std::pair{static_cast<std::uint32_t>(size.width()), static_cast<std::uint32_t>(size.height())};
}

// The dim layer behind an overlay window; a press on it closes the window (Rust: scrim `on_press(CloseOverlay)`).
class Scrim final : public QWidget {
  public:
    Scrim(QWidget* parent, std::function<void()> on_press) : QWidget(parent), on_press_(std::move(on_press)) {}

  protected:
    void mousePressEvent(QMouseEvent*) override { on_press_(); }

  private:
    std::function<void()> on_press_;
};

} // namespace

// ---- AppView ---------------------------------------------------------------------------------

AppView::AppView(Emit send, QWidget* parent) : QWidget(parent), emit_(std::move(send)) {
    setAccessibleName(QStringLiteral("Loa"));
    auto* root = column(this, theme::SpaceRole::Xs);
    shell_ = new ui::shell::ShellView(this);
    root->addWidget(shell_);
    connect(shell_, &ui::shell::ShellView::message, this,
            [this](const ui::shell::layout::Message& m) { emit_(msg::Shell{m}); });

    center_ = new QWidget;
    center_->setAccessibleName(QStringLiteral("Center"));
    auto* center = column(center_, theme::SpaceRole::Xs);
    // Rust stacks the notice right under the center content (`column![center, notice]`).
    center->setSpacing(0);
    pages_ = new QStackedWidget(center_);
    center->addWidget(pages_, 1);
    notice_ = widgets::label("", theme::TextRole::Caption, kit::Tone::Muted, center_);
    notice_->setAccessibleName(QStringLiteral("Notice"));
    notice_->setWordWrap(true);
    notice_->setContentsMargins(px(theme::sp(theme::SpaceRole::Xl)), px(theme::sp(theme::SpaceRole::Xs)),
                                px(theme::sp(theme::SpaceRole::Xl)), px(theme::sp(theme::SpaceRole::Xs)));
    center->addWidget(notice_);

    screen_page_ = new QWidget;
    screen_page_->setAccessibleName(QStringLiteral("Area screen"));
    column(screen_page_, theme::SpaceRole::Xs);
    pages_->addWidget(screen_page_);

    session_page_ = new QWidget;
    session_page_->setAccessibleName(QStringLiteral("Session"));
    session_layout_ = column(session_page_, theme::SpaceRole::Xs);
    transcript_ = new ui::session::transcript::TranscriptView;
    connect(transcript_, &ui::session::transcript::TranscriptView::message, this,
            [this](const ui::session::transcript::Message& m) { emit_(msg::Chat{m}); });
    // The composer floats over the transcript's bottom edge; the transcript scrolls on underneath it.
    session_body_ = new QWidget;
    auto* body = new QGridLayout(session_body_);
    body->setContentsMargins(0, 0, 0, 0);
    body->addWidget(transcript_, 0, 0);
    composer_dock_ = new QWidget;
    composer_dock_->setObjectName(QStringLiteral("ComposerFade"));
    kit::qt::style_composer_fade(*composer_dock_);
    auto* dock = new QHBoxLayout(composer_dock_);
    dock->setContentsMargins(px(theme::sp(theme::SpaceRole::Xl)), px(theme::sp(theme::SpaceRole::Xl)),
                             px(theme::sp(theme::SpaceRole::Xl)), px(theme::sp(theme::SpaceRole::M)));
    dock->setSpacing(0);
    // The composer is centered, as wide as the layout allows up to the composer width.
    auto* lane = new QWidget;
    lane->setMaximumWidth(px(theme::width(theme::LayoutRole::ComposerWidth)));
    dock_layout_ = new QHBoxLayout(lane);
    dock_layout_->setContentsMargins(0, 0, 0, 0);
    dock->addStretch(1);
    // The lane takes the width the stretches would; they only fill what its cap leaves.
    dock->addWidget(lane, std::numeric_limits<int>::max() / 4);
    dock->addStretch(1);
    body->addWidget(composer_dock_, 0, 0, Qt::AlignBottom);
    session_layout_->addWidget(session_body_, 1);
    pages_->addWidget(session_page_);

    start_page_ = new QWidget;
    start_page_->setAccessibleName(QStringLiteral("Start"));
    start_page_->setObjectName(QStringLiteral("Start"));
    start_layout_ = column(start_page_, theme::SpaceRole::L);
    pages_->addWidget(start_page_);

    composer_ = new ui::session::composer::ComposerView;
    connect(composer_, &ui::session::composer::ComposerView::message, this,
            [this](const ui::session::composer::Message& m) { emit_(msg::Composer{m}); });
    shell_->set_center(center_);

    panel_ = new QStackedWidget;
    panel_->setAccessibleName(QStringLiteral("Panel"));
    diff_ = new ui::panel::DiffView;
    connect(diff_, &ui::panel::DiffView::message, this, [this](const ui::panel::diff::Message& m) { emit_(msg::Diff{m}); });
    files_ = new ui::panel::FilesView;
    connect(files_, &ui::panel::FilesView::message, this,
            [this](const ui::panel::files::Message& m) { emit_(msg::Files{m}); });
    terminal_ = new ui::terminal::TerminalView;
    connect(terminal_, &ui::terminal::TerminalView::message, this,
            [this](const ui::terminal::Message& m) { emit_(msg::Terminal{m}); });
    area_tab_ = new QWidget;
    area_tab_->setAccessibleName(QStringLiteral("Area tab"));
    column(area_tab_, theme::SpaceRole::Xs);
    for (auto* w : {static_cast<QWidget*>(diff_), static_cast<QWidget*>(files_), static_cast<QWidget*>(terminal_), area_tab_})
        panel_->addWidget(w);
    shell_->set_panel_body(panel_);

    scrim_ = new Scrim(this, [this] { emit_(msg::Window{window_msg::CloseOverlay{}}); });
    scrim_->setAccessibleName(QStringLiteral("Scrim"));
    kit::qt::style_container(*scrim_, kit::Surface::Scrim);
    scrim_->hide();
    overlay_ = new QWidget(this);
    overlay_->setAccessibleName(QStringLiteral("Overlay"));
    column(overlay_, theme::SpaceRole::M);
    overlay_->hide();

    palette_ = new ui::shell::PaletteView(this);
    connect(palette_, &ui::shell::PaletteView::message, this,
            [this](const ui::shell::palette::Message& m) { emit_(msg::Palette{m}); });
    palette_->hide();
}

AppView::~AppView() {
    // The composer may sit outside the layouts between renders.
    if (composer_ && !composer_->parent()) delete composer_;
}

void AppView::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    place_overlays();
}

void AppView::keyPressEvent(QKeyEvent* event) {
    if (auto key = ui::shell::to_key_press(*event)) {
        emit_(msg::Keyboard{std::move(*key)});
        return;
    }
    QWidget::keyPressEvent(event);
}

void AppView::place_overlays() {
    scrim_->setGeometry(rect());
    // Overlay windows hang NavWidth / 4 below the top, centred, Xl clear of the edges, at their own size.
    const int top = px(theme::width(theme::LayoutRole::NavWidth) / 4.0F);
    const int edge = px(theme::sp(theme::SpaceRole::Xl));
    const auto hint = overlay_->sizeHint();
    const int w = std::max(0, std::min(width() - 2 * edge, hint.width()));
    const int h = std::max(0, std::min(height() - top - edge, hint.height()));
    overlay_->setGeometry((width() - w) / 2, top, w, h);
    // The palette hangs Xl * 5 below the top, as tall as its rows.
    const int ptop = px(theme::sp(theme::SpaceRole::Xl) * 5.0F);
    const int pw = std::min(width(), px(theme::width(theme::LayoutRole::PopupWidth)));
    palette_->setGeometry((width() - pw) / 2, ptop, pw, std::clamp(palette_->sizeHint().height(), 0, std::max(0, height() - ptop)));
}

void AppView::render(const App& app) {
    shell_->render(app.ctx.shell);
    render_center(app);
    render_panel(app);
    render_overlay(app);
    if (app.palette.is_open()) {
        palette_->render(app.palette);
        palette_->show();
        palette_->raise();
    } else {
        palette_->hide();
    }
    place_overlays();
}

void AppView::render_center(const App& app) {
    const auto& ctx = app.ctx;
    const auto& notice = ctx.notice();
    notice_->setText(notice ? q(*notice) : QString());
    notice_->setVisible(notice.has_value());

    QWidget* screen = nullptr;
    if (auto id = ctx.screen())
        if (const auto* area = app.areas.find(*id)) screen = area->view_screen(ctx, emit_);
    if (screen) {
        if (screen_ && screen_ != screen) {
            screen_->hide();
            screen_->deleteLater();
        }
        screen_ = screen;
        screen_page_->layout()->addWidget(screen_);
        pages_->setCurrentWidget(screen_page_);
        return;
    }
    if (const auto* active = ctx.runtime.sessions().active()) {
        const std::string session = active->id().str();
        const auto* decisions = app.areas.port<DecisionsPort>();
        transcript_->set_slot([decisions, session, send = emit_](ui::session::transcript::Slot slot) -> QWidget* {
            QWidget* card = decisions ? decisions->card(session, slot.node, send) : nullptr;
            return card ? card : widgets::label("Decision no longer available", theme::TextRole::Body, kit::Tone::Muted);
        });
        transcript_->render(app.sessions.chat, active->dom());
        for (auto** old : {&child_strip_, &child_body_})
            if (*old) {
                (*old)->hide();
                (*old)->deleteLater();
                *old = nullptr;
            }
        if (const auto* sessions = app.areas.port<SessionsPort>())
            if (auto child = sessions->view_child_center(ctx, emit_)) {
                child_strip_ = child->first;
                session_layout_->insertWidget(0, child_strip_);
                // A picked subagent's tab takes the place of the conversation and its composer.
                child_body_ = child->second;
                if (child_body_) session_layout_->insertWidget(1, child_body_, 1);
            }
        if (composer_->parent() != dock_layout_->parentWidget()) dock_layout_->addWidget(composer_);
        session_body_->setVisible(!child_body_);
        composer_->setVisible(true);
        composer_->render(ctx.composer);
        pages_->setCurrentWidget(session_page_);
        return;
    }
    render_start(app);
    pages_->setCurrentWidget(start_page_);
}

// The center with no session open: a heading, the composer and the recent sessions of the
// active project (of every project without one).
void AppView::render_start(const App& app) {
    const auto& ctx = app.ctx;
    // Unparenting the composer drops its focus; the rebuilt page gives it back.
    QPointer<QWidget> focused = QApplication::focusWidget();
    if (focused && !composer_->isAncestorOf(focused)) focused = nullptr;
    if (composer_->parent()) composer_->setParent(nullptr);
    clear(start_layout_);
    const bool starting = ctx.runtime.sessions().starting().has_value();
    const auto& project = ctx.runtime.project();
    // Where new sessions go: the active project, else the folder.
    const auto place = project ? *project : chip(*ctx.services.host.git, ctx.runtime.cwd()).path;
    // Heading, composer and recents share one column, at most the composer width, centered with
    // the page's side padding.
    auto* lane = new QWidget;
    auto* lane_row = new QHBoxLayout(lane);
    const auto xl = px(theme::sp(theme::SpaceRole::Xl));
    lane_row->setContentsMargins(xl, 0, xl, 0);
    auto* body_widget = new QWidget;
    body_widget->setMaximumWidth(px(theme::width(theme::LayoutRole::ComposerWidth)));
    auto* body = column(body_widget, theme::SpaceRole::L);
    lane_row->addStretch(1);
    lane_row->addWidget(body_widget, std::numeric_limits<int>::max() / 4);
    lane_row->addStretch(1);
    auto* head = new QWidget;
    auto* head_layout = column(head, theme::SpaceRole::Xs);
    auto* heading = widgets::label("What should we work on?", theme::TextRole::Title, kit::Tone::Normal);
    heading->setAlignment(Qt::AlignHCenter);
    head_layout->addWidget(heading);
    auto* status = widgets::label(starting ? "Starting a session in " + place + "…" : "in " + place,
                                  theme::TextRole::Body, kit::Tone::Muted);
    status->setAlignment(Qt::AlignHCenter);
    head_layout->addWidget(status);
    body->addWidget(head);
    body->addWidget(composer_);
    composer_->render(ctx.composer);
    const auto now = loa::runtime::time::now_ms();
    // Rust `divided(list_row…)`: rows in one card, split by rules, each the title and its age.
    auto* recents = new QWidget;
    recents->setObjectName(QStringLiteral("recent sessions"));
    recents->setAccessibleName(QStringLiteral("Recent sessions"));
    kit::qt::style_container(*recents, kit::Surface::Card);
    auto* rows = new QVBoxLayout(recents);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(0);
    std::size_t shown = 0;
    for (const auto* summary : ctx.shell.sidebar().recents()) {
        if (shown == RECENTS) break;
        if (project && summary->project != *project) continue;
        if (shown > 0) {
            auto* rule = new QFrame;
            rule->setFrameShape(QFrame::HLine);
            rule->setFrameShadow(QFrame::Plain);
            rule->setStyleSheet(QString::fromStdString("color: " + kit::qt::css(theme::tokens()->color(theme::ColorRole::Line)) + ";"));
            rows->addWidget(rule);
        }
        auto id = summary->id;
        auto* row = new kit::LayoutButton;
        row->setObjectName(QStringLiteral("recent row"));
        row->setAccessibleName(QString::fromStdString(summary->title));
        kit::qt::style_button(*row, kit::ButtonKind::row(false));
        auto* row_layout = new QHBoxLayout(row);
        const auto s = px(theme::sp(theme::SpaceRole::S));
        const auto m = px(theme::sp(theme::SpaceRole::M));
        row_layout->setContentsMargins(m, s, m, s);
        row_layout->setSpacing(m);
        auto* title = widgets::label(summary->title, theme::TextRole::Body, kit::Tone::Normal);
        title->setMinimumWidth(0);
        title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        row_layout->addWidget(title, 1);
        row_layout->addWidget(widgets::label(loa::runtime::time::ago(now, summary->updated), theme::TextRole::Caption, kit::Tone::Muted));
        QObject::connect(row, &QPushButton::clicked, row, [send = emit_, id] { send(msg::OpenRecent{id}); });
        rows->addWidget(row);
        ++shown;
    }
    if (shown > 0) {
        auto* recent = new QWidget;
        auto* recent_layout = column(recent, theme::SpaceRole::S);
        recent_layout->addWidget(widgets::label(project ? "Recent in " + place : std::string("Recent"),
                                                theme::TextRole::Caption, kit::Tone::Muted));
        recent_layout->addWidget(recents);
        body->addWidget(recent);
    } else {
        delete recents;
    }
    start_layout_->addStretch(1);
    start_layout_->addWidget(lane);
    start_layout_->addStretch(1);
    // Shown now rather than by Qt's deferred show of new layout children, which a render run from
    // a posted event sometimes left pending: the start page came up without its composer.
    lane->show();
    if (focused && start_page_->isVisible()) focused->setFocus();
}

void AppView::render_panel(const App& app) {
    const auto tab = app.ctx.shell.active_tab();
    // A detached tab draws in its own window; the shell shows the note in its place.
    if (!tab || app.ctx.shell.is_detached(*tab)) return;
    if (const auto* pane = panes::find(app, *tab)) {
        switch (pane->kind) {
        case panes::Kind::Diff:
            diff_->render(app.diff);
            panel_->setCurrentWidget(diff_);
            break;
        case panes::Kind::Files:
            files_->render(app.files);
            panel_->setCurrentWidget(files_);
            break;
        case panes::Kind::Terminal:
            terminal_->render(app.terminal);
            panel_->setCurrentWidget(terminal_);
            break;
        }
    } else {
        auto* layout = static_cast<QVBoxLayout*>(area_tab_->layout());
        // The tab drawn last time, redrawn in place when its area keeps it (the remote shell).
        if (area_body_ && area_body_id_ == *tab)
            for (const auto& area : app.areas.iter())
                if (area->redraw_tab(*tab, *area_body_, app.ctx)) {
                    panel_->setCurrentWidget(area_tab_);
                    return;
                }
        clear(layout);
        QWidget* body = nullptr;
        for (const auto& area : app.areas.iter())
            if ((body = area->view_tab(*tab, app.ctx, emit_))) break;
        area_body_ = body;
        area_body_id_ = *tab;
        layout->addWidget(body ? body : widgets::label("Unknown tab", theme::TextRole::Body, kit::Tone::Muted));
        panel_->setCurrentWidget(area_tab_);
    }
}

void AppView::render_terminal(const App& app) {
    // Shown in the panel, or held by a detached window.
    if (panel_->currentWidget() == terminal_ || panel_->indexOf(terminal_) < 0) terminal_->render(app.terminal);
}

QWidget* AppView::pane_widget(const App& app, std::string_view tab) {
    const auto* pane = panes::find(app, tab);
    if (!pane) return nullptr;
    switch (pane->kind) {
    case panes::Kind::Diff: diff_->render(app.diff); return diff_;
    case panes::Kind::Files: files_->render(app.files); return files_;
    case panes::Kind::Terminal: terminal_->render(app.terminal); return terminal_;
    }
    return nullptr;
}

void AppView::dock_panes(const QWidget* window) {
    for (auto* w : {static_cast<QWidget*>(diff_), static_cast<QWidget*>(files_), static_cast<QWidget*>(terminal_)})
        if (panel_->indexOf(w) < 0 && w->window() == window) panel_->addWidget(w);
}

void AppView::render_overlay(const App& app) {
    const auto& overlay = app.windows.overlay;
    scrim_->setVisible(overlay.has_value());
    overlay_->setVisible(overlay.has_value());
    if (!overlay) return;
    auto* layout = static_cast<QVBoxLayout*>(overlay_->layout());
    clear(layout);
    auto close = [send = emit_] { send(msg::Window{window_msg::CloseOverlay{}}); };
    auto* frame = new QWidget;
    frame->setAccessibleName(QStringLiteral("Window"));
    kit::qt::style_container(*frame, kit::Surface::Popup);
    auto* body = column(frame, theme::SpaceRole::M);
    // Usage is a dialog as tall as its rows, padded L; Settings and Configs are fixed windows whose
    // side nav brings its own padding (Rust `usage::view`, `window_frame`).
    if (holds_alternative<overlay::Usage>(*overlay)) {
        const int pad = px(theme::sp(theme::SpaceRole::L));
        body->setContentsMargins(pad, pad, pad, pad);
        frame->setFixedWidth(px(theme::width(theme::LayoutRole::DialogWidth)));
        frame->setMaximumHeight(px(theme::width(theme::LayoutRole::TallHeight)));
    } else {
        frame->setFixedSize(px(theme::width(theme::LayoutRole::WindowWidth)), px(theme::width(theme::LayoutRole::WindowHeight)));
    }
    layout->addWidget(frame);
    auto header = [&](QVBoxLayout* into, std::string_view title) {
        into->addWidget(widgets::section_header(title, {widgets::icon_button(loa::view::theme::Icon::X, "Close", close)}));
    };
    const auto& ctx = app.ctx;
    visit(overloaded{
                   [&](const overlay::Usage&) { body->addWidget(usage::view(app.usage, loa::runtime::time::now_ms(), emit_), 1); },
                   [&](const overlay::Settings& s) {
                       // Rust `window_frame` has no padding; `side_nav` pads its own panes.
                       body->setContentsMargins(0, 0, 0, 0);
                       std::vector<widgets::NavItem> nav;
                       for (auto tab : SETTINGS_TABS)
                           nav.push_back({label(tab), std::nullopt, tab == s.tab,
                                          [send = emit_, tab] { send(msg::Window{window_msg::OpenSettings{tab}}); }});
                       auto* page = new QWidget;
                       auto* pane = column(page, theme::SpaceRole::M);
                       header(pane, label(s.tab));
                       QWidget* content = nullptr;
                       switch (s.tab) {
                       case SettingsTab::General: {
                           // Theme help on the left, the choices in a row on the right, a rule below (Rust `general_settings`).
                           auto* general = new QWidget;
                           auto* parts = column(general, theme::SpaceRole::M);
                           auto* setting = new QHBoxLayout;
                           setting->setSpacing(px(theme::sp(theme::SpaceRole::L)));
                           auto* help = new QVBoxLayout;
                           help->setSpacing(0);
                           help->addWidget(widgets::label("Theme", theme::TextRole::Body, kit::Tone::Normal));
                           help->addWidget(widgets::label("Follows your system unless set", theme::TextRole::Label, kit::Tone::Faint));
                           setting->addLayout(help, 1);
                           auto* choices = new QHBoxLayout;
                           choices->setSpacing(px(theme::sp(theme::SpaceRole::Xs)));
                           const auto& current = ctx.shell.theme_state().preference().as_str();
                           for (const auto& [id, name] : ctx.shell.theme_state().themes()) {
                               const auto kind = id == current ? kit::ButtonKind::primary() : kit::ButtonKind::secondary();
                               choices->addWidget(widgets::text_button(name, kind, [send = emit_, id] {
                                   send(msg::Window{window_msg::SetTheme{loa::view::theme::ThemeRef{id}}});
                               }));
                           }
                           setting->addLayout(choices);
                           parts->addLayout(setting);
                           auto* rule = new QFrame;
                           rule->setFrameShape(QFrame::HLine);
                           rule->setFrameShadow(QFrame::Plain);
                           rule->setStyleSheet(QString::fromStdString("color: " + kit::qt::css(theme::tokens()->color(theme::ColorRole::Line)) + ";"));
                           parts->addWidget(rule);
                           parts->addStretch(1);
                           content = general;
                           break;
                       }
                       case SettingsTab::Peers:
                           if (const auto* peers = app.areas.find(area_id::PEERS)) content = peers->view_tab("peers", ctx, emit_);
                           break;
                       case SettingsTab::Harnesses:
                           if (const auto* models = app.areas.port<ModelsPort>())
                               content = models->page_body(to::models::Page::SignIn, emit_);
                           break;
                       case SettingsTab::Updates:
                           if (const auto* updater = app.areas.find(area_id::UPDATER)) content = updater->view_screen(ctx, emit_);
                           break;
                       }
                       if (content) pane->addWidget(content, 1);
                       body->addWidget(widgets::side_nav("Settings", nav, page), 1);
                   },
                   [&](const overlay::Configs& c) {
                       body->setContentsMargins(0, 0, 0, 0);
                       std::vector<widgets::NavItem> nav;
                       for (auto tab : CONFIGS_TABS)
                           nav.push_back({label(tab), group(tab), tab == c.tab,
                                          [send = emit_, tab] { send(msg::Window{window_msg::OpenConfigs{tab}}); }});
                       auto* page = new QWidget;
                       auto* pane = column(page, theme::SpaceRole::M);
                       header(pane, label(c.tab));
                       pane->addWidget(widgets::label(blurb(c.tab), theme::TextRole::Label, kit::Tone::Muted));
                       QWidget* content = nullptr;
                       if (c.tab == ConfigsTab::Models) {
                           if (const auto* models = app.areas.port<ModelsPort>())
                               content = models->page_body(to::models::Page::Settings, emit_);
                       } else if (c.tab == ConfigsTab::Tools) {
                           if (const auto* tools = app.areas.find(area_id::TOOLS)) content = tools->view_tab("tools", ctx, emit_);
                       } else if (c.tab == ConfigsTab::Agents) {
                           if (const auto* agents = app.areas.port<AgentsPort>()) content = agents->configs_body(ctx, emit_);
                       }
                       if (!content) {
                           const auto& docs = app.windows.docs;
                           if (docs.files.empty()) {
                               content = widgets::label("Nothing yet. omp reads these from " + std::string(places(c.tab)) + ".",
                                                        theme::TextRole::Body, kit::Tone::Muted);
                           } else {
                               auto* list = new QWidget;
                               auto* rows = column(list, theme::SpaceRole::Xs);
                               for (std::size_t i = 0; i < docs.files.size(); ++i)
                                   rows->addWidget(widgets::two_line_row(docs.files[i].name, docs.files[i].scope,
                                                                         i == docs.selected, [send = emit_, i] {
                                                                             send(msg::Window{window_msg::PickDoc{i}});
                                                                         }));
                               const auto& file = docs.files[std::min(docs.selected, docs.files.size() - 1)];
                               rows->addWidget(widgets::text_button(docs.full ? "Exit full screen" : "Full screen",
                                                                    kit::ButtonKind::ghost(), [send = emit_] {
                                                                        send(msg::Window{window_msg::ToggleDocFull{}});
                                                                    }));
                               rows->addWidget(widgets::label(file.path.string(), theme::TextRole::Caption, kit::Tone::Muted));
                               auto* scroll = new QScrollArea;
                               scroll->setWidgetResizable(true);
                               scroll->setWidget(widgets::mono_block(file.text));
                               rows->addWidget(scroll, 1);
                               content = list;
                           }
                       }
                       pane->addWidget(content, 1);
                       body->addWidget(widgets::side_nav(std::nullopt, nav, page), 1);
                   },
               },
               *overlay);
    // Shown now so `place_overlays` sizes the window to it (a pending show leaves the layout empty).
    frame->show();
    scrim_->raise();
    overlay_->raise();
}

void AppView::apply(const UiOp& op) {
    visit(overloaded{
                   [&](const ui_op::Pane& p) {
                       ui::shell::Task task{{p.op}};
                       switch (p.target) {
                       case ui_op::Pane::Target::Palette: palette_->apply(task); break;
                       case ui_op::Pane::Target::Diff: diff_->apply(task); break;
                       // The frame focuses its search; its tab strip scrolls land on its next render.
                       case ui_op::Pane::Target::Shell: shell_->apply(task); break;
                       case ui_op::Pane::Target::Files: break;
                       }
                   },
                   [&](const ui_op::Composer& c) { composer_->apply(c.task); },
                   [&](const ui_op::Chat& c) {
                       if (!c.detached) transcript_->apply(c.task);
                   },
                   [&](const ui_op::Terminal& t) { terminal_->apply(t.task); },
                   [](const auto&) {},
               },
               op);
}

// ---- AppHost ---------------------------------------------------------------------------------

AppHost::AppHost(std::unique_ptr<App> app, ui::app::AsioBridge& bridge) : app_(std::move(app)), bridge_(bridge) {
    app_->read_clipboard_image = read_clipboard_image;
    app_->image_size = image_size;
    // PTY output arrives a few bytes per read. Every read since the last GUI turn is applied in one batch with one
    // render, as iced does per frame; a render per read fell behind fast output, and the posted renders starved the
    // deferred deletes of the widgets they replaced until typing stopped arriving.
    struct Inbox {
        std::mutex lock;
        std::vector<ui::terminal::Message> messages;
    };
    auto inbox = std::make_shared<Inbox>();
    auto post = [this, alive = std::weak_ptr<bool>(alive_), inbox](ui::terminal::Message m) {
        {
            std::scoped_lock g(inbox->lock);
            inbox->messages.push_back(std::move(m));
            if (inbox->messages.size() > 1) return; // a flush is already posted
        }
        bridge_.post([this, alive, inbox] {
            std::vector<ui::terminal::Message> batch;
            {
                std::scoped_lock g(inbox->lock);
                batch.swap(inbox->messages);
            }
            if (!alive.lock()) return;
            for (auto& m : batch) run(app_->update(msg::Terminal{std::move(m)}));
            mark(DIRTY_TERMINAL);
        });
    };
    runner_ = std::make_unique<ui::terminal::Runner>(bridge_.executor().context().get_executor(), std::move(post));
}

AppHost::~AppHost() {
    *alive_ = false;
    alive_.reset();
    for (auto& [key, running] : subscriptions_) {
        running.stop.request_stop();
        if (running.timer) running.timer->deleteLater();
    }
    for (auto& [id, window] : detached_)
        if (window) window->deleteLater();
    if (main_) delete main_.data();
}

Emit AppHost::emitter() {
    return [this, alive = std::weak_ptr<bool>(alive_)](Message message) {
        bridge_.post([this, alive, message = std::move(message)]() mutable {
            if (alive.lock()) dispatch(std::move(message));
        });
    };
}

void AppHost::start(Task task) {
    run(std::move(task));
    render();
    resubscribe();
    if (qEnvironmentVariableIsSet("LOA_HOST_STATS")) {
        // Once a second: what the host did since the last line.
        auto* timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this, last = Stats{}]() mutable {
            std::fprintf(stderr, "loa-host: %llu dispatches, %llu renders, %llu partial\n",
                         static_cast<unsigned long long>(stats_.dispatches - last.dispatches),
                         static_cast<unsigned long long>(stats_.renders - last.renders),
                         static_cast<unsigned long long>(stats_.partial_renders - last.partial_renders));
            last = stats_;
        });
        timer->start(1000);
    }
}

void AppHost::dispatch(Message message) {
    ++stats_.dispatches;
    // `LOA_HOST_TRACE=1`: one stderr line per dispatched message, for finding what keeps a host busy.
    static const bool trace = qEnvironmentVariableIsSet("LOA_HOST_TRACE");
    if (trace) {
        const auto demangle = [](const char* raw) {
            int status = 0;
            char* name = abi::__cxa_demangle(raw, nullptr, nullptr, &status);
            std::string out = status == 0 && name ? name : raw;
            std::free(name);
            return out;
        };
        visit(
            [&](const auto& m) {
                std::string what = demangle(typeid(m).name());
                if constexpr (std::is_same_v<std::decay_t<decltype(m)>, msg::Area>)
                    what += std::string(" ") + std::string(m.id) + " " + demangle(m.message.type_name().c_str());
                std::fprintf(stderr, "loa-host: dispatch %s\n", what.c_str());
            },
            message);
    }
    // Terminal messages (every key and PTY read) touch only the terminal pane; a full render per key rebuilt the
    // start page and fell behind typing.
    const bool terminal = holds_alternative<msg::Terminal>(message);
    const auto* composer = get_if<msg::Composer>(&message);
    const bool edit = composer && holds_alternative<ui::session::composer::msg::Edit>(composer->message);
    auto task = app_->update(std::move(message));
    if (terminal) {
        run(std::move(task));
        mark(DIRTY_TERMINAL);
        return;
    }
    // A keystroke that only changed the editor redraws the composer alone, like iced redrawing
    // one widget: rebuilding the whole frame per key makes typing lag behind the keyboard.
    const bool composer_only = edit && task.messages.empty() && task.jobs.empty() &&
                               std::ranges::all_of(task.ops, [](const UiOp& op) { return holds_alternative<ui_op::Composer>(op); });
    run(std::move(task));
    mark(composer_only ? DIRTY_COMPOSER : DIRTY_FULL);
}

// The flush is a low-priority posted event, so the messages already queued for this turn (bridge
// completions, emitted messages, timer ticks) all run before the one redraw.
void AppHost::mark(unsigned dirty) {
    dirty_ |= dirty;
    if (flush_posted_) return;
    flush_posted_ = true;
    QCoreApplication::postEvent(this, new QEvent(FLUSH_EVENT), Qt::LowEventPriority);
}

bool AppHost::event(QEvent* event) {
    if (event->type() != FLUSH_EVENT) return QObject::event(event);
    flush_posted_ = false;
    flush();
    return true;
}

void AppHost::flush() {
    const unsigned dirty = std::exchange(dirty_, 0U);
    if (dirty & DIRTY_FULL) {
        render();
        resubscribe();
        return;
    }
    if (!view_ || !dirty) return;
    ++stats_.partial_renders;
    if (dirty & DIRTY_TERMINAL) view_->render_terminal(*app_);
    if (dirty & DIRTY_COMPOSER) {
        view_->composer()->render(app_->ctx.composer);
        resubscribe();
    }
}

void AppHost::run(Task task) {
    for (auto& message : task.messages) {
        bridge_.post([this, alive = std::weak_ptr<bool>(alive_), message = std::move(message)]() mutable {
            if (alive.lock()) dispatch(std::move(message));
        });
    }
    // The executor logs what a job throws.
    for (auto& job : task.jobs) job(emitter(), bridge_.executor());
    for (auto& op : task.ops) {
        visit(overloaded{
                       [&](const ui_op::OpenWindow& o) { open_window(o); },
                       [&](const ui_op::FocusWindow& f) {
                           if (auto it = detached_.find(f.id); it != detached_.end() && it->second) {
                               it->second->raise();
                               it->second->activateWindow();
                           }
                       },
                       [&](const ui_op::CloseWindow& c) {
                           if (auto it = detached_.find(c.id); it != detached_.end()) {
                               if (it->second) {
                                   if (view_) view_->dock_panes(it->second);
                                   it->second->deleteLater();
                               }
                               detached_.erase(it);
                           }
                       },
                       [&](const ui_op::Exit&) { QApplication::quit(); },
                       [&](const ui_op::FocusNext& f) {
                           auto* from = QApplication::focusWidget();
                           if (!from) return;
                           // The next widget in the chain that takes Tab focus, as Tab itself moves.
                           for (auto* next = f.forward ? from->nextInFocusChain() : from->previousInFocusChain();
                                next && next != from; next = f.forward ? next->nextInFocusChain() : next->previousInFocusChain()) {
                               if ((next->focusPolicy() & Qt::TabFocus) && next->isVisible() && next->isEnabled() &&
                                   next->window() == from->window()) {
                                   next->setFocus(f.forward ? Qt::TabFocusReason : Qt::BacktabFocusReason);
                                   return;
                               }
                           }
                       },
                       [&](const ui_op::Terminal& t) {
                           runner_->run(t.task, app_->terminal.backend());
                           if (view_) view_->apply(op);
                       },
                       [&](const ui_op::Pane& p) {
                           // The shell asks for the desktop's light/dark mode (Rust: `iced::system::theme()`).
                           if (holds_alternative<ui::shell::op::QuerySystemTheme>(p.op)) query_system_theme();
                           else if (view_) view_->apply(op);
                       },
                       [&](const auto&) {
                           if (view_) view_->apply(op);
                       },
                   },
                   op);
    }
}

void AppHost::open_window(const ui_op::OpenWindow& op) {
    if (app_->windows.main == op.id) {
        auto* window = new QWidget;
        window->setWindowTitle(QStringLiteral("Loa"));
        window->setAccessibleName(QStringLiteral("Loa"));
        window->resize(px(op.width), px(op.height));
        window->setMinimumSize(px(theme::width(theme::LayoutRole::MinWidth)), px(theme::width(theme::LayoutRole::MinHeight)));
        auto* layout = column(window, theme::SpaceRole::Xs);
        theme_generation_ = kit::qt::apply_active_theme();
        view_ = new AppView(emitter(), window);
        layout->addWidget(view_);
        main_ = window;
        // Desktop theme switches (Rust: `iced::system::theme_changes`).
        window->installEventFilter(this);
        // Global shortcuts, whichever widget holds focus (see `eventFilter`).
        qApp->installEventFilter(this);
        theme_watch_ = kit::qt::watch_desktop_theme([this, alive = std::weak_ptr<bool>(alive_)] {
            if (alive.lock()) query_system_theme();
        });
        window->show();
        render();
        return;
    }
    auto* window = new QWidget;
    window->setAttribute(Qt::WA_DeleteOnClose);
    window->resize(px(op.width), px(op.height));
    window->setMinimumSize(px(theme::width(theme::LayoutRole::MinWidth)), px(theme::width(theme::LayoutRole::MinHeight)));
    column(window, theme::SpaceRole::Xs);
    detached_[op.id] = window;
    connect(window, &QObject::destroyed, this, [this, id = op.id, alive = std::weak_ptr<bool>(alive_)] {
        if (!alive.lock()) return;
        if (detached_.erase(id) > 0) dispatch(msg::Window{window_msg::Closed{id}});
    });
    window->show();
    render_detached();
}

void AppHost::render_detached() {
    for (const auto& [id, what] : app_->windows.detached) {
        auto it = detached_.find(id);
        if (it == detached_.end() || !it->second) continue;
        QWidget* window = it->second;
        window->setWindowTitle(QString::fromStdString(app_->title(id)));
        auto* layout = static_cast<QVBoxLayout*>(window->layout());
        const auto* tab = std::get_if<detached::Tab>(&what);
        // The built-in panes move into the window whole (the terminal keeps its screen); keep them out of `clear`.
        QWidget* pane = view_ && tab ? view_->pane_widget(*app_, tab->id) : nullptr;
        if (pane) layout->removeWidget(pane);
        clear(layout);
        // Rust `view_window`: an icon, the title and Reattach on the side surface, a rule, the view on the ground.
        window->setObjectName(QStringLiteral("detached-window"));
        kit::qt::style_container(*window, kit::Surface::Ground);
        layout->setSpacing(0);
        auto* header = new QWidget;
        header->setObjectName(QStringLiteral("detached-header"));
        header->setAccessibleName(QStringLiteral("detached header"));
        kit::qt::style_container(*header, kit::Surface::Side);
        auto* row = new QHBoxLayout(header);
        row->setContentsMargins(px(theme::sp(theme::SpaceRole::M)), px(theme::sp(theme::SpaceRole::Xs)),
                                px(theme::sp(theme::SpaceRole::M)), px(theme::sp(theme::SpaceRole::Xs)));
        row->setSpacing(px(theme::sp(theme::SpaceRole::S)));
        auto* glyph = new QLabel;
        glyph->setPixmap(kit::tinted(kit::Icon::ExternalLink, theme::TextRole::Body, kit::Tone::Muted));
        row->addWidget(glyph);
        row->addWidget(widgets::label(app_->detached_title(what), theme::TextRole::Body, kit::Tone::Normal), 1);
        row->addWidget(widgets::text_button("Reattach", kit::ButtonKind::ghost(), [send = emitter(), id] {
            send(msg::Window{window_msg::Reattach{id}});
        }));
        layout->addWidget(header);
        auto* rule = new QFrame;
        rule->setObjectName(QStringLiteral("detached-rule"));
        rule->setFixedHeight(RULE_WIDTH);
        rule->setStyleSheet(QStringLiteral("#detached-rule { background: %1; border: none; }")
                                .arg(q(kit::qt::css(theme::tokens()->color(theme::ColorRole::Line)))));
        layout->addWidget(rule);
        QWidget* body = pane;
        if (tab) {
            for (const auto& area : app_->areas.iter())
                if (body || (body = area->view_tab(tab->id, app_->ctx, emitter()))) break;
        } else {
            const auto& key = std::get<detached::Transcript>(what).key;
            if (auto found = app_->sessions.detached_transcripts.find(key); found != app_->sessions.detached_transcripts.end()) {
                auto* chat = new ui::session::transcript::TranscriptView;
                connect(chat, &ui::session::transcript::TranscriptView::message, this,
                        [send = emitter(), key](const ui::session::transcript::Message& m) {
                            send(msg::DetachedChat{key, m});
                        });
                chat->set_slot([](ui::session::transcript::Slot) -> QWidget* {
                    return widgets::label("Decision", theme::TextRole::Caption, kit::Tone::Muted);
                });
                chat->render(found->second.chat, found->second.dom);
                body = chat;
            }
        }
        layout->addWidget(body ? body
                               : widgets::label("This transcript is no longer open", theme::TextRole::Body, kit::Tone::Muted),
                          1);
        // The panel's stack hid the pane when it was not the current page.
        if (pane) pane->show();
    }
}

void AppHost::render() {
    if (!view_) return;
    ++stats_.renders;
    // A new token set (theme pick, appearance edit, desktop switch): the app palette and stylesheet
    // follow it, and the views are rebuilt because every widget's stylesheet is built from the
    // tokens it was styled with. Iced reads the theme every frame; this is the Qt equivalent.
    if (theme::generation() != theme_generation_) {
        theme_generation_ = kit::qt::apply_active_theme();
        rebuild_view();
    }
    view_->render(*app_);
    // Detached views follow the state too (a sub-tab picked in the window, new data), as iced redraws every window.
    if (!detached_.empty()) render_detached();
    if (main_) main_->setWindowTitle(QString::fromStdString(app_->title(app_->windows.main.value_or(0))));
}

void AppHost::rebuild_view() {
    if (!main_ || !view_) return;
    auto* layout = main_->layout();
    layout->removeWidget(view_);
    view_->hide();
    view_->deleteLater();
    view_ = new AppView(emitter(), main_);
    layout->addWidget(view_);
    render_detached();
}

void AppHost::query_system_theme() {
    namespace st = ui::shell::theme;
    const auto desktop = kit::qt::desktop_variant();
    const auto mode = !desktop ? st::Mode::None : *desktop == theme::Variant::Light ? st::Mode::Light : st::Mode::Dark;
    emitter()(msg::Shell{ui::shell::layout::msg::SystemTheme{mode}});
}

bool AppHost::eventFilter(QObject* watched, QEvent* event) {
    if (watched == main_ && event->type() == QEvent::ThemeChange) query_system_theme();
    // A detached window closing hands its pane back to the panel before its children go with it.
    if (event->type() == QEvent::Close && view_ && watched != main_)
        for (const auto& [id, window] : detached_)
            if (window && window == watched) view_->dock_panes(window);
    // A press anywhere outside the open palette closes it and goes no further (Rust: the palette's
    // backdrop `mouse_area(..).on_press(Close)` covers the window).
    if (event->type() == QEvent::MouseButtonPress && main_ && view_ && app_->palette.is_open()) {
        auto* w = qobject_cast<QWidget*>(watched);
        auto* card = view_->palette();
        if (w && w->window() == main_ && card != w && !card->isAncestorOf(w)) {
            emitter()(msg::Palette{ui::shell::palette::msg::Close{}});
            return true;
        }
    }
    // The keymap is global (Rust resolves every key event of the window): a chord with Ctrl, Alt or
    // the logo key that the keymap binds runs before the focused widget sees it, and with no focus
    // widget at all (it was rebuilt away) keys landing on the window reach the view.
    if (event->type() == QEvent::KeyPress && main_ && view_) {
        auto* w = qobject_cast<QWidget*>(watched);
        if (!w || w->window() != main_) return false;
        const auto* key = static_cast<QKeyEvent*>(event);
        if (watched == main_ && QApplication::focusWidget() == nullptr) {
            if (auto press = ui::shell::to_key_press(*key)) {
                emitter()(msg::Keyboard{std::move(*press)});
                return true;
            }
            return false;
        }
        if (!(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) return false;
        auto press = ui::shell::to_key_press(*key);
        if (!press) return false;
        const auto scope = app_->palette.is_open() ? ui::shell::palette::Scope::Palette : ui::shell::palette::Scope::Global;
        if (!app_->ctx.keymap.resolve(*press, scope)) return false;
        emitter()(msg::Keyboard{std::move(*press)});
        return true;
    }
    return QObject::eventFilter(watched, event);
}

void AppHost::resubscribe() {
    std::map<std::string, Subscription> wanted;
    for (auto& sub : app_->subscription()) {
        auto key = visit([](const auto& s) { return s.key; }, sub);
        wanted.emplace(std::move(key), std::move(sub));
    }
    for (auto it = subscriptions_.begin(); it != subscriptions_.end();) {
        if (wanted.contains(it->first)) {
            ++it;
            continue;
        }
        it->second.stop.request_stop();
        if (it->second.timer) it->second.timer->deleteLater();
        it = subscriptions_.erase(it);
    }
    for (auto& [key, sub] : wanted) {
        if (subscriptions_.contains(key)) continue;
        Running running;
        visit(overloaded{
                       [&](subscription::Every& every) {
                           auto* timer = new QTimer(this);
                           timer->setInterval(static_cast<int>(every.period.count()));
                           connect(timer, &QTimer::timeout, this, [this, message = every.message] { dispatch(message); });
                           timer->start();
                           running.timer = timer;
                       },
                       [&](subscription::Stream& stream) {
                           stream.run(emitter(), running.stop.get_token(), bridge_.executor());
                       },
                   },
                   sub);
        subscriptions_.emplace(key, std::move(running));
    }
}

} // namespace loa::app
