// The Qt views render the state and report input as Messages (offscreen).

#include <doctest/doctest.h>

#include <cmath>

#include <QApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPointer>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>

#include "loa/ui/shell/view.hpp"

using namespace loa::ui::shell;
namespace is = loa::view::shell::sidebar_intent;
namespace in = loa::view::shell::intent;

namespace {
QApplication& app() {
    static int argc = 1;
    static char name[] = "loa_ui_shell_tests";
    static char* argv[] = {name, nullptr};
    // Qt's input devices outlive static QApplication destruction; follow the kit test fixture.
    static auto* a = new QApplication(argc, argv);
    return *a;
}

template <class W> W* find_text(QWidget& root, const QString& text) {
    for (auto* w : root.findChildren<W*>())
        if ((w->text().contains(text) || w->accessibleName().contains(text)) && w->isVisibleTo(&root)) return w;
    return nullptr;
}
} // namespace

TEST_CASE("the frame renders a narrow breadcrumb and reports clicks") {
    app();
    auto state = layout::State::make({}).first;
    state.sidebar_mut().set_nodes({{"k-box", "buildbox", true, false}});
    loa::view::shell::SessionSummary s;
    s.id = "s1";
    s.title = "Ship it";
    s.project = "loa";
    s.node = "k-box";
    s.waiting = true;
    state.sidebar_mut().set_sessions({s});
    state.sidebar_mut().set_projects({"loa"});
    state.set_tabs({{"diff", "Diff", std::nullopt}});
    (void)state.update(layout::msg::Sidebar{sidebar::msg::OpenSession{"s1"}});

    ShellView view;
    std::vector<layout::Message> got;
    QObject::connect(&view, &ShellView::message, [&](const layout::Message& m) { got.push_back(m); });
    view.resize(700, 500);
    view.render(state);
    view.show();
    QApplication::processEvents();

    CHECK(find_text<QLabel>(view, "Ship it") != nullptr);
    CHECK(find_text<QLabel>(view, "Needs you") != nullptr);
    auto* top = view.findChild<QWidget*>("top bar");
    REQUIRE(top != nullptr);
    CHECK(top->height() == 52);

    got.clear();
    auto* fresh = find_text<QPushButton>(view, "New session");
    REQUIRE(fresh != nullptr);
    fresh->click();
    REQUIRE(got.size() == 1);
    CHECK(got[0] == layout::Message{layout::msg::Sidebar{sidebar::msg::Emit{is::NewSession{}}}});

    got.clear();
    auto* search = view.findChild<QLineEdit*>(QString::fromLatin1(sidebar::SEARCH_ID.data()));
    REQUIRE(search != nullptr);
    search->setFocus();
    search->setText("");
    emit search->textEdited("ship");
    REQUIRE(!got.empty());
    CHECK(got.back() == layout::Message{layout::msg::Sidebar{sidebar::msg::Search{"ship"}}});
    view.close();
}

