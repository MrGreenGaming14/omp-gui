// Port of `the_panel_selects_peers_and_copies_keys` in `crates/loa-ui-settings/src/peers/state.rs`:
// clicks on the Qt peers panel reduce to the same requests.

#include <doctest/doctest.h>

#include "../../models/tests/support.hpp"
#include "loa/ui/settings/peers/view.hpp"

namespace peers_tests {
// The fixture of peers_test.cpp.
loa::ui::settings::peers::State state();
} // namespace peers_tests

namespace peers_view_tests {

using namespace loa::ui::settings::peers;
using loa::ui::settings::models::test::click;

TEST_CASE("the panel selects peers and copies keys") {
    auto s = peers_tests::state();
    (void)loa::ui::settings::models::test::app();
    PeersView view;
    std::vector<Intent> events;
    auto press = [&](std::string_view label) {
        auto got = click<PeersView, State, Message>(view, s, label);
        REQUIRE_MESSAGE(!got.empty(), "no control labelled " << label);
        for (auto& m : got)
            if (auto e = s.update(std::move(m))) events.push_back(std::move(*e));
    };
    press("Grants");
    CHECK(s.selected_peer == std::optional<std::string>("peer"));
    press("Copy key");
    CHECK(events == std::vector<Intent>{vp::intent::CopyKey{"own"}});
}

} // namespace peers_view_tests
