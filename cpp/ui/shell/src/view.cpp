#include "loa/ui/shell/view.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include <QAction>
#include <QApplication>
#include <QPointer>
#include <QEnterEvent>
#include <QFrame>
#include <QPainter>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QSignalBlocker>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QVBoxLayout>

#include "loa/ui/kit/layout_button.hpp"
#include "loa/ui/kit/icons.hpp"
#include "loa/ui/kit/qt.hpp"
#include "loa/ui/kit/widgets.hpp"

namespace loa::ui::shell {

namespace {

using kit::Surface;
using kit::Tone;
using kit::theme::SpaceRole;
using kit::theme::TextRole;
using loa::view::theme::Icon;
namespace kw = kit::widgets;
namespace is = loa::view::shell::sidebar_intent;
namespace in = loa::view::shell::intent;

int px(float v) { return static_cast<int>(std::lround(v)); }
int spx(SpaceRole r) { return px(kit::theme::sp(r)); }
QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

QVBoxLayout* column(QWidget* w, int spacing = 0) {
    auto* l = new QVBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(spacing);
    return l;
}
QHBoxLayout* row(QWidget* w, int spacing = 0) {
    auto* l = new QHBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(spacing);
    return l;
}
QWidget* surface(Surface s, const char* name, QWidget* parent = nullptr) {
    auto* w = new QWidget(parent);
    w->setObjectName(QString::fromLatin1(name));
    w->setAccessibleName(QString::fromLatin1(name));
    w->setAttribute(Qt::WA_StyledBackground);
    kit::qt::style_container(*w, s);
    return w;
}
QLabel* icon_label(Icon i, TextRole r, Tone t) {
    auto* l = new QLabel;
    l->setPixmap(kit::tinted(i, r, t));
    l->setAccessibleName(qs(kit::icon_file(i)));
    return l;
}

// ---- sidebar pieces (port of `loa-ui-shell/src/sidebar.rs` helpers) ----

// `row_pad`: Xs * 1.75 tall, S * 1.25 wide.
int row_pad_y() { return px(kit::theme::sp(SpaceRole::Xs) * 1.75F); }
int row_pad_x() { return px(kit::theme::sp(SpaceRole::S) * 1.25F); }

// `line`: S apart, centred.
QHBoxLayout* line() {
    auto* l = new QHBoxLayout;
    l->setSpacing(spx(SpaceRole::S));
    l->setAlignment(Qt::AlignVCenter);
    return l;
}

// `row_button`: a full-width row of `content` with the row look.
QPushButton* row_button(QLayout* content, bool selected, std::function<void()> on, std::string_view name) {
    auto* b = new kit::LayoutButton;
    b->setLayout(content);
    content->setContentsMargins(row_pad_x(), row_pad_y(), row_pad_x(), row_pad_y());
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    b->setAccessibleName(qs(name));
    kit::qt::style_button(*b, kit::ButtonKind::row(selected));
    QObject::connect(b, &QPushButton::clicked, b, [on = std::move(on)] { on(); });
    return b;
}

// `status_dot`: an S-square dot, ok when online, else the third text colour.
class Dot final : public QWidget {
  public:
    explicit Dot(bool online) : online_(online) {
        setAccessibleName(online ? QStringLiteral("online") : QStringLiteral("offline"));
        setFixedSize(spx(SpaceRole::S), spx(SpaceRole::S));
    }

  protected:
    void paintEvent(QPaintEvent*) override {
        const auto t = kit::theme::tokens();
        const qreal r = std::min<qreal>(t->radius(kit::theme::RadiusRole::Dot), width() / 2.0);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(kit::qt::qcolor(t->color(online_ ? kit::theme::ColorRole::Ok : kit::theme::ColorRole::Text3)));
        p.drawRoundedRect(rect(), r, r);
    }

  private:
    bool online_;
};

// `row_action`: a ghost button with a label-sized muted icon, padded Xs.
QPushButton* row_action(Icon glyph, std::string_view tip, std::function<void()> on) {
    auto* b = new QPushButton;
    b->setIcon(kit::qicon(glyph, TextRole::Label, Tone::Muted));
    const int s = px(kit::theme::text_size(TextRole::Label));
    b->setIconSize(QSize(s, s));
    b->setToolTip(qs(tip));
    b->setAccessibleName(qs(tip));
    kit::qt::style_button(*b, kit::ButtonKind::ghost());
    const int pad = spx(SpaceRole::Xs);
    b->setFixedSize(s + 2 * pad, s + 2 * pad);
    QObject::connect(b, &QPushButton::clicked, b, [on = std::move(on)] { on(); });
    return b;
}

// `hover(body, row_actions(...))`: the actions show over the end of the row while the pointer is on it,
// on a backing the colour of the row so they cover the end of the title.
class HoverRow final : public QWidget {
  public:
    HoverRow(QWidget* body, const std::vector<QPushButton*>& actions, bool selected, std::string_view name) {
        setAccessibleName(qs(name));
        auto* l = new QVBoxLayout(this);
        l->setContentsMargins(0, 0, 0, 0);
        l->addWidget(body);
        actions_ = new QWidget(this);
        static int serial = 0;
        actions_->setObjectName(QStringLiteral("row-actions-%1").arg(++serial));
        actions_->setAccessibleName(QStringLiteral("row actions"));
        actions_->setAttribute(Qt::WA_StyledBackground);
        const auto t = kit::theme::tokens();
        const auto fill = t->color(selected ? kit::theme::ColorRole::Selected : kit::theme::ColorRole::Hover);
        actions_->setStyleSheet(QStringLiteral("#%1 { background: %2; }").arg(actions_->objectName(), qs(kit::qt::css(fill))));
        auto* al = new QHBoxLayout(actions_);
        const int half = spx(SpaceRole::Xs) / 2;
        al->setContentsMargins(half, 0, half, 0);
        al->setSpacing(half);
        for (auto* a : actions) al->addWidget(a);
        actions_->adjustSize();
        actions_->hide();
        setAttribute(Qt::WA_Hover);
    }

