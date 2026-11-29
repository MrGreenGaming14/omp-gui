// Every pane renders offscreen and reports input as Messages (the Rust `every_pane_renders`).

#include <doctest/doctest.h>

#include <QApplication>
#include <QLabel>
#include <QPushButton>

#include "loa/ui/kit/style.hpp"
#include "loa/ui/kit/qt.hpp"

#include "loa/ui/panel/view.hpp"

using namespace loa::ui::panel;

namespace {
QApplication& app() {
    static int argc = 1;
    static char name[] = "loa_ui_panel_tests";
    static char* argv[] = {name, nullptr};
    static auto* a = qApp ? static_cast<QApplication*>(qApp) : new QApplication(argc, argv);
    return *a;
}

struct FakeFs : files::FileSystem {
    std::expected<std::vector<files::Entry>, std::string> list(const files::Path&) const override {
        return std::vector<files::Entry>{{"src", true}, {"a.rs", false}};
    }
};
} // namespace

TEST_CASE("every pane renders") {
    app();
    diff::State d;
    auto parsed = diff::parse_unified("--- a\n+++ a\n@@ -1 +1,2 @@\n-x\n+y\n+z\n--- b\n+++ /dev/null\n@@ -1 +0,0 @@\n-gone\n");
    REQUIRE(parsed);
    (void)d.set_files(std::move(*parsed));
    (void)d.update(diff::msg::SetMode{diff::Mode::Split});
    session_tree::State tree;
    tree.set_family({{.id = "s", .title = "Main"}}, "s");
    files::State f("/r", std::make_shared<FakeFs>());

    DiffView dv;
    dv.resize(360, 400);
    dv.render(d);
    dv.show();
    FilesView fv;
    fv.render(f);
    fv.show();
    SessionTreeView tv;
    tv.render(tree);
    tv.show();
    QApplication::processEvents();
    CHECK(std::vector{pane(d).id, pane(f).id, pane(tree).id} == std::vector<std::string_view>{"diff", "files", "session"});

    std::optional<files::Message> got;
    QObject::connect(&fv, &FilesView::message, [&](const files::Message& m) { got = m; });
    for (auto* b : fv.findChildren<QPushButton*>())
        if (b->accessibleName() == "a.rs") b->click();
    REQUIRE(got);
    CHECK(std::get<files::msg::Click>(*got).node == 2);
}

TEST_CASE("diff head rendered while shown is visible") {
    app();
    diff::State d;
    DiffView dv;
    dv.resize(360, 400);
    dv.render(d);
    dv.show();
    QApplication::processEvents();
    auto parsed = diff::parse_unified("--- a\n+++ a\n@@ -1 +1,2 @@\n-x\n+y\n+z\n--- b\n+++ /dev/null\n@@ -1 +0,0 @@\n-gone\n");
    REQUIRE(parsed);
    (void)d.set_files(std::move(*parsed));
    dv.render(d);
    QApplication::processEvents();
    QWidget* bar = nullptr;
    for (auto* c : dv.findChildren<QWidget*>())
        if (c->accessibleName() == "diff toolbar" && !c->parentWidget()->isHidden()) bar = c;
    REQUIRE(bar);
    CHECK(bar->isVisible());
    CHECK(bar->height() > 0);
    QObject::connect(&dv, &DiffView::message, [&](const diff::Message& m) {
        (void)d.update(m);
        dv.render(d);
    });
    for (auto* b : dv.findChildren<QPushButton*>())
        if (b->isVisible() && b->toolTip() == "Collapse") b->click();
    QApplication::processEvents();
    CHECK(d.collapsed());
    bar = nullptr;
    for (auto* c : dv.findChildren<QWidget*>())
        if (c->accessibleName() == "diff toolbar" && c->isVisible()) bar = c;
    REQUIRE(bar);
    CHECK(bar->height() > 0);
    CHECK(bar->mapTo(&dv, QPoint(0, 0)).y() == 0); // collapsed: pinned to the top, not centred in the freed height
}

TEST_CASE("diff file list keeps its label tones inside row buttons") {
    app();
    diff::State d;
    auto parsed = diff::parse_unified("--- a\n+++ a\n@@ -1 +1,2 @@\n-x\n+y\n+z\n--- b\n+++ /dev/null\n@@ -1 +0,0 @@\n-gone\n");
    REQUIRE(parsed);
    (void)d.set_files(std::move(*parsed));
    DiffView dv;
    dv.resize(360, 400);
    dv.show();
    dv.render(d);
    QApplication::processEvents();
    const auto ok = loa::ui::kit::qt::qcolor(loa::ui::kit::color(loa::ui::kit::Tone::Ok));
    int found = 0;
    for (auto* l : dv.findChildren<QLabel*>())
        if (l->text() == "+2" && l->isVisible()) {
            QImage img = l->grab().toImage();
            bool green = false;
            for (int y = 0; y < img.height() && !green; ++y)
                for (int x = 0; x < img.width() && !green; ++x) {
                    const QColor c = img.pixelColor(x, y);
                    green = std::abs(c.red() - ok.red()) < 24 && std::abs(c.green() - ok.green()) < 24 && std::abs(c.blue() - ok.blue()) < 24;
                }
            CHECK(green);
            ++found;
        }
    CHECK(found == 2); // toolbar and file list
}