TEST_CASE("the palette view lists rows and maps keys to messages") {
    app();
    palette::State state(palette::Platform::Other);
    state.set_commands({palette::Command(palette::CommandId("a"), "Alpha", "S"),
                        palette::Command(palette::CommandId("b"), "Beta", "S").with_enabled(false)});
    PaletteView view;
    std::vector<palette::Message> got;
    QObject::connect(&view, &PaletteView::message, [&](const palette::Message& m) { got.push_back(m); });
    auto [task, ev] = state.update(palette::msg::Open{});
    view.render(state);
    view.apply(task);
    view.show();
    QApplication::processEvents();
    CHECK(view.isVisible());
    auto* alpha = find_text<QPushButton>(view, "Alpha");
    REQUIRE(alpha != nullptr);
    alpha->click();
    REQUIRE(!got.empty());
    CHECK(got.back() == palette::Message{palette::msg::Activate{0}});
    auto* input = view.findChild<QLineEdit*>(QString::fromLatin1(palette::INPUT_ID.data()));
    REQUIRE(input != nullptr);
    QKeyEvent down(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
    QApplication::sendEvent(input, &down);
    CHECK(got.back() == palette::Message{palette::msg::SelectNext{}});
    QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
    QApplication::sendEvent(input, &esc);
    CHECK(got.back() == palette::Message{palette::msg::Close{}});
}

TEST_CASE("Qt key events become chords the keymap resolves") {
    app();
    const auto map = Keymap::defaults(palette::current_platform());
    QKeyEvent k(QEvent::KeyPress, Qt::Key_K, Qt::ControlModifier, QStringLiteral("\x0b"));
    const auto press = to_key_press(k);
    REQUIRE(press);
    const auto* id = map.resolve(*press, palette::Scope::Global);
    REQUIRE(id != nullptr);
    CHECK(id->as_str() == palette::ids::PALETTE_TOGGLE);
    QKeyEvent ctrl(QEvent::KeyPress, Qt::Key_Control, Qt::ControlModifier);
    CHECK(map.resolve(*to_key_press(ctrl), palette::Scope::Global) == nullptr);
}

// The host re-renders after every message, so the press that starts a drag rebuilds the frame. The
// edge must survive that, or the drag ends after one event (found driving the app over X).
TEST_CASE("dragging the sidebar edge keeps working across the renders it causes") {
    app();
    auto state = layout::State::make({}).first;
    ShellView view;
    QObject::connect(&view, &ShellView::message, [&](const layout::Message& m) {
        (void)state.update(m);
        view.render(state);
    });
    view.resize(1200, 600);
    view.render(state);
    view.show();
    QApplication::processEvents();

    const auto find_edge = [&]() -> QWidget* {
        for (auto* w : view.findChildren<QWidget*>())
            if (w->accessibleName() == QStringLiteral("sidebar edge") && w->isVisibleTo(&view)) return w;
        return nullptr;
    };
    QPointer<QWidget> edge = find_edge();
    REQUIRE(edge != nullptr);
    const float before = state.sidebar_width();
    const QPoint at(edge->width() / 2, edge->height() / 2);
    const auto send = [&](QEvent::Type type, QPoint local, Qt::MouseButtons buttons) {
        QMouseEvent e(type, local, edge->mapToGlobal(local), Qt::LeftButton, buttons, Qt::NoModifier);
        QApplication::sendEvent(edge, &e);
    };
    send(QEvent::MouseButtonPress, at, Qt::LeftButton);
    QApplication::processEvents();
    REQUIRE(edge != nullptr);
    CHECK(edge->isVisible());
    CHECK(find_edge() == edge.data());
    send(QEvent::MouseMove, at + QPoint(60, 0), Qt::LeftButton);
    send(QEvent::MouseButtonRelease, at + QPoint(60, 0), Qt::NoButton);
    CHECK(state.sidebar_width() > before + 30.0F);
}

// Rust clamps the panel to leave the centre MIN_CENTER_WIDTH; the C++ centre's content asked for
// more than that, so a wide drag pushed the panel past the window's right edge.
TEST_CASE("dragging the panel edge wide never pushes the panel past the window") {
    app();
    auto state = layout::State::make({}).first;
    state.set_tabs({{"diff", "Diff", std::nullopt}});
    ShellView view;
    QObject::connect(&view, &ShellView::message, [&](const layout::Message& m) {
        (void)state.update(m);
        view.render(state);
    });
    // A centre whose content wants far more than the clamp leaves it.
    auto* center = new QWidget;
    center->setMinimumWidth(900);
    view.set_center(center);
    view.resize(1200, 600);
    view.render(state);
    view.show();
    QApplication::processEvents();

    QWidget* edge = nullptr;
    for (auto* w : view.findChildren<QWidget*>())
        if (w->accessibleName() == QStringLiteral("panel edge") && w->isVisibleTo(&view)) edge = w;
    REQUIRE(edge != nullptr);
    const QPoint at(edge->width() / 2, edge->height() / 2);
    const auto send = [&](QEvent::Type type, QPoint local, Qt::MouseButtons buttons) {
        QMouseEvent e(type, local, edge->mapToGlobal(local), Qt::LeftButton, buttons, Qt::NoModifier);
        QApplication::sendEvent(edge, &e);
    };
    send(QEvent::MouseButtonPress, at, Qt::LeftButton);
    send(QEvent::MouseMove, at - QPoint(edge->mapTo(&view, QPoint()).x(), 0), Qt::LeftButton);
    send(QEvent::MouseButtonRelease, at - QPoint(edge->mapTo(&view, QPoint()).x(), 0), Qt::NoButton);
    QApplication::processEvents();

    // The drag hit the clamp: the centre keeps MIN_CENTER_WIDTH.
    CHECK(state.shown_panel_width() >= 1200.0F - state.sidebar_width() - layout::MIN_CENTER_WIDTH - 20.0F);
    QWidget* center_box = nullptr;
    for (auto* w : view.findChildren<QWidget*>())
        if (w->accessibleName() == QStringLiteral("center") && w->isVisibleTo(&view)) center_box = w;
    REQUIRE(center_box != nullptr);
    // A centre asking for more grows the window itself past the screen.
    CHECK(view.width() == 1200);
    CHECK(center_box->width() >= static_cast<int>(layout::MIN_CENTER_WIDTH));
    QWidget* panel = nullptr;
    for (auto* w : view.findChildren<QWidget*>())
        if (w->objectName() == QStringLiteral("panel") && w->isVisibleTo(&view)) panel = w;
    REQUIRE(panel != nullptr);
    CHECK(panel->mapTo(&view, QPoint(panel->width(), 0)).x() <= view.width());
    CHECK(panel->width() == static_cast<int>(std::lround(state.shown_panel_width())));
}

// A render rebuilds the frame around the center, the panel body and the search. The focused one
// keeps focus and its selection: Ctrl alone re-renders the app, so a selection lost here could
// never be copied with Ctrl+C.
TEST_CASE("a render keeps the focused piece's focus and selection") {
    app();
    auto state = layout::State::make({}).first;
    state.set_tabs({{"diff", "Diff", std::nullopt}});
    ShellView view;
    auto* center = new QLineEdit("select these words");
    view.set_center(center);
    view.resize(900, 600);
    view.render(state);
    view.show();
    view.activateWindow();
    QApplication::processEvents();
    int focus_outs = 0;
    struct Counter : QObject {
        int& n;
        explicit Counter(int& n) : n(n) {}
        bool eventFilter(QObject*, QEvent* e) override {
            if (e->type() == QEvent::FocusOut) ++n;
            return false;
        }
    } counter(focus_outs);
    auto* search = view.findChild<QLineEdit*>(QString::fromLatin1(sidebar::SEARCH_ID.data()));
    REQUIRE(search != nullptr);
    search->setText("query");
    for (QLineEdit* piece : {center, search}) {
        piece->setFocus();
        piece->selectAll();
        piece->installEventFilter(&counter);
        focus_outs = 0;
        view.render(state);
        view.render(state);
        QApplication::processEvents();
        CHECK(QApplication::focusWidget() == piece);
        CHECK(piece->selectedText() == piece->text());
        CHECK(focus_outs == 2); // the parking focus changes only, as a popup would
        piece->removeEventFilter(&counter);
    }
    view.close();
}

// Rust's project strip scrolls sideways like the panel tabs; a detached tab's panel note shows the
// window icon, the title and Show window / Reattach here.
TEST_CASE("the project tabs scroll and a detached tab leaves a note with its actions") {
    app();
    auto state = layout::State::make({}).first;
    std::vector<std::string> open;
    for (int i = 0; i < 30; ++i) open.push_back("project-" + std::to_string(i));
    state.set_project_tabs(true);
    state.set_open_projects(open);
    state.set_tabs({{"diff", "Diff", std::nullopt}, {"files", "Files", std::nullopt}});
    (void)state.update(layout::msg::SelectTab{"files"});
    state.set_detached({"files"});

    ShellView view;
    std::vector<layout::Message> got;
    QObject::connect(&view, &ShellView::message, [&](const layout::Message& m) { got.push_back(m); });
    view.resize(1200, 700);
    view.render(state);
    view.show();
    QApplication::processEvents();

    {
        auto* strip = view.findChild<QScrollArea*>(QString::fromLatin1(layout::PROJECT_TABS_ID.data()));
        REQUIRE(strip != nullptr);
        CHECK(strip->horizontalScrollBar()->maximum() > 0);
    }
    CHECK(find_text<QLabel>(view, "Files is in its own window") != nullptr);
    auto* reattach = find_text<QPushButton>(view, "Reattach here");
    REQUIRE(reattach != nullptr);
    got.clear();
    reattach->click();
    REQUIRE(got.size() == 1);
    CHECK(got[0] == layout::Message{layout::msg::Emit{in::ReattachTab{"files"}}});
    CHECK(find_text<QPushButton>(view, "Show window") != nullptr);
    view.close();
}