  protected:
    void enterEvent(QEnterEvent*) override { reveal(true); }
    void leaveEvent(QEvent*) override { reveal(false); }
    void showEvent(QShowEvent*) override { reveal(underMouse()); }
    void resizeEvent(QResizeEvent*) override { place(); }

  private:
    void place() {
        const auto s = actions_->sizeHint();
        actions_->setGeometry(width() - s.width() - spx(SpaceRole::Xs), (std::min(height(), body_height()) - s.height()) / 2, s.width(), s.height());
    }
    int body_height() const { return layout()->itemAt(0)->widget()->height(); }
    void reveal(bool on) {
        if (on) {
            place();
            actions_->raise();
        }
        actions_->setVisible(on);
    }
    QWidget* actions_;
};

// `header`: a faint caption, M above, Xs below, lined up with the row text.
QWidget* header(std::string_view text) {
    auto* w = new QWidget;
    w->setAccessibleName(qs(text));
    auto* l = column(w);
    l->setContentsMargins(row_pad_x(), spx(SpaceRole::M), 0, spx(SpaceRole::Xs));
    l->addWidget(kw::label(text, TextRole::Caption, Tone::Faint));
    return w;
}

// `hint`: a faint label line, Xs above and below, lined up with the row text.
QWidget* hint(std::string_view text) {
    auto* w = new QWidget;
    w->setAccessibleName(qs(text));
    auto* l = column(w);
    l->setContentsMargins(row_pad_x(), spx(SpaceRole::Xs), 0, spx(SpaceRole::Xs));
    l->addWidget(kw::label(text, TextRole::Label, Tone::Faint));
    return w;
}

// Left indent of M for a project's sessions and a session's project list.
QWidget* indent(QWidget* inner, int bottom = 0) {
    auto* w = new QWidget;
    w->setAccessibleName(inner->accessibleName());
    auto* l = column(w);
    l->setContentsMargins(spx(SpaceRole::M), 0, 0, bottom);
    l->addWidget(inner);
    return w;
}

// A label that elides on the right instead of widening its row (`Wrapping::None` + `clip`).
QLabel* clipped(std::string_view s, TextRole r, Tone t) {
    auto* l = kw::label(s, r, t);
    l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    l->setMinimumWidth(0);
    return l;
}

// A splitter grab area: reports the press, the cursor's x in the frame while held, and the release.
class Edge final : public QWidget {
  public:
    Edge(ShellView* frame, layout::Pane pane, std::function<void(layout::Message)> send)
        : frame_(frame), pane_(pane), send_(std::move(send)) {
        setAccessibleName(pane == layout::Pane::Sidebar ? QStringLiteral("sidebar edge") : QStringLiteral("panel edge"));
        setCursor(Qt::SplitHCursor);
        setFixedWidth(px(kw::splitter_width()));
    }

  protected:
    void mousePressEvent(QMouseEvent*) override { send_(layout::msg::DragStart{pane_}); }
    void mouseMoveEvent(QMouseEvent* e) override {
        send_(layout::msg::DragMove{static_cast<float>(frame_->mapFromGlobal(e->globalPosition().toPoint()).x())});
    }
    void mouseReleaseEvent(QMouseEvent*) override { send_(layout::msg::DragEnd{}); }
    // Drawn as the 1px divider down its middle (Rust `splitter_edge`).
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.fillRect(width() / 2, 0, 1, height(), kit::qt::qcolor(kit::theme::tokens()->color(kit::theme::ColorRole::Line)));
    }

