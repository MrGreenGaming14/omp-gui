// The view renders offscreen and reports input as Messages (the simulator half of
// `tabs_follow_titles_selection_closing_and_failures`).

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>

#include <QApplication>
#include <QClipboard>
#include <QKeyEvent>
#include <QLabel>
#include <QLayout>
#include <QPushButton>

#include "loa/ui/terminal/view.hpp"

using namespace loa::ui::terminal;

namespace {
QApplication& app() {
    static int argc = 1;
    static char name[] = "loa_ui_terminal_tests";
    static char* argv[] = {name, nullptr};
    static auto* a = new QApplication(argc, argv);
    return *a;
}
Bytes b(std::string_view s) { return {s.begin(), s.end()}; }
} // namespace

TEST_CASE("re-rendering swaps the tab bar without leaking layout items") {
    // Under ASan/LSan this leaked one QLayoutItem per render (replaceWidget hands back the old item).
    app();
    State s(default_metrics(), LocalShell::login_shell(std::filesystem::temp_directory_path()));
    auto view = std::make_unique<TerminalView>();
    const int items = view->layout()->count();
    for (int i = 0; i < 3; ++i) view->render(s);
    CHECK(view->layout()->count() == items);
    view.reset();
    QApplication::processEvents();
}

TEST_CASE("tab titles select, the canvas reports keys and the clipboard round-trips") {
    app();
    State s(default_metrics(), LocalShell::login_shell(std::filesystem::temp_directory_path()));
    TerminalView view;
    std::vector<Message> got;
    QObject::connect(&view, &TerminalView::message, [&](const Message& m) { got.push_back(m); });
    view.resize(640, 400);
    view.render(s);
    view.show();
    QApplication::processEvents();
    bool empty = false;
    for (auto* w : view.findChildren<QWidget*>())
        if (w->accessibleName() == QStringLiteral("no terminal")) empty = true;
    CHECK(empty);

    const auto a = s.open(Remote{"a"}).first;
    const auto bt = s.open(Remote{"b"}).first;
    (void)s.update(msg::Output{bt, ChannelRead{port::channel_read::Data{b("\x1b]0;vim\x07last words")}}});
    (void)s.update(msg::Select{a});
    view.render(s);
    QApplication::processEvents();
    auto* canvas = view.findChild<Canvas*>();
    REQUIRE(canvas);
    CHECK(canvas->isVisible());
    bool status = false;
    for (auto* l : view.findChildren<QLabel*>())
        if (l->text() == QString::fromUtf8("Connecting to a\u2026")) status = true;
    CHECK(status);

    QPushButton* vim = nullptr;
    for (auto* l : view.findChildren<QLabel*>())
        if (l->text() == QStringLiteral("vim")) vim = qobject_cast<QPushButton*>(l->parentWidget());
    REQUIRE_MESSAGE(vim, "tab title shown");
    got.clear();
    vim->click();
    REQUIRE(!got.empty());
    const auto* select = std::get_if<msg::Select>(&got.back());
    REQUIRE(select);
    CHECK(select->tab == bt);

    got.clear();
    QKeyEvent press(QEvent::KeyPress, Qt::Key_L, Qt::NoModifier, QStringLiteral("l"));
    QApplication::sendEvent(canvas, &press);
    REQUIRE(got.size() == 1);
    const auto* key = std::get_if<msg::Canvas>(&got[0]);
    REQUIRE(key);
    const auto* k = std::get_if<canvas_event::KeyPress>(&key->event);
    REQUIRE(k);
    CHECK(k->key == Key::character("l"));
    CHECK(k->text == std::optional<std::string>("l"));

    got.clear();
    view.apply(Task{{op::WriteClipboard{"copied", false}, op::ReadClipboard{bt}}});
    REQUIRE(got.size() == 1);
    const auto* paste = std::get_if<msg::Paste>(&got[0]);
    REQUIRE(paste);
    CHECK(paste->text == std::optional<std::string>("copied"));
}

// Regression: the first tab's PTY stayed 80x24 because the canvas's first resize, sent as it showed, named no tab.
TEST_CASE("the first tab's canvas reports its grid for that tab") {
    app();
    State s(default_metrics(), LocalShell::login_shell(std::filesystem::temp_directory_path()));
    TerminalView view;
    std::vector<Message> got;
    QObject::connect(&view, &TerminalView::message, [&](const Message& m) { got.push_back(m); });
    view.resize(400, 300);
    view.render(s);
    view.show();
    QApplication::processEvents();
    const auto id = s.open(Remote{"a"}).first;
    got.clear();
    view.render(s);
    QApplication::processEvents();
    // Showing the canvas resizes it; the grid it reports at the end of the turn names the tab.
    bool resized = false;
    for (const auto& m : got)
        if (const auto* c = std::get_if<msg::Canvas>(&m); c && std::holds_alternative<canvas_event::Resized>(c->event))
            resized = c->tab == id;
    CHECK(resized);
}

// A render that re-lays the frame out passes the canvas through transient sizes; reporting each
// made every report cause a render that caused the next (an idle remote shell spun at 98% CPU).
// The canvas reports its settled grid once per turn, and nothing when it did not change.
TEST_CASE("the canvas reports its settled grid once per event-loop turn") {
    app();
    State s(default_metrics(), LocalShell::login_shell(std::filesystem::temp_directory_path()));
    TerminalView view;
    std::vector<Message> got;
    QObject::connect(&view, &TerminalView::message, [&](const Message& m) { got.push_back(m); });
    view.resize(400, 300);
    view.render(s);
    view.show();
    (void)s.open(Remote{"a"});
    view.render(s);
    QApplication::processEvents();
    const auto resizes = [&] {
        return std::ranges::count_if(got, [](const Message& m) {
            const auto* c = std::get_if<msg::Canvas>(&m);
            return c && std::holds_alternative<canvas_event::Resized>(c->event);
        });
    };
    // The window's own first layout passes settle over a few turns.
    for (int i = 0; i < 20; ++i) QApplication::processEvents();
    got.clear();
    auto* canvas = view.findChild<Canvas*>();
    REQUIRE(canvas != nullptr);
    const QSize settled = canvas->size();
    // Bounced through a transient size and back within one turn: no report.
    canvas->resize(settled / 2);
    canvas->resize(settled);
    QApplication::processEvents();
    CHECK(resizes() == 0);
    // Several sizes in one turn: one report, of the last.
    canvas->resize(settled / 2);
    canvas->resize(settled - QSize(40, 40));
    QApplication::processEvents();
    CHECK(resizes() == 1);
}
