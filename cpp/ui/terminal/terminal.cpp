#include "terminal/terminal.hpp"

#include <cmath>

#include <QClipboard>
#include <QFontDatabase>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QPointer>
#include <QStackedWidget>
#include <QTimer>
#include <QVBoxLayout>

#include "kit/widgets.hpp"
#include "loa/remote/remote.hpp"

namespace loa::ui {
namespace {

using term::Key;

constexpr auto MULTI_CLICK = std::chrono::milliseconds(400);
constexpr auto READ_WAIT = std::chrono::milliseconds(100);

std::optional<Key> named(int key) {
    switch (key) {
    case Qt::Key_Return:
    case Qt::Key_Enter: return Key::Enter;
    case Qt::Key_Backspace: return Key::Backspace;
    case Qt::Key_Tab:
    case Qt::Key_Backtab: return Key::Tab;
    case Qt::Key_Escape: return Key::Escape;
    case Qt::Key_Space: return Key::Space;
    case Qt::Key_Up: return Key::Up;
    case Qt::Key_Down: return Key::Down;
    case Qt::Key_Right: return Key::Right;
    case Qt::Key_Left: return Key::Left;
    case Qt::Key_Home: return Key::Home;
    case Qt::Key_End: return Key::End;
    case Qt::Key_Insert: return Key::Insert;
    case Qt::Key_Delete: return Key::Delete;
    case Qt::Key_PageUp: return Key::PageUp;
    case Qt::Key_PageDown: return Key::PageDown;
    default:
        if (key >= Qt::Key_F1 && key <= Qt::Key_F12) return Key(int(Key::F1) + (key - Qt::Key_F1));
        return std::nullopt;
    }
}

std::uint8_t mods_of(Qt::KeyboardModifiers q) {
    std::uint8_t m = 0;
    if (q & Qt::ShiftModifier) m |= term::SHIFT;
    if (q & Qt::AltModifier) m |= term::ALT;
#if defined(__APPLE__)
    // Qt reports Cmd as Control and Control as Meta on macOS.
    if (q & Qt::ControlModifier) m |= term::LOGO;
    if (q & Qt::MetaModifier) m |= term::CTRL;
#else
    if (q & Qt::ControlModifier) m |= term::CTRL;
    if (q & Qt::MetaModifier) m |= term::LOGO;
#endif
    return m;
}

QColor rgb(term::Rgb c) { return {c.r, c.g, c.b}; }

// The xterm 256-colour palette above the 16 themed ANSI colours.
QColor indexed(std::uint8_t i) {
    if (i < 16) return theme().term(i);
    const auto level = [](unsigned v) { return int(v == 0 ? 0 : 55 + v * 40); };
    if (i < 232) {
        const unsigned n = i - 16U;
        return {level(n / 36), level(n / 6 % 6), level(n % 6)};
    }
    const int g = 8 + (i - 232) * 10;
    return {g, g, g};
}

// A remote shell from the remote library; its calls block, so they run on the reader thread.
class RemotePty final : public term::Pty {
  public:
    explicit RemotePty(std::shared_ptr<remote::Shell> shell) : shell_(std::move(shell)) {}
    Result<term::Read> read(std::chrono::milliseconds wait) override {
        auto r = shell_->read_for(wait);
        // A finished shell reads as empty data, so check for the end before handing data on.
        if (r && !r->empty()) return term::Read{std::move(*r)};
        if (shell_->closed()) return term::Read{{}, true, shell_->exit_status()};
        return term::Read{};
    }
    Result<> write(std::string_view bytes) override { return shell_->write(bytes); }
    Result<> resize(term::Grid s) override { return shell_->resize(std::uint16_t(s.cols), std::uint16_t(s.rows)); }
    void hangup() override { (void)shell_->close(); }

