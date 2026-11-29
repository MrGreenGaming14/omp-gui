// Layout parity with iced: rows of shrinking items pack to the left, and buttons in a column keep
// their own width instead of filling it.

#include <doctest/doctest.h>

#include <algorithm>

#include <QApplication>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>

#include "../../models/tests/support.hpp"
#include "loa/ui/kit/theme.hpp"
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

// Rust `crate::scroll`: content padded `M` on the left and right of the full pane, with the
// scrollbar floating over the right padding rather than taking width.
TEST_CASE("peers content spans the pane inside the M padding") {
    (void)loa::ui::settings::models::test::app();
    auto s = peers_tests::state();
    PeersView view;
    view.resize(660, 300);
    view.render(s);
    view.show();
    QApplication::processEvents();
    QApplication::processEvents();
    auto* key = view.findChild<QLineEdit*>(QStringLiteral("loa-peers-key"));
    auto* area = view.findChild<QScrollArea*>();
    REQUIRE(key);
    REQUIRE(area);
    CHECK(area->verticalScrollBar()->isVisible());
    const int m = static_cast<int>(loa::ui::kit::theme::sp(loa::ui::kit::theme::SpaceRole::M) + 0.5F);
    const int left = key->mapTo(&view, QPoint()).x();
    const int right = view.width() - (left + key->width());
    CHECK(left == m);
    const int bar = area->verticalScrollBar()->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, area->verticalScrollBar());
    CHECK(right == std::max(m, bar));
}

} // namespace peers_layout_tests

