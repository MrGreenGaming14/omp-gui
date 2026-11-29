// Layout parity with iced: rows of shrinking items pack to the left, and buttons in a column keep
// their own width instead of filling it.

#include <doctest/doctest.h>

#include <QApplication>
#include <QPushButton>

#include "../../models/tests/support.hpp"
#include "loa/ui/settings/peers/view.hpp"

namespace peers_tests {
loa::ui::settings::peers::State state();
} // namespace peers_tests

namespace peers_layout_tests {

using namespace loa::ui::settings::peers;

QPushButton* button(QWidget& root, const QString& text) {
    for (auto* b : root.findChildren<QPushButton*>())
        if (b->text() == text && b->isVisible()) return b;
    return nullptr;
}

TEST_CASE("peers rows pack left and buttons keep their width") {
    (void)loa::ui::settings::models::test::app();
    auto s = peers_tests::state();
    PeersView view;
    view.resize(900, 700);
    view.render(s);
    view.show();
    QApplication::processEvents();

    auto* copy = button(view, QStringLiteral("Copy key"));
    auto* refresh = button(view, QStringLiteral("Refresh"));
    auto* add = button(view, QStringLiteral("Add peer"));
    REQUIRE(copy);
    REQUIRE(refresh);
    REQUIRE(add);
    // Refresh follows Copy key at the row spacing, not spread across the row.
    const int gap = refresh->mapTo(&view, QPoint()).x() - (copy->mapTo(&view, QPoint()).x() + copy->width());
    CHECK(gap >= 0);
    CHECK(gap < 20);
    // Add peer sizes to its label.
    CHECK(add->width() < view.width() / 3);
}

} // namespace peers_layout_tests
