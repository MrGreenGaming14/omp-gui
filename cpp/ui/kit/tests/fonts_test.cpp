// Text metrics match iced's: every role's line box is `LineHeight::Relative(1.3)` × its size,
// with the glyphs of iced's family at their own size (see `src/fonts.cpp`).

#include <doctest/doctest.h>

#include <cmath>

#include <QFont>
#include <QFontDatabase>
#include <QFontInfo>
#include <QFontMetrics>
#include <QFontMetricsF>
#include <QRawFont>

#include "loa/ui/kit/testkit.hpp"
#include "loa/ui/kit/qt.hpp"

using namespace loa::ui::kit;
using theme::TextRole;

namespace {

constexpr TextRole ROLES[] = {TextRole::Title, TextRole::Heading, TextRole::Body, TextRole::Label, TextRole::Caption, TextRole::Mono};

// The unpatched system face behind role `r`.
QFont original(TextRole r) {
    QFont f = theme::tokens()->font(r) == theme::Font::Monospace ? QFontDatabase::systemFont(QFontDatabase::FixedFont) : QFont(QStringLiteral("Noto Sans"));
    f.setPixelSize(static_cast<int>(std::lround(theme::text_size(r))));
    return f;
}

} // namespace

TEST_CASE("each text role's line box is iced's 1.3 em") {
    loa::ui::kit::testkit::app();
    for (const auto r : ROLES) {
        const QFont f = qt::font(r);
        const float size = theme::text_size(r);
        const QFontMetrics m(f);
        const QFontMetricsF mf(f);
        CAPTURE(static_cast<int>(r));
        CAPTURE(f.family().toStdString());
        MESSAGE("role ", static_cast<int>(r), " size ", size, " height ", m.height(), " ascent ", m.ascent(), " descent ", m.descent(),
                " lineSpacing ", m.lineSpacing(), " heightF ", mf.height(), " cap ", mf.capHeight(), " x ", mf.xHeight(),
                " adv ", mf.horizontalAdvance(QStringLiteral("Hamburgefonstiv")), " | orig height ", QFontMetrics(original(r)).height(),
                " lineSpacing ", QFontMetrics(original(r)).lineSpacing(), " ascent ", QFontMetrics(original(r)).ascent());
        CHECK(f.family().startsWith(QStringLiteral("Loa ")));
        // iced: 1.3 × size; Qt's whole-pixel line is the nearest whole pixel to it.
        CHECK(std::abs(m.lineSpacing() - 1.3 * size) <= 0.5);
        CHECK(m.lineSpacing() == qt::line_height(r));
        CHECK(std::abs(mf.height() - 1.3 * size) <= 0.5);
    }
}

TEST_CASE("text roles keep the glyphs of iced's family") {
    loa::ui::kit::testkit::app();
    for (const auto r : ROLES) {
        const QFontMetricsF patched(qt::font(r));
        const QFontMetricsF system(original(r));
        CAPTURE(static_cast<int>(r));
        CHECK(QRawFont::fromFont(qt::font(r)).familyName() == QStringLiteral("Loa ") + QRawFont::fromFont(original(r)).familyName());
        CHECK(patched.capHeight() == doctest::Approx(system.capHeight()).epsilon(0.01));
        CHECK(patched.xHeight() == doctest::Approx(system.xHeight()).epsilon(0.01));
        CHECK(patched.horizontalAdvance(QStringLiteral("Hamburgefonstiv")) ==
              doctest::Approx(system.horizontalAdvance(QStringLiteral("Hamburgefonstiv"))).epsilon(0.001));
    }
}

TEST_CASE("the baseline sits where cosmic-text centres the face in the line box") {
    loa::ui::kit::testkit::app();
    // Noto Sans: ascent 1.069 em, descent 0.293 em; centred in 1.3 em the baseline is 1.038 em down.
    const QFontMetricsF m(qt::font(TextRole::Body));
    CHECK(m.ascent() == doctest::Approx(1.038 * theme::text_size(TextRole::Body)).epsilon(0.05));
}

TEST_CASE("the application font is the body role's") {
    loa::ui::kit::testkit::app();
    CHECK(QFontInfo(qt::font(TextRole::Body)).family() == qt::family(theme::Font::Default));
}