  private:
    ShellView* frame_;
    layout::Pane pane_;
    std::function<void(layout::Message)> send_;
};

// Rust `rule::horizontal(1)` / `rule::vertical(1)`: dividers and the palette's border inset are one pixel.
constexpr int RULE_WIDTH = 1;

// A 1px horizontal divider (`rule::horizontal(1).style(style::rule)`).
QWidget* hrule(std::string_view name) {
    auto* r = new QFrame;
    static int serial = 0;
    r->setObjectName(QStringLiteral("hrule-%1").arg(++serial));
    r->setAccessibleName(qs(name));
    r->setFixedHeight(RULE_WIDTH);
    r->setStyleSheet(QStringLiteral("#%1 { background: %2; border: none; }")
                         .arg(r->objectName(), qs(kit::qt::css(kit::theme::tokens()->color(kit::theme::ColorRole::Line)))));
    return r;
}

void clear(QLayout* l) {
    while (auto* item = l->takeAt(0)) {
        if (auto* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }
}

} // namespace

std::optional<palette::KeyPress> to_key_press(const QKeyEvent& event) {
    using palette::Modifiers;
    using palette::Named;
    palette::KeyPress press;
    const auto m = event.modifiers();
#if defined(__APPLE__)
    if (m & Qt::ControlModifier) press.modifiers = press.modifiers | Modifiers::logo();
    if (m & Qt::MetaModifier) press.modifiers = press.modifiers | Modifiers::ctrl();
#else
    if (m & Qt::ControlModifier) press.modifiers = press.modifiers | Modifiers::ctrl();
    if (m & Qt::MetaModifier) press.modifiers = press.modifiers | Modifiers::logo();
#endif
    if (m & Qt::AltModifier) press.modifiers = press.modifiers | Modifiers::alt();
    if (m & Qt::ShiftModifier) press.modifiers = press.modifiers | Modifiers::shift();
    press.repeat = event.isAutoRepeat();
    const int key = event.key();
    static const std::pair<int, Named> named[] = {
        {Qt::Key_Escape, Named::Escape}, {Qt::Key_Return, Named::Enter}, {Qt::Key_Enter, Named::Enter}, {Qt::Key_Tab, Named::Tab},
        {Qt::Key_Backtab, Named::Tab}, {Qt::Key_Space, Named::Space}, {Qt::Key_Backspace, Named::Backspace},
        {Qt::Key_Delete, Named::Delete}, {Qt::Key_Up, Named::ArrowUp}, {Qt::Key_Down, Named::ArrowDown}, {Qt::Key_Left, Named::ArrowLeft},
        {Qt::Key_Right, Named::ArrowRight}, {Qt::Key_PageUp, Named::PageUp}, {Qt::Key_PageDown, Named::PageDown},
        {Qt::Key_Home, Named::Home}, {Qt::Key_End, Named::End}, {Qt::Key_Insert, Named::Insert}, {Qt::Key_Shift, Named::Shift},
        {Qt::Key_Control, Named::Control}, {Qt::Key_Alt, Named::Alt}, {Qt::Key_AltGr, Named::AltGraph}, {Qt::Key_Super_L, Named::Super},
        {Qt::Key_Super_R, Named::Super}, {Qt::Key_Meta, Named::Meta}, {Qt::Key_Hyper_L, Named::Hyper}, {Qt::Key_Hyper_R, Named::Hyper},
    };
    for (const auto& [k, n] : named) {
        if (k == key) {
            press.key = n;
            return press;
        }
    }
    if (key >= Qt::Key_F1 && key <= Qt::Key_F12) {
        press.key = static_cast<Named>(static_cast<int>(Named::F1) + (key - Qt::Key_F1));
        return press;
    }
    if (key > 0x20 && key < 0x7F) {
        // Qt reports letters uppercase; the chord lowercases them.
        const auto c = static_cast<char>(key);
        press.key = std::string(1, c);
        press.latin = static_cast<char32_t>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
        return press;
    }
    if (key >= 0x7F && key < 0x01000000) {
        const auto c = static_cast<char32_t>(key);
        press.key = QString::fromUcs4(&c, 1).toUtf8().toStdString();
        return press;
    }
    if (const auto text = event.text(); !text.isEmpty() && text.at(0).isPrint()) {
        press.key = text.toUtf8().toStdString();
        return press;
    }
    return std::nullopt;
}

// ---- ShellView -----------------------------------------------------------------------------

ShellView::ShellView(QWidget* parent) : QWidget(parent) {
    setAccessibleName(QStringLiteral("shell"));
    frame_ = row(this);
    search_ = new QLineEdit;
    search_->setObjectName(qs(sidebar::SEARCH_ID));
    search_->setAccessibleName(QStringLiteral("Search"));
    search_->setPlaceholderText(QStringLiteral("Search"));
    search_->addAction(kit::qicon(Icon::Search, TextRole::Caption, Tone::Faint), QLineEdit::LeadingPosition);
    search_->setFont(kit::qt::font(TextRole::Body));
    // Rust: `text_input(…).padding(row_pad())`.
    search_->setStyleSheet(QString::fromStdString(
        "QLineEdit { " + kit::qt::line_edit_padding(static_cast<float>(row_pad_y()), static_cast<float>(row_pad_x())) + "}"));
    connect(search_, &QLineEdit::textEdited, this, [this](const QString& t) { send_sidebar(sidebar::msg::Search{t.toStdString()}); });
}

// The previous widget is hidden at once; `deleteLater` only runs on the next event loop turn.
void ShellView::set_center(QWidget* center) {
    if (center_ && center_ != center) {
        center_->hide();
        center_->deleteLater();
    }
    center_ = center;
}

void ShellView::set_panel_body(QWidget* body) {
    if (panel_body_ && panel_body_ != body) {
        panel_body_->hide();
        panel_body_->deleteLater();
    }
    panel_body_ = body;
}

void ShellView::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    send(layout::msg::FrameSized{{static_cast<float>(width()), static_cast<float>(height())}});
}

// The two edges live as long as the view: a drag's press sends `DragStart`, which re-renders the
// frame, and a rebuilt edge would lose the mouse grab after the first event.
QWidget* ShellView::edge(layout::Pane pane) {
    auto& e = pane == layout::Pane::Sidebar ? sidebar_edge_ : panel_edge_;
    if (!e) e = new Edge(this, pane, [this](layout::Message m) { send(std::move(m)); });
    return e;
}

void ShellView::render(const layout::State& state) {
    // The persistent pieces survive the rebuild. Unparenting hides them, and hiding the focused
    // widget's ancestor makes Qt pass focus on as if Tab was pressed: a line edit deselects and the
    // transcript drops its selection. Focus waits on the frame itself (never unparented) as for a
    // popup, which both keep their selection across, and goes back once the pieces are placed.
    QPointer<QWidget> focused = QApplication::focusWidget();
    const auto inside = [&](QWidget* piece) { return piece && focused && (piece == focused || piece->isAncestorOf(focused)); };
    const bool keep_focus = inside(search_) || inside(center_) || inside(panel_body_);
    if (keep_focus) setFocus(Qt::PopupFocusReason);
    search_->setParent(nullptr);
    if (center_) center_->setParent(nullptr);
    if (panel_body_) panel_body_->setParent(nullptr);
    // Taken out without hiding: hiding would end a drag in progress.
    for (QWidget* e : {sidebar_edge_, panel_edge_})
        if (e) frame_->removeWidget(e);
    clear(frame_);

    const auto full = state.full();
    const auto show = [&](layout::Pane p) { return !full || full == p; };
    if (show(layout::Pane::Sidebar)) {
        auto* sb = build_sidebar(state);
        if (full == layout::Pane::Sidebar) sb->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        else sb->setFixedWidth(px(state.sidebar_width()));
        frame_->addWidget(sb);
    }
    if (!full) frame_->addWidget(edge(layout::Pane::Sidebar));
    if (show(layout::Pane::Center)) {
        auto* center = new QWidget;
        center->setAccessibleName(QStringLiteral("center"));
        // The centre gives way down to Rust's MIN_CENTER_WIDTH, which `max_panel_width` leaves it;
        // its content's own minimum (the composer, the topbar) would push the panel off the window.
        center->setMinimumWidth(px(layout::MIN_CENTER_WIDTH));
        auto* col = column(center);
        if (state.project_tabs()) {
            col->addWidget(build_project_tabs(state));
            col->addWidget(hrule("project tabs rule"));
        }
        col->addWidget(build_topbar(state));
        center_slot_ = surface(Surface::Ground, "center slot");
        auto* slot = column(center_slot_);
        if (center_) slot->addWidget(center_);
        col->addWidget(center_slot_, 1);
        frame_->addWidget(center, 1);
    }
    if (state.panel_open() && show(layout::Pane::Panel)) {
        if (!full) frame_->addWidget(edge(layout::Pane::Panel));
        auto* panel = build_panel(state);
        if (full == layout::Pane::Panel) frame_->addWidget(panel, 1);
        else {
            panel->setFixedWidth(px(std::min(state.shown_panel_width(), 1.0e6F)));
            frame_->addWidget(panel);
        }
    }
    // An edge the frame no longer shows (a pane in full view, the panel closed) is hidden.
    for (QWidget* e : {sidebar_edge_, panel_edge_})
        if (e && frame_->indexOf(e) < 0) e->hide();
    // Show the new frame now rather than on the next event-loop turn, so focus goes straight back
    // and no keystroke lands on the bare window in between.
    if (isVisible())
        for (int i = 0; i < frame_->count(); ++i)
            if (auto* w = frame_->itemAt(i)->widget()) w->show();
    QPointer<QWidget> target = focus_search_ ? QPointer<QWidget>(search_) : keep_focus ? focused : QPointer<QWidget>();
    if (target && target->isVisible()) {
        target->setFocus(focus_search_ ? Qt::OtherFocusReason : Qt::PopupFocusReason);
        focus_search_ = false;
    } else if (keep_focus && hasFocus()) {
        // The focused piece is no longer shown (a pane went full or closed): no widget keeps focus.
        clearFocus();
    }
}