  private:
    std::shared_ptr<remote::Shell> shell_;
};

} // namespace

Terminal::Terminal(QString title, Connect connect, QWidget* parent)
    : QWidget(parent), title_(title), default_title_(title), status_(QStringLiteral("Connecting to %1\u2026").arg(title)),
      emulator_(term::Grid{}) {
    setAccessibleName(QStringLiteral("terminal"));
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setCursor(Qt::IBeamCursor);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    font_ = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font_.setPixelSize(theme().size(Size::label));
    const QFontMetricsF fm(font_);
    cell_ = QSize(std::max(1, int(std::ceil(fm.horizontalAdvance(QLatin1Char('M'))))), std::max(1, int(std::ceil(fm.height()))));
    reader_ = std::jthread([this, connect = std::move(connect), grid = grid()](std::stop_token stop) mutable {
        read_loop(stop, std::move(connect), grid);
    });
}

Terminal::~Terminal() {
    reader_.request_stop();
    std::lock_guard lock(pty_mutex_);
    if (pty_) pty_->hangup();
}

void Terminal::read_loop(std::stop_token stop, Connect connect, term::Grid grid) {
    QPointer<Terminal> self(this);
    const auto post = [self](auto f) {
        QMetaObject::invokeMethod(qApp, [self, f = std::move(f)] {
            if (self) f(*self);
        }, Qt::QueuedConnection);
    };
    auto opened = connect(grid);
    // A failure reads in the body, with the cursor hidden; the tab only says it failed.
    const auto fail = [&](std::string e) {
        post([e = std::move(e)](Terminal& t) {
            t.status_ = QStringLiteral("failed");
            t.feed("\r\n" + e + "\r\n\x1b[?25l");
            Q_EMIT t.titleChanged();
        });
    };
    if (!opened) return fail(opened.error().msg);
    {
        std::lock_guard lock(pty_mutex_);
        pty_ = std::move(*opened);
    }
    post([](Terminal& t) {
        t.status_.clear();
        if (const auto g = t.grid(); g != term::Grid{}) t.pty_->resize(g);
        Q_EMIT t.titleChanged();
    });
    while (!stop.stop_requested()) {
        auto read = pty_->read(READ_WAIT);
        if (!read || read->closed) {
            if (read) post([](Terminal& t) {
                t.status_ = QStringLiteral("Exited");
                Q_EMIT t.exited();
            });
            else fail(read.error().msg);
            return;
        }
        if (!read->data.empty()) post([d = std::move(read->data)](Terminal& t) { t.feed(d); });
    }
}

void Terminal::feed(const std::string& bytes) {
    emulator_.advance(bytes);
    auto events = emulator_.take_events();
    if (!events.reply.empty()) send(events.reply);
    if (events.title) {
        if (!fixed_title_) title_ = events.title->empty() ? default_title_ : QString::fromStdString(*events.title);
        Q_EMIT titleChanged();
    }
    if (events.clipboard) QGuiApplication::clipboard()->setText(QString::fromStdString(*events.clipboard));
    if (events.primary && QGuiApplication::clipboard()->supportsSelection())
        QGuiApplication::clipboard()->setText(QString::fromStdString(*events.primary), QClipboard::Selection);
    update();
}

void Terminal::send(std::string_view bytes) {
    std::lock_guard lock(pty_mutex_);
    if (pty_) (void)pty_->write(bytes);
}

term::Grid Terminal::grid() const {
    return {std::max(2, width() / cell_.width()), std::max(1, height() / cell_.height())};
}

void Terminal::key(term::Key key, std::uint8_t mods, const QString& text) {
    const auto typed = text.toStdString();
    const auto action = term::key_action(key, mods, key == Key::Char ? typed : std::string(), typed, emulator_.mode());
    if (!action) return;
    switch (action->kind) {
    case term::KeyAction::Kind::Send:
        send(action->bytes);
        emulator_.scroll_to_bottom();
        break;
    case term::KeyAction::Kind::Copy:
        if (auto s = emulator_.selection_text()) QGuiApplication::clipboard()->setText(QString::fromStdString(*s));
        break;
    case term::KeyAction::Kind::Paste: paste(QGuiApplication::clipboard()->text()); break;
    case term::KeyAction::Kind::Scroll: emulator_.scroll(action->scroll); break;
    }
    update();
}

void Terminal::paste(const QString& text) {
    if (text.isEmpty()) return;
    send(term::encode_paste(text.toStdString(), emulator_.mode()));
    emulator_.scroll_to_bottom();
    update();
}

void Terminal::keyPressEvent(QKeyEvent* e) {
    const QString text = e->text();
    const bool printable = !text.isEmpty() && text[0].unicode() >= 0x20 && text[0].unicode() != 0x7f;
    if (auto k = named(e->key())) return key(*k, mods_of(e->modifiers()), printable ? text : QString());
    if (printable) return key(Key::Char, mods_of(e->modifiers()), text);
    if (e->key() >= 0x20 && e->key() < 0x7f) {
        // Ctrl combinations type control characters; the key is the character itself.
        QChar c(e->key());
        if (!(e->modifiers() & Qt::ShiftModifier)) c = c.toLower();
        return key(Key::Char, mods_of(e->modifiers()), QString(c));
    }
    QWidget::keyPressEvent(e);
}

std::pair<QPoint, term::Side> Terminal::cell_at(QPointF at) const {
    const auto g = grid();
    const int col = std::clamp(int(at.x() / cell_.width()), 0, g.cols - 1);
    const int row = std::clamp(int(at.y() / cell_.height()), 0, g.rows - 1);
    const bool right = at.x() - col * cell_.width() > cell_.width() / 2.0;
    return {{col, row}, right ? term::Side::Right : term::Side::Left};
}

void Terminal::mousePressEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton) return QWidget::mousePressEvent(e);
    setFocus(Qt::MouseFocusReason);
    selecting_ = true;
    const auto [cell, side] = cell_at(e->position());
    const auto now = std::chrono::steady_clock::now();
    clicks_ = cell == last_cell_ && now - last_click_ < MULTI_CLICK ? clicks_ % 3 + 1 : 1;
    last_click_ = now;
    last_cell_ = cell;
    constexpr term::SelectionKind KINDS[] = {term::SelectionKind::Simple, term::SelectionKind::Semantic, term::SelectionKind::Lines};
    emulator_.select_start(KINDS[clicks_ - 1], cell.x(), cell.y(), side);
    update();
}

