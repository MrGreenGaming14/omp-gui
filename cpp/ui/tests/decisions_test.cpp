#include <doctest/doctest.h>

#include "session/decisions.hpp"

using namespace loa::ui;

TEST_CASE("answer_summary: a form's JSON answer reads as field lines") {
    CHECK(answer_summary(loa::core::DecisionKind::Form, {R"({"db":"SQLite","features":["Auth","Search"]})"}) ==
          "db: SQLite\nfeatures: Auth, Search");
    CHECK(answer_summary(loa::core::DecisionKind::Approval, {"deny"}) == "Denied");
}