void ShellView::apply(const Task& task) {
    for (const auto& o : task.ops) {
        if (const auto* s = std::get_if<op::SnapTo>(&o); s && s->id == layout::PANEL_TABS_ID && s->x) {
            // Applied now if the bar has a range, else once the next build lays the tabs out.
            panel_tabs_snap_ = s->x;
            if (panel_tabs_bar_ && panel_tabs_bar_->maximum() > 0) emit panel_tabs_bar_->rangeChanged(0, panel_tabs_bar_->maximum());
            continue;
        }
        const auto* f = std::get_if<op::Focus>(&o);
        if (!f || f->id != sidebar::SEARCH_ID) continue;
        // Not placed yet (the frame is hidden): the next render focuses it.
        if (search_->isVisible()) search_->setFocus();
        else focus_search_ = true;
    }
}

QWidget* ShellView::build_sidebar(const layout::State& frame) {
    const auto& s = frame.sidebar();
    auto* root = surface(Surface::Side, "sidebar");
    auto* col = column(root, spx(SpaceRole::Xs));
    col->setContentsMargins(spx(SpaceRole::S), spx(SpaceRole::S), spx(SpaceRole::S), spx(SpaceRole::S));

    // Machine switcher: status dot, bold name over a muted sub line, chevron.
    {
        const auto m = s.describe(s.filter());
        auto* l = line();
        l->addWidget(new Dot(m.online));
        auto* names = new QVBoxLayout;
        names->setSpacing(0);
        auto* name = kw::label(m.name, TextRole::Body, Tone::Normal);
        auto f = name->font();
        f.setBold(true);
        name->setFont(f);
        // iced lays each line out 1.3 × its size tall; Qt's font metrics run taller and pushed the sidebar down.
        constexpr float ICED_LINE_HEIGHT = 1.3F;
        name->setFixedHeight(px(kit::theme::text_size(TextRole::Body) * ICED_LINE_HEIGHT));
        names->addWidget(name);
        auto* sub = kw::label(m.sub, TextRole::Caption, Tone::Muted);
        sub->setFixedHeight(px(kit::theme::text_size(TextRole::Caption) * ICED_LINE_HEIGHT));
        names->addWidget(sub);
        l->addLayout(names, 1);
        l->addWidget(icon_label(s.machines_open() ? Icon::ChevronUp : Icon::ChevronDown, TextRole::Body, Tone::Muted));
        col->addWidget(row_button(l, s.machines_open(), [this] { send_sidebar(sidebar::msg::ToggleMachines{}); }, m.name));
    }
    // New session: an accent pill with a plus, the label, the shortcut.
    {
        auto* plus = new QLabel;
        plus->setObjectName(QStringLiteral("new-session-plus"));
        plus->setAccessibleName(QStringLiteral("plus"));
        plus->setPixmap(kit::tinted(Icon::Plus, TextRole::Label, Tone::Normal));
        plus->setAlignment(Qt::AlignCenter);
        const int xl = spx(SpaceRole::Xl);
        plus->setFixedSize(xl, xl);
        const auto t = kit::theme::tokens();
        const int radius = std::min(px(t->radius(kit::theme::RadiusRole::Pill)), xl / 2);
        plus->setStyleSheet(QStringLiteral("#new-session-plus { background: %1; border-radius: %2px; }")
                                .arg(qs(kit::qt::css(t->color(kit::theme::ColorRole::Accent))))
                                .arg(radius));
        auto* l = line();
        l->addWidget(plus);
        l->addWidget(kw::label("New session", TextRole::Body, Tone::Normal), 1);
        l->addWidget(kw::label("Ctrl N", TextRole::Caption, Tone::Faint));
        col->addWidget(row_button(l, false, [this] { send_sidebar(sidebar::msg::Emit{is::NewSession{}}); }, "New session"));
    }
    if (search_->text().toStdString() != s.query()) search_->setText(qs(s.query()));
    col->addWidget(search_);

    auto* lists = new QWidget;
    lists->setAccessibleName(QStringLiteral("sidebar lists"));
    auto* l = column(lists, spx(SpaceRole::Xs) / 2);
    if (s.machines_open()) {
        auto* menu = surface(Surface::Popup, "machines");
        auto* ml = column(menu, spx(SpaceRole::Xs) / 2);
        ml->setContentsMargins(spx(SpaceRole::Xs), spx(SpaceRole::Xs), spx(SpaceRole::Xs), spx(SpaceRole::Xs));
        std::vector<sidebar::NodeFilter> filters{sidebar::NodeFilter{}};
        for (const auto& n : s.nodes().list()) filters.push_back(sidebar::NodeFilter{n.key});
        for (const auto& f : filters) {
            const auto d = s.describe(f);
            const auto [count, waiting] = s.tally(f);
            auto* rl = line();
            rl->addWidget(new Dot(d.online));
            auto* names = new QVBoxLayout;
            names->setSpacing(0);
            names->addWidget(kw::label(d.name, TextRole::Body, Tone::Normal));
            names->addWidget(kw::label(d.sub, TextRole::Caption, Tone::Faint));
            rl->addLayout(names, 1);
            rl->addWidget(waiting > 0 ? kw::label(std::format("{} need you", waiting), TextRole::Caption, Tone::Warn)
                                      : kw::label(std::format("{} sessions", count), TextRole::Caption, Tone::Faint));
            ml->addWidget(row_button(rl, f == s.filter(), [this, f] { send_sidebar(sidebar::msg::PickMachine{f}); }, d.name));
        }
        auto* peers = kw::text_button("Manage peers", kit::ButtonKind::ghost(), [this] { send_sidebar(sidebar::msg::OpenPeers{}); });
        peers->setFont(kit::qt::font(TextRole::Label));
        ml->addWidget(peers, 0, Qt::AlignLeft);
        l->addWidget(menu);
    }
    // "Projects" where the other headers sit, with the `+` beside it, lined up with the row actions below.
    {
        auto* w = new QWidget;
        w->setAccessibleName(QStringLiteral("Projects"));
        auto* hl = row(w);
        hl->setContentsMargins(row_pad_x(), spx(SpaceRole::M), spx(SpaceRole::Xs), 0);
        hl->addWidget(kw::label("Projects", TextRole::Caption, Tone::Faint), 1);
        hl->addWidget(row_action(Icon::Plus, "New project", [this] { send_sidebar(sidebar::msg::Emit{is::NewProject{}}); }));
        l->addWidget(w);
    }
    const auto session_row = [&](const sidebar::SessionSummary& summary) -> QWidget* {
        const bool selected = !s.shown_project && s.active() == summary.id;
        const auto id = summary.id;
        auto* rl = line();
        rl->addWidget(clipped(summary.title, TextRole::Body, Tone::Normal), 1);
        if (summary.waiting) rl->addWidget(kw::label("Needs you", TextRole::Caption, Tone::Warn));
        else if (s.row_running(summary)) {
            auto* spin = icon_label(Icon::LoaderCircle, TextRole::Caption, Tone::Accent);
            spin->setToolTip(QStringLiteral("Running"));
            rl->addWidget(spin);
        }
        if (!s.filter().node) rl->addWidget(kw::label(s.nodes().name_of(summary.node), TextRole::Caption, Tone::Faint));
        auto* body = row_button(rl, selected, [this, id] { send_sidebar(sidebar::msg::OpenSession{id}); }, summary.title);
        auto* hover = new HoverRow(body,
                                   {row_action(Icon::Folder, "Move to project", [this, id] { send_sidebar(sidebar::msg::ToggleMoveMenu{id}); }),
                                    row_action(Icon::Pin, summary.pinned ? "Unpin" : "Pin", [this, id] { send_sidebar(sidebar::msg::TogglePin{id}); }),
                                    row_action(Icon::X, "Delete", [this, id] { send_sidebar(sidebar::msg::Emit{is::DeleteSession{id}}); })},
                                   selected, summary.title);
        if (s.move_menu() != summary.id) return hover;
        auto* both = new QWidget;
        both->setAccessibleName(qs(summary.title));
        auto* bl = column(both);
        bl->addWidget(hover);
        auto* menu = new QWidget;
        menu->setAccessibleName(QStringLiteral("move menu"));
        auto* mc = column(menu, px(kit::theme::sp(SpaceRole::Xs) / 4.0F));
        const auto choice = [&](std::string_view name, std::optional<std::string> project) {
            const bool current = summary.project == project;
            auto* cl = line();
            cl->addWidget(kw::label(name, TextRole::Label, Tone::Normal), 1);
            if (current) cl->addWidget(icon_label(Icon::Check, TextRole::Caption, Tone::Muted));
            mc->addWidget(row_button(cl, current, [this, id, project] { send_sidebar(sidebar::msg::MoveTo{id, project}); }, name));
        };
        choice("No project", std::nullopt);
        for (const auto& p : s.all_projects()) choice(p, p);
        bl->addWidget(indent(menu, spx(SpaceRole::Xs)));
        return both;
    };
    const auto projects = s.projects();
    if (projects.empty()) l->addWidget(hint(s.all_projects().empty() ? "No projects yet" : "No match"));
    const auto highlighted = s.highlighted_project();
    for (const auto project : projects) {
        const std::string p(project);
        const bool on = highlighted == project;
        auto* rl = line();
        rl->addWidget(icon_label(Icon::Folder, TextRole::Body, Tone::Muted));
        rl->addWidget(clipped(project, TextRole::Body, Tone::Normal), 1);
        if (s.pinned_projects().contains(project)) rl->addWidget(icon_label(Icon::Pin, TextRole::Caption, Tone::Muted));
        auto* body = row_button(rl, on, [this, p] { send(layout::open_project(p)); }, project);
        l->addWidget(new HoverRow(body,
                                  {row_action(Icon::Plus, "New session here", [this, p] { send_sidebar(sidebar::msg::Emit{is::NewSessionIn{p}}); }),
                                   row_action(Icon::Pin, s.pinned_projects().contains(project) ? "Unpin" : "Pin",
                                              [this, p] { send_sidebar(sidebar::msg::ToggleProjectPin{p}); }),
                                   row_action(Icon::X, "Delete project", [this, p] { send_sidebar(sidebar::msg::Emit{is::DeleteProject{p}}); })},
                                  on, project));
        if (!on) continue;
        const auto [shown, more] = s.project_sessions(project);
        if (shown.empty()) l->addWidget(indent(hint("No sessions yet")));
        for (const auto* session : shown) l->addWidget(indent(session_row(*session)));
        if (more > 0) {
            auto* al = line();
            const auto text = std::format("All {} sessions", shown.size() + more);
            al->addWidget(kw::label(text, TextRole::Label, Tone::Muted), 1);
            l->addWidget(indent(row_button(al, false, [this, p] { send(layout::open_project(p)); }, text)));
        }
    }
    const auto pinned = s.pinned();
    if (!pinned.empty()) {
        l->addWidget(header("Pinned"));
        for (const auto* session : pinned) l->addWidget(session_row(*session));
    }
    l->addWidget(header("Recents"));
    const auto recents = s.recents();
    if (recents.empty()) l->addWidget(hint(s.query().empty() ? "No sessions on this machine" : "No match"));
    const auto limit = s.recents_limit();
    for (std::size_t i = 0; i < recents.size() && i < limit; ++i) l->addWidget(session_row(*recents[i]));
    if (recents.size() > limit) {
        const auto hidden = std::min(recents.size() - limit, sidebar::RECENTS_PAGE);
        auto* ml = line();
        const auto text = std::format("Show {} more", hidden);
        ml->addWidget(kw::label(text, TextRole::Label, Tone::Muted), 1);
        l->addWidget(row_button(ml, false, [this] { send_sidebar(sidebar::msg::ShowMoreRecents{}); }, text));
    }
    l->addStretch(1);
    auto* scroll = new QScrollArea;
    scroll->setAccessibleName(QStringLiteral("sidebar scroll"));
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->viewport()->setAutoFillBackground(false);
    scroll->setWidgetResizable(true);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setWidget(lists);
    // `setWidget` turns the fill on; the sidebar's own surface shows through.
    lists->setAutoFillBackground(false);
    col->addWidget(scroll, 1);

    // Footer: a rule, then updates, usage (meter and label trailing), configs, settings.
    col->addWidget(hrule("footer rule"));
    auto* items = new QWidget;
    items->setAccessibleName(QStringLiteral("sidebar footer"));
    auto* fl = column(items, spx(SpaceRole::Xs) / 2);
    const auto footer_item = [&](Icon glyph, std::string_view text, QWidget* trailing, sidebar::Message on) {
        auto* il = line();
        il->addWidget(icon_label(glyph, TextRole::Body, Tone::Muted));
        il->addWidget(kw::label(text, TextRole::Body, Tone::Normal), 1);
        if (trailing) il->addWidget(trailing);
        fl->addWidget(row_button(il, false, [this, on] { send_sidebar(on); }, text));
    };
    if (s.updates() > 0)
        footer_item(Icon::ArrowUp, "Updates", kw::label(std::to_string(s.updates()), TextRole::Caption, Tone::Warn), sidebar::msg::Emit{is::OpenUpdates{}});
    QWidget* usage = nullptr;
    if (const auto& u = s.usage()) {
        const float f = std::clamp(u->fraction, 0.0F, 1.0F);
        usage = new QWidget;
        usage->setAccessibleName(QStringLiteral("usage meter"));
        auto* ul = row(usage, spx(SpaceRole::S));
        auto* bar = kw::meter(f);
        bar->setFixedWidth(spx(SpaceRole::Xl) * 2);
        ul->addWidget(bar, 0, Qt::AlignVCenter);
        ul->addWidget(kw::label(std::format("{} {:.0f}%", u->label, f * 100.0F), TextRole::Caption, Tone::Faint));
    }
    footer_item(Icon::Gauge, "Usage", usage, sidebar::msg::Emit{is::OpenUsage{}});
    footer_item(Icon::SlidersHorizontal, "Configs", nullptr, sidebar::msg::Emit{is::OpenConfigs{}});
    footer_item(Icon::Settings, "Settings", nullptr, sidebar::msg::Emit{is::OpenSettings{}});
    col->addWidget(items);
    return root;
}