void Terminal::mouseMoveEvent(QMouseEvent* e) {
    if (!selecting_) return;
    const auto [cell, side] = cell_at(e->position());
    emulator_.select_update(cell.x(), cell.y(), side);
    update();
}

void Terminal::mouseReleaseEvent(QMouseEvent* e) {
    if (e->button() != Qt::LeftButton || !selecting_) return;
    selecting_ = false;
    auto* clip = QGuiApplication::clipboard();
    if (auto s = emulator_.selection_text(); s && clip->supportsSelection())
        clip->setText(QString::fromStdString(*s), QClipboard::Selection);
}

void Terminal::wheelEvent(QWheelEvent* e) {
    float lines = wheel_rest_ + (e->pixelDelta().isNull() ? float(e->angleDelta().y()) / 40.0F
                                                           : float(e->pixelDelta().y()) / float(cell_.height()));
    const int whole = int(std::trunc(lines));
    wheel_rest_ = lines - float(whole);
    e->accept();
    if (whole == 0) return;
    const auto mode = emulator_.mode();
    // Full screen programs (less, vim) get arrow keys for the wheel.
    if ((mode & term::ALT_SCREEN) && (mode & term::ALTERNATE_SCROLL) && !(mode & term::MOUSE)) {
        const std::string arrow{'\x1b', (mode & term::APP_CURSOR) ? 'O' : '[', whole > 0 ? 'A' : 'B'};
        std::string keys;
        for (int i = 0; i < std::abs(whole); ++i) keys += arrow;
        send(keys);
    } else {
        emulator_.scroll(whole);
    }
    update();
}

