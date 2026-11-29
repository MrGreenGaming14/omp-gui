// Every screen and panel tab the command table can reach opens offscreen without crashing; replaces
// the old `loa-qt --smoke` runs.

#include <doctest/doctest.h>

#include <QPushButton>
#include <QWidget>

#include "core/commands.hpp"
#include "core/main_window.hpp"
#include "core/usage.hpp"
#include "session/transcript.hpp"
#include "support/fixtures.hpp"

using namespace loa::ui;

namespace {

// Commands that act on data, the network or the process rather than show something.
bool side_effect(const QString& id) {
    static const QStringList SKIP{QStringLiteral("session."), QStringLiteral("sidebar."), QStringLiteral("tools.shell."),
                                  QStringLiteral("tools.import"), QStringLiteral("project.tabs.")};
    static const QStringList WORDS{QStringLiteral("quit"),   QStringLiteral("delete"), QStringLiteral("remove"),
                                   QStringLiteral("apply"),  QStringLiteral("sign"),   QStringLiteral("clone"),
                                   QStringLiteral("launch"), QStringLiteral("run"),    QStringLiteral("detach"),
                                   QStringLiteral("reload"), QStringLiteral("pair"),   QStringLiteral("new")};
    for (const auto& p : SKIP)
        if (id.startsWith(p)) return true;
    for (const auto& w : WORDS)
        if (id.contains(w)) return true;
    return false;
}

} // namespace

TEST_CASE("every feature fills its workbench slot") {
    test::App a;
    auto& wb = a.wb();
    CHECK(wb.window != nullptr);
    CHECK(wb.sessions != nullptr);
    CHECK(wb.composer != nullptr);
    CHECK(wb.transcript != nullptr);
    CHECK(wb.decisions != nullptr);
    CHECK(wb.settings != nullptr);
    CHECK(wb.terminals != nullptr);
    CHECK(wb.surfaces != nullptr);
    CHECK(wb.projects != nullptr);
    CHECK(wb.peers != nullptr);
    CHECK(wb.tools != nullptr);
}

TEST_CASE("every panel tab opens") {
    test::App a;
    auto& w = a.window();
    w.show();
    test::pump();
    const auto tabs = w.tabs();
    CHECK_FALSE(tabs.empty());
    for (const auto& id : tabs) {
        CAPTURE(id.toStdString());
        w.open_tab(id);
        test::pump();
        CHECK(w.tabs().contains(id));
        // The strip is rebuilt on a shown window: every checked pill keeps its row's height, never 0.
        int checked = 0;
        for (auto* b : w.findChildren<QPushButton*>())
            if (b->property("look").toString() == QStringLiteral("tab") && b->isChecked() && b->isVisible()) {
                ++checked;
                CHECK(b->parentWidget()->height() >= b->sizeHint().height());
            }
        CHECK(checked > 0);
    }
}

TEST_CASE("every listed command that shows something runs offscreen") {
    test::App a;
    auto& w = a.window();
    w.show();
    test::pump();
    int shown = 0;
    for (const auto& c : a.wb().commands.list()) {
        if (side_effect(c.id) || !c.run) continue;
        CAPTURE(c.id.toStdString());
        const auto before = w.screen();
        CHECK(a.wb().commands.run(c.id));
        test::pump();
        if (w.screen() != before) ++shown;
        w.escape();
        test::pump();
    }
    // Settings, models, peers, projects, surfaces, sandbox, usage and tools each own at least one screen.
    CHECK(shown >= 5);
}

TEST_CASE("the palette opens over the window") {
    test::App a;
    a.window().show();
    a.window().palette().open();
    test::pump();
    CHECK(a.window().palette().isVisible());
    a.window().palette().toggle();
    test::pump();
    CHECK_FALSE(a.window().palette().isVisible());
}

TEST_CASE("the chat transcript draws decision cards") {
    test::App a;
    CHECK(static_cast<bool>(a.wb().transcript->decision_card));
}

TEST_CASE("Usage opens on the first click and again without a second instance") {
    test::App a;
    a.window().show();
    for (int i = 0; i < 2; ++i) {
        open_usage(a.wb());
        test::pump();
        CHECK(a.window().screen() == QStringLiteral("usage"));
        a.window().close_screen();
        test::pump();
    }
    CHECK(a.window().findChildren<Usage*>().size() == 1);
}

TEST_CASE("the palette lists each panel tab once") {
    test::App a;
    int agents = 0;
    for (const auto& c : a.wb().commands.list()) agents += c.title == QStringLiteral("Open Agents tab");
    CHECK(agents == 1);
}

TEST_CASE("full-screen chat hides the sidebar and toggles back") {
    test::App a;
    a.window().show();
    test::pump();
    a.window().full_screen(QStringLiteral("chat"));
    CHECK_FALSE(a.window().sidebar().isVisible());
    a.window().full_screen(QStringLiteral("chat"));
    CHECK(a.window().sidebar().isVisible());
}