QWidget* ShellView::build_topbar(const layout::State& frame) {
    auto* bar = surface(Surface::Ground, "top bar");
    bar->setFixedHeight(px(topbar::HEIGHT));
    auto* l = row(bar, spx(SpaceRole::S));
    l->setContentsMargins(spx(SpaceRole::M), 0, spx(SpaceRole::M), 0);
    const auto chevron = [] { return icon_label(Icon::ChevronRight, TextRole::Label, Tone::Muted); };
    const auto bold = [](std::string_view s) {
        auto* t = kw::label(s, TextRole::Body, Tone::Normal);
        auto f = t->font();
        f.setBold(true);
        t->setFont(f);
        return t;
    };
    const auto crumb = frame.breadcrumb();
    if (const auto& project = frame.sidebar().shown_project) {
        l->addWidget(kw::label("Projects", TextRole::Body, Tone::Muted));
        l->addWidget(chevron());
        l->addWidget(bold(*project));
    } else if (!crumb) {
        l->addWidget(kw::label("New session", TextRole::Body, Tone::Muted));
    } else {
        const auto& [session, node] = *crumb;
        if (session->project) {
            const auto place = node.local ? *session->project : std::format("{} on {}", *session->project, node.name);
            const auto p = *session->project;
            l->addWidget(kw::text_button(place, kit::ButtonKind::ghost(), [this, p] { send(layout::open_project(p)); }));
            l->addWidget(chevron());
        } else if (!node.local) {
            l->addWidget(kw::label(std::format("on {}", node.name), TextRole::Body, Tone::Muted));
            l->addWidget(chevron());
        }
        l->addWidget(bold(session->title));
        if (session->waiting) l->addWidget(kw::label("· Needs you", TextRole::Label, Tone::Warn));
    }
    l->addStretch(1);
    if (const auto& status = frame.session_status()) l->addWidget(kw::label(*status, TextRole::Caption, Tone::Faint));
    l->addWidget(kw::icon_button(Icon::PanelRight, frame.panel_open() ? "Hide panel" : "Show panel", [this] { send(layout::msg::TogglePanel{}); }));
    const bool full = frame.full() == layout::Pane::Center;
    l->addWidget(kw::icon_button(full ? Icon::Minimize : Icon::Maximize, full ? "Exit full screen" : "Full screen chat",
                                 [this] { send(layout::msg::ToggleFull{layout::Pane::Center}); }));
    return bar;
}