void Terminal::resizeEvent(QResizeEvent* e) {
    QWidget::resizeEvent(e);
    const auto g = grid();
    if (!emulator_.resize(g)) return;
    std::lock_guard lock(pty_mutex_);
    if (pty_) (void)pty_->resize(g);
}

QColor Terminal::color(const term::CellColor& c) const {
    const auto& o = emulator_.colors();
    switch (c.kind) {
    case term::CellColor::Kind::Rgb: return rgb(c.rgb);
    case term::CellColor::Kind::Indexed: return o[c.index] ? rgb(*o[c.index]) : indexed(c.index);
    case term::CellColor::Kind::Foreground: return o[term::COLOR_FOREGROUND] ? rgb(*o[term::COLOR_FOREGROUND]) : theme().color(Role::text);
    case term::CellColor::Kind::Background: return o[term::COLOR_BACKGROUND] ? rgb(*o[term::COLOR_BACKGROUND]) : theme().color(Role::ground);
    }
    return theme().color(Role::text);
}

void Terminal::paintEvent(QPaintEvent*) {
    QPainter p(this);
    const QColor ground = color({term::CellColor::Kind::Background});
    p.fillRect(rect(), ground);
    const auto size = emulator_.size();
    const int cw = cell_.width(), ch = cell_.height();
    for (int row = 0; row < size.rows; ++row)
        for (int col = 0; col < size.cols; ++col) {
            const auto cell = emulator_.cell(col, row);
            QColor fg = color(cell.fg), bg = color(cell.bg);
            if (cell.flags & term::INVERSE) std::swap(fg, bg);
            if (emulator_.is_selected(col, row)) fg = theme().color(Role::text), bg = theme().color(Role::accent, Alpha::tint);
            const QRect box(col * cw, row * ch, cw * cell.width, ch);
            if (bg != ground) p.fillRect(box, bg);
            if (cell.flags & term::UNDERLINE) p.fillRect(box.x(), box.bottom(), box.width(), 1, fg);
            if (cell.flags & term::STRIKEOUT) p.fillRect(box.x(), box.center().y(), box.width(), 1, fg);
            if (!cell.text.empty() && cell.text != U" " && !(cell.flags & term::HIDDEN)) {
                QFont f = font_;
                f.setBold(cell.flags & term::BOLD);
                f.setItalic(cell.flags & term::ITALIC);
                p.setFont(f);
                p.setPen(fg);
                p.drawText(box, Qt::AlignLeft | Qt::AlignVCenter | Qt::TextDontClip,
                           QString::fromUcs4(cell.text.data(), qsizetype(cell.text.size())));
            }
            if (cell.width == 2) ++col;
        }
    const auto cursor = emulator_.cursor();
    if (cursor.shape == term::CursorShape::Hidden || cursor.row < 0 || cursor.row >= size.rows) return;
    const QRect box(cursor.col * cw, int(cursor.row) * ch, cw, ch);
    const QColor ring = theme().color(Role::cursor_ring);
    if (cursor.shape == term::CursorShape::Beam) p.fillRect(box.x(), box.y(), 2, ch, ring);
    else if (cursor.shape == term::CursorShape::Underline) p.fillRect(box.x(), box.bottom() - 1, cw, 2, ring);
    else if (hasFocus()) p.fillRect(box, QColor(ring.red(), ring.green(), ring.blue(), 160));
    else p.setPen(ring), p.drawRect(box.adjusted(0, 0, -1, -1));
}

// ---- Terminals -------------------------------------------------------------------------------------

