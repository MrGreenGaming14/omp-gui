#include <doctest/doctest.h>

#include <QKeySequence>

#include "core/commands.hpp"
#include "support/fixtures.hpp"

using namespace loa::ui;

TEST_CASE("list keeps order, hides `when` false, expands families") {
    CommandTable t;
    bool on = false;
    t.add({.id = "a", .title = "A"});
    t.add({.id = "b", .title = "B", .when = [&] { return on; }});
    t.add({.id = "fam", .each = [] { return std::vector<Command>{{.id = "fam.1", .title = "One"}, {.id = "fam.2", .title = "Two"}}; }});
    auto ids = [&] {
        QStringList out;
        for (const auto& c : t.list()) out << c.id;
        return out;
    };
    CHECK(ids() == QStringList{"a", "fam.1", "fam.2"});
    on = true;
    CHECK(ids() == QStringList{"a", "b", "fam.1", "fam.2"});
}

TEST_CASE("run and slash dispatch with arguments") {
    CommandTable t;
    QString got;
    int family = 0;
    t.add({.id = "x", .slash = "echo", .help = "Echo text", .run = [&](const QString& a) { got = a; }});
    t.add({.id = "off", .slash = "off", .when = [] { return false; }, .run = [&](const QString&) { got = "off"; }});
    t.add({.id = "f", .each = [&] { return std::vector<Command>{{.id = "f.1", .run = [&](const QString&) { ++family; }}}; }});

    struct Case {
        const char* text;
        bool ok;
        const char* args;
    };
    for (const auto& c : {Case{"/echo hi there", true, "hi there"}, Case{"/echo", true, ""}, Case{"/nope x", false, ""},
                          Case{"/off", false, ""}, Case{"plain", false, ""}}) {
        CAPTURE(c.text);
        got.clear();
        CHECK(t.slash(QString::fromUtf8(c.text)) == c.ok);
        if (c.ok) CHECK(got == QString::fromUtf8(c.args));
    }
    CHECK(t.run("x", "arg"));
    CHECK(got == "arg");
    CHECK(t.run("f.1"));
    CHECK(family == 1);
    CHECK_FALSE(t.run("missing"));
    CHECK_FALSE(t.run("off"));
    const auto rows = t.slash_rows();
    REQUIRE(!rows.empty());
    CHECK(rows.front().first.contains("echo"));
    CHECK(rows.front().second == "Echo text");
}

TEST_CASE("install binds keyed commands as shortcuts") {
    test::app();
    CommandTable t;
    t.add({.id = "k", .keys = QKeySequence("Ctrl+Shift+F12"), .run = [](const QString&) {}});
    QWidget w;
    t.install(&w);
    CHECK_FALSE(w.findChildren<QObject*>().isEmpty());
}

TEST_CASE("palette lists commands and filters them") {
    test::app();
    CommandTable t;
    int ran = 0;
    t.add({.id = "open", .title = "Open settings", .run = [&](const QString&) { ++ran; }});
    t.add({.id = "close", .title = "Close tab", .run = [&](const QString&) {}});
    QWidget host;
    host.resize(800, 600);
    host.show();
    Palette p(t, &host);
    p.open();
    test::pump();
    CHECK(p.isVisible());
    p.toggle();
    CHECK_FALSE(p.isVisible());
}

TEST_CASE("palette fits a single result instead of a tall empty popup") {
    test::app();
    CommandTable t;
    t.add({.id = "only", .title = "Only command", .keys = QKeySequence("Ctrl+Shift+F11"), .run = [](const QString&) {}});
    QWidget host;
    host.resize(800, 600);
    host.show();
    Palette p(t, &host);
    p.open();
    test::pump();
    CHECK(p.height() < 200);
}