QWidget* ShellView::build_project_tabs(const layout::State& frame) {
    auto* strip = surface(Surface::Side, "project tabs");
    strip->setFixedHeight(px(layout::PROJECT_TABS_HEIGHT));
    auto* l = row(strip);
    l->setContentsMargins(spx(SpaceRole::S), 0, spx(SpaceRole::S), 0);
    const auto& active = frame.sidebar().active_project;
    std::vector<kw::Tab> tabs;
    for (const auto& p : frame.open_projects()) {
        auto* close = kw::icon_button(Icon::X, "Close tab", [this, p] { send(layout::msg::Emit{in::CloseProjectTab{p}}); });
        tabs.push_back(kw::Tab{p, std::nullopt, active == p, [this, p] { send(layout::open_project(p)); }, close});
    }
    auto* scroller = kw::scrolling_strip(kw::tab_strip(tabs), &project_tabs_offset_);
    scroller->setObjectName(qs(layout::PROJECT_TABS_ID));
    l->addWidget(scroller, 1, Qt::AlignVCenter);
    return strip;
}

QWidget* ShellView::build_panel(const layout::State& frame) {
    auto* panel = surface(Surface::Side, "panel");
    auto* col = column(panel);
    auto* bar = new QWidget;
    bar->setAccessibleName(QStringLiteral("panel tabs"));
    bar->setFixedHeight(px(topbar::HEIGHT));
    auto* bl = row(bar, spx(SpaceRole::Xs));
    bl->setContentsMargins(spx(SpaceRole::S), 0, spx(SpaceRole::S), 0);
    const auto active = frame.active_tab();
    std::vector<kw::Tab> tabs;
    for (const auto& t : frame.tabs()) {
        QWidget* trailing = frame.is_detached(t.id) ? icon_label(Icon::ExternalLink, TextRole::Caption, Tone::Muted) : nullptr;
        const auto id = t.id;
        tabs.push_back(kw::Tab{t.title, t.icon, active == t.id, [this, id] { send(layout::msg::SelectTab{id}); }, trailing});
    }
    auto* scroller = static_cast<QScrollArea*>(kw::scrolling_strip(kw::tab_strip(tabs), &panel_tabs_offset_));
    scroller->setObjectName(qs(layout::PANEL_TABS_ID));
    panel_tabs_bar_ = scroller->horizontalScrollBar();
    connect(panel_tabs_bar_, &QScrollBar::rangeChanged, this, [this](int, int max) {
        if (!panel_tabs_snap_ || max <= 0) return;
        panel_tabs_offset_ = static_cast<int>(std::lround(*panel_tabs_snap_ * static_cast<float>(max)));
        panel_tabs_snap_.reset();
        panel_tabs_bar_->setValue(panel_tabs_offset_);
    });
    bl->addWidget(scroller, 1);
    if (active && !frame.is_detached(*active)) {
        const std::string id(*active);
        auto* detach = kw::icon_button(Icon::ExternalLink, "Open in a window", [this, id] { send(layout::msg::Emit{in::DetachTab{id}}); });
        detach->setObjectName(qs(layout::PANEL_DETACH_ID));
        bl->addWidget(detach);
    }
    const bool is_full = frame.full() == layout::Pane::Panel;
    bl->addWidget(kw::icon_button(is_full ? Icon::Minimize : Icon::Maximize, is_full ? "Restore panel" : "Fill window",
                                  [this] { send(layout::msg::ToggleFull{layout::Pane::Panel}); }));
    col->addWidget(bar);
    col->addWidget(hrule("panel tabs rule"));

    panel_slot_ = new QWidget;
    panel_slot_->setAccessibleName(QStringLiteral("panel body"));
    auto* body = column(panel_slot_, spx(SpaceRole::M));
    if (active && frame.is_detached(*active)) {
        const std::string id(*active);
        const auto it = std::ranges::find(frame.tabs(), *active, &layout::PanelTab::id);
        const std::string title = it != frame.tabs().end() ? it->title : id;
        body->addStretch(1);
        body->addWidget(icon_label(Icon::ExternalLink, TextRole::Title, Tone::Muted), 0, Qt::AlignHCenter);
        body->addWidget(kw::label(title + " is in its own window", TextRole::Body, Tone::Normal), 0, Qt::AlignHCenter);
        auto* actions = new QWidget;
        actions->setAccessibleName(QStringLiteral("detached actions"));
        auto* al = row(actions, spx(SpaceRole::S));
        al->addWidget(kw::text_button("Show window", kit::ButtonKind::secondary(), [this, id] { send(layout::msg::Emit{in::ShowDetached{id}}); }));
        al->addWidget(kw::text_button("Reattach here", kit::ButtonKind::primary(), [this, id] { send(layout::msg::Emit{in::ReattachTab{id}}); }));
        body->addWidget(actions, 0, Qt::AlignHCenter);
        body->addStretch(1);
    } else if (active && panel_body_) {
        body->addWidget(panel_body_, 1);
    } else if (!active) {
        body->addWidget(kw::label("Nothing to show", TextRole::Body, Tone::Muted), 0, Qt::AlignHCenter | Qt::AlignTop);
        body->addStretch(1);
    }
    col->addWidget(panel_slot_, 1);
    return panel;
}