Terminals::Terminals(remote::Service* remote, QWidget* parent) : QWidget(parent), remote_(remote) {
    setAccessibleName(QStringLiteral("terminals"));
    auto* box = column(this, Size::xs, Size::xs);
    auto* bar = new QHBoxLayout;
    tabs_ = new QHBoxLayout;
    bar->addLayout(tabs_);
    bar->addWidget(icon_button(Icon::Plus, QStringLiteral("New terminal"), [this] { open_local({.cwd = cwd_}); }));
    bar->addStretch(1);
    box->addLayout(bar);
    box->addWidget(rule());
    stack_ = new QStackedWidget;
    empty_ = new QWidget;
    auto* e = column(empty_);
    e->addStretch();
    e->addWidget(label(QStringLiteral("No terminal open"), "label", "muted"), 0, Qt::AlignHCenter);
    e->addWidget(button(QStringLiteral("Open a terminal"), "secondary", [this] { open_local({.cwd = cwd_}); }), 0, Qt::AlignHCenter);
    e->addStretch();
    stack_->addWidget(empty_);
    box->addWidget(stack_, 1);
}

Terminal* Terminals::open_local(term::LocalShell shell) {
    const auto name = shell.program ? shell.program->filename() : shell.cwd.filename();
    QString title = QString::fromStdString((name.empty() ? shell.cwd : name).string());
    return add(new Terminal(title, [shell = std::move(shell)](term::Grid g) { return term::open_local(shell, g); }));
}

Terminal* Terminals::open_remote(const QString& host) {
    auto* remote = remote_;
    // SSH tabs keep their host label: the remote prompt's title looks just like a local one.
    auto* t = new Terminal(QStringLiteral("SSH \u00b7 %1").arg(host), [remote, h = host.toStdString()](term::Grid g) -> Result<std::unique_ptr<term::Pty>> {
        if (!remote) return fail(Errc::unsupported, "remote shells are not available");
        auto shell = remote->open_shell(h, std::uint16_t(g.cols), std::uint16_t(g.rows));
        if (!shell) return fail(Errc::io, h + ": " + shell.error().msg);
        return std::make_unique<RemotePty>(std::move(*shell));
    });
    t->set_fixed_title(true);
    return add(t);
}

Terminal* Terminals::add(Terminal* t) {
    stack_->addWidget(t);
    stack_->setCurrentWidget(t);
    connect(t, &Terminal::titleChanged, this, &Terminals::rebuild_tabs);
    // A program that ends closes its tab; one that failed to start stays so its error can be read.
    connect(t, &Terminal::exited, this, [this, t] {
        if (t->status() == QStringLiteral("Exited")) t->deleteLater(), QTimer::singleShot(0, this, &Terminals::rebuild_tabs);
        else rebuild_tabs();
    });
    rebuild_tabs();
    t->setFocus();
    return t;
}

Terminal* Terminals::active() const { return qobject_cast<Terminal*>(stack_->currentWidget()); }
int Terminals::count() const { return stack_->count() - 1; }

void Terminals::rebuild_tabs() {
    clear(tabs_);
    for (int i = 1; i < stack_->count(); ++i) {
        auto* t = static_cast<Terminal*>(stack_->widget(i));
        auto* tab = button(t->status().isEmpty() ? t->title() : t->title() + QStringLiteral(" \u00b7 ") + t->status(), "tab",
                           [this, t] { stack_->setCurrentWidget(t), rebuild_tabs(), t->setFocus(); });
        tab->setCheckable(true);
        tab->setChecked(t == stack_->currentWidget());
        tabs_->addWidget(tab);
        tabs_->addWidget(icon_button(Icon::X, QStringLiteral("Close terminal"), [this, t] {
            delete t;
            rebuild_tabs();
        }));
    }
    if (stack_->count() == 1) stack_->setCurrentWidget(empty_);
    else if (stack_->currentWidget() == empty_) stack_->setCurrentIndex(stack_->count() - 1);
}

} // namespace loa::ui
