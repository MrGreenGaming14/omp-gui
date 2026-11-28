// Port of `the_screen_offers_each_products_next_step` in `crates/loa-ui-settings/src/updates.rs`:
// clicks on the Qt updates screen reduce to the same requests, and the screen shows the gate
// report, the changelog, the source, the running step and the peers behind.

#include <doctest/doctest.h>

#include <QAbstractButton>
#include <QLabel>

#include "../../models/tests/support.hpp"
#include "loa/ui/settings/updates/view.hpp"

namespace updates_tests {
// The fixture of updates_test.cpp.
loa::ui::settings::updates::Data data();
} // namespace updates_tests

namespace updates_view_tests {

using namespace loa::ui::settings::updates;
using loa::ui::settings::models::test::click;

// Whether a label or button under `root` reads exactly `text`.
bool shows(const QWidget& root, std::string_view text) {
    const auto wanted = QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
    for (const auto* label : root.findChildren<QLabel*>())
        if (label->isVisibleTo(&root) && label->text() == wanted) return true;
    for (const auto* button : root.findChildren<QAbstractButton*>())
        if (button->isVisibleTo(&root) && button->text() == wanted) return true;
    return false;
}

TEST_CASE("the screen offers each product's next step") {
    State s(updates_tests::data());
    (void)loa::ui::settings::models::test::app();
    UpdatesView view;
    std::vector<Intent> events;
    for (std::string_view label : {"Update anyway to 19.1.0", "Pin 19.0.0", "Swap to 0.2.0", "Roll back to 0.9.0", "omp"}) {
        auto got = click<UpdatesView, State, Message>(view, s, label);
        REQUIRE_MESSAGE(!got.empty(), "no control labelled " << label);
        for (auto& m : got)
            if (auto e = s.update(std::move(m))) events.push_back(std::move(*e));
    }
    auto choose = [](vu::HoldChoice c) -> Intent { return vu::intent::Choose{"omp", c}; };
    CHECK(events == std::vector<Intent>{choose(vu::HoldChoice::UpdateAnyway), choose(vu::HoldChoice::PinCurrent),
                                        vu::intent::Swap{"app"}, vu::intent::Rollback{"codex"}});
    CHECK(s.selected == std::optional<std::string>("omp"));
    CHECK(s.busy("app") == std::optional<Step>(Step::Swapping));
    view.render(s);
    // Drop the replaced widgets and show the new ones before looking.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QApplication::processEvents();
    for (std::string_view text : {"Gate report 19.0.0 → 19.1.0", "2 of 3 checks found something harmful.", "- edit: tool removed",
                                  "Adapter contract tests", "- faster startup", "GitHub can1357/oh-my-pi · checked 5m ago", "Swapping…",
                                  "1 peer is behind."})
        CHECK_MESSAGE(shows(view, text), "missing " << text);
    CHECK_MESSAGE(!shows(view, "Download 2.0.14"), "nothing to update while not installed");
}

} // namespace updates_view_tests