// ---- PaletteView ---------------------------------------------------------------------------

PaletteView::PaletteView(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("palette"));
    setAccessibleName(QStringLiteral("Command palette"));
    setAttribute(Qt::WA_StyledBackground);
    kit::qt::style_container(*this, Surface::Popup);
    setFixedWidth(px(kit::theme::width(kit::theme::LayoutRole::PopupWidth)));
    // Inset past the 1px border so children never paint over it.
    auto* col = column(this);
    col->setContentsMargins(RULE_WIDTH, RULE_WIDTH, RULE_WIDTH, RULE_WIDTH);
    auto* search = new QWidget;
    search->setAccessibleName(QStringLiteral("palette search"));
    auto* sl = row(search, spx(SpaceRole::S));
    sl->setContentsMargins(spx(SpaceRole::M), 0, spx(SpaceRole::M), 0);
    sl->addWidget(icon_label(Icon::Search, TextRole::Body, Tone::Muted));
    input_ = new QLineEdit;
    input_->setObjectName(qs(palette::INPUT_ID));
    input_->setAccessibleName(QStringLiteral("Type a command"));
    input_->setFrame(false);
    input_->setFont(kit::qt::font(TextRole::Body));
    // Rust: a borderless `text_input(…).padding(pad_y(S))`.
    input_->setStyleSheet(QString::fromStdString("QLineEdit { background: transparent; border: none; " +
                                                 kit::qt::line_edit_padding(kit::theme::sp(SpaceRole::S), 0, 0) + "}"));
    input_->installEventFilter(this);
    connect(input_, &QLineEdit::textEdited, this, [this](const QString& t) { emit message(palette::msg::QueryChanged{t.toStdString()}); });
    sl->addWidget(input_, 1);
    col->addWidget(search);
    col->addWidget(hrule("palette rule"));
    scroll_ = new QScrollArea;
    scroll_->setObjectName(qs(palette::LIST_ID));
    scroll_->setAccessibleName(QStringLiteral("palette results"));
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setWidgetResizable(true);
    list_ = new QWidget;
    list_->setAccessibleName(QStringLiteral("palette rows"));
    rows_ = column(list_);
    rows_->setContentsMargins(spx(SpaceRole::Xs), 0, spx(SpaceRole::Xs), spx(SpaceRole::Xs));
    scroll_->setWidget(list_);
    scroll_->viewport()->setAutoFillBackground(false);
    list_->setAutoFillBackground(false);
    connect(scroll_->verticalScrollBar(), &QScrollBar::valueChanged, this,
            [this](int v) { emit message(palette::msg::Scrolled{static_cast<float>(v)}); });
    col->addWidget(scroll_);
    col->addStretch(1);
}

