#include <doctest/doctest.h>

#include <string>

#include <QComboBox>
#include <QLabel>
#include <QWheelEvent>

#include "kit/theme.hpp"
#include "kit/widgets.hpp"
#include "support/fixtures.hpp"

using namespace loa::ui;

namespace {

loa::settings::Appearance look(std::string name, std::string overrides = {}) {
    return {.theme = std::move(name), .overrides = std::move(overrides)};
}

} // namespace

TEST_CASE("built-in themes load cleanly with every role set") {
    test::app();
    for (const auto name : theme_names()) {
        for (const bool desktop_dark : {true, false}) {
            CAPTURE(std::string(name));
            const auto [t, problems] = load_theme(look(std::string(name)), desktop_dark);
            CHECK(problems.empty());
            for (const auto& c : t.colors) CHECK(c.isValid());
            for (const auto s : t.sizes) CHECK(s > 0);
            if (name == "dark") CHECK(t.dark);
            if (name == "light") CHECK_FALSE(t.dark);
            if (name == "system") CHECK(t.dark == desktop_dark);
        }
    }
}

TEST_CASE("dark and light differ") {
    const auto dark = load_theme(look("dark"), true).first;
    const auto light = load_theme(look("light"), true).first;
    CHECK(dark.color(Role::ground) != light.color(Role::ground));
    CHECK(dark.color(Role::text) != light.color(Role::text));
}

TEST_CASE("overrides: role references, alpha, sizes and errors") {
    const auto base = load_theme(look("dark"), true).first;
    struct Case {
        const char* toml;
        bool clean;
    };
    const Case cases[] = {
        {"color.accent = \"danger\"", true},
        {"size.body = 19", true},
        {"alpha.muted = 0.5", true},
        {"color.accent = \"ok @ muted\"", true},
        {"color.nope = \"danger\"", false},
        {"size.body = \"big\"", false},
        {"this is not toml", false},
    };
    for (const auto& c : cases) {
        CAPTURE(c.toml);
        const auto [t, problems] = load_theme(look("dark", c.toml), true);
        CHECK(problems.empty() == c.clean);
    }
    CHECK(load_theme(look("dark", "color.accent = \"danger\""), true).first.color(Role::accent) == base.color(Role::danger));
    CHECK(load_theme(look("dark", "size.body = 19"), true).first.size(Size::body) == 19);
    CHECK(load_theme(look("dark", "alpha.muted = 0.5"), true).first.alpha(Alpha::muted) == doctest::Approx(0.5));
    const auto tinted = load_theme(look("dark", "color.accent = \"ok @ 0.5\""), true).first.color(Role::accent);
    CHECK(tinted.alphaF() == doctest::Approx(base.color(Role::ok).alphaF() * 0.5).epsilon(0.01));
}

TEST_CASE("unknown theme falls back with a problem") {
    const auto [t, problems] = load_theme(look("neon"), true);
    CHECK_FALSE(problems.empty());
    CHECK(t.color(Role::text).isValid());
}

TEST_CASE("apply makes the theme active and styles the app") {
    auto& app = test::app();
    auto t = load_theme(look("light"), false).first;
    const auto ground = t.color(Role::ground);
    apply(app, std::move(t));
    CHECK(theme().color(Role::ground) == ground);
    CHECK_FALSE(app.styleSheet().isEmpty());
    CHECK(theme().term(16 + 3) == theme().term(3));
}

// The size and tone of a kit label are stylesheet properties; they must never replace its text.
TEST_CASE("a kit label keeps its text and takes its size from the theme") {
    auto& app = test::app();
    apply(app, load_theme(look("dark"), true).first);
    QWidget root;
    auto* l = label(QStringLiteral("Hello there"), "heading", "muted", &root);
    root.show();
    l->ensurePolished();
    CHECK(l->text() == QStringLiteral("Hello there"));
    CHECK(l->font().pixelSize() == theme().size(Size::heading));
}

TEST_CASE("selected item rows keep the text colour on the selected tint") {
    const auto t = load_theme(look("light"), false).first;
    const auto q = t.stylesheet();
    CHECK(q.contains(QStringLiteral("QAbstractItemView::item:selected")));
}

TEST_CASE("spin box steppers draw Lucide chevrons") {
    const auto q = load_theme(look("light"), false).first.stylesheet();
    CHECK(q.contains(QStringLiteral("QAbstractSpinBox::up-arrow { image: url(")));
    CHECK(q.contains(QStringLiteral("QAbstractSpinBox::down-arrow { image: url(")));
}

TEST_CASE("an unfocused combo box passes the wheel on") {
    test::app();
    QWidget page;
    auto* combo = new QComboBox(&page);
    combo->addItems({QStringLiteral("a"), QStringLiteral("b")});
    QWheelEvent wheel(QPointF(1, 1), QPointF(1, 1), {}, QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    CHECK(wheel_guarded(combo, &wheel));
    CHECK(combo->currentIndex() == 0);
    QLabel other;
    CHECK_FALSE(wheel_guarded(&other, &wheel));
}