bool PaletteView::eventFilter(QObject* watched, QEvent* event) {
    if (watched == input_ && event->type() == QEvent::KeyPress) {
        switch (static_cast<QKeyEvent*>(event)->key()) {
        case Qt::Key_Up: emit message(palette::msg::SelectPrevious{}); return true;
        case Qt::Key_Down: emit message(palette::msg::SelectNext{}); return true;
        case Qt::Key_Return:
        case Qt::Key_Enter: emit message(palette::msg::Submit{}); return true;
        case Qt::Key_Escape: emit message(palette::msg::Close{}); return true;
        default: break;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void PaletteView::render(const palette::State& state) {
    setVisible(state.is_open());
    input_->setPlaceholderText(state.shortcuts_only() ? QStringLiteral("Search keyboard shortcuts") : QStringLiteral("Type a command"));
    if (input_->text().toStdString() != state.query()) input_->setText(qs(state.query()));
    clear(rows_);
    if (state.rows().empty()) {
        rows_->addWidget(kw::label("No matching commands", TextRole::Body, Tone::Muted));
        scroll_->setFixedHeight(px(palette::ROW_HEIGHT));
        return;
    }
    const auto& rows = state.rows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& r = rows[i];
        const auto& c = state.command_of(r);
        if (r.starts_section) {
            auto* head = kw::label(c.section, TextRole::Caption, Tone::Muted);
            head->setFixedHeight(px(palette::HEADER_HEIGHT));
            head->setAlignment(Qt::AlignBottom | Qt::AlignLeft);
            head->setContentsMargins(spx(SpaceRole::M) - spx(SpaceRole::Xs), 0, 0, spx(SpaceRole::S));
            rows_->addWidget(head);
        }
        // Matched runs in bold.
        QString html;
        for (const auto& run : r.runs) {
            const auto piece = qs(std::string_view(c.title).substr(run.begin, run.end - run.begin)).toHtmlEscaped();
            html += run.matched ? QStringLiteral("<b>%1</b>").arg(piece) : piece;
        }
        QWidget* w = nullptr;
        QHBoxLayout* content = nullptr;
        if (c.enabled) {
            auto* button = new kit::LayoutButton;
            button->setAccessibleName(qs(c.title));
            button->setObjectName(QStringLiteral("palette row"));
            kit::qt::style_button(*button, kit::ButtonKind::row(state.selected() == i));
            connect(button, &QPushButton::clicked, this, [this, i] { emit message(palette::msg::Activate{i}); });
            content = row(button, spx(SpaceRole::M));
            content->setContentsMargins(spx(SpaceRole::S), 0, spx(SpaceRole::S), 0);
            w = button;
        } else {
            // A row that can't run is static text, so it never reads as a broken control.
            w = new QWidget;
            w->setAccessibleName(qs(c.title));
            content = row(w, spx(SpaceRole::M));
            content->setContentsMargins(spx(SpaceRole::S), 0, spx(SpaceRole::S), 0);
        }
        auto* title = kw::label(c.title, TextRole::Body, c.enabled ? Tone::Normal : Tone::Muted);
        title->setTextFormat(Qt::RichText);
        title->setText(html);
        content->addWidget(title, 1);
        if (r.hint) content->addWidget(kw::label(*r.hint, TextRole::Caption, Tone::Muted));
        w->setFixedHeight(px(palette::ROW_HEIGHT));
        rows_->addWidget(w);
    }
    rows_->addStretch(1);
    scroll_->setFixedHeight(px(state.list_height()));
}

void PaletteView::apply(const Task& task) {
    for (const auto& o : task.ops) {
        if (const auto* f = std::get_if<op::Focus>(&o); f && f->id == palette::INPUT_ID) input_->setFocus();
        if (const auto* s = std::get_if<op::ScrollTo>(&o); s && s->id == palette::LIST_ID && s->y) {
            const QSignalBlocker block(scroll_->verticalScrollBar());
            scroll_->verticalScrollBar()->setValue(px(*s->y));
        }
    }
}

} // namespace loa::ui::shell
