#include <doctest/doctest.h>

#include "core/usage.hpp"

using namespace loa::ui;

// A limit's used share is read from `amount.usedFraction`; reading it through a reference into a
// temporary object crashed on real `omp usage --json` output.
TEST_CASE("usage parses limits, resets and the sidebar meter") {
    const auto report = usage::parse(R"({"generatedAt": 5, "reports": [{"provider": "anthropic",
        "metadata": {"email": "me@example.com", "credentialId": "c1"},
        "limits": [{"label": "Claude 7 Day", "window": {"id": "7d", "resetsAt": 1000}, "amount": {"usedFraction": 0.51}},
                   {"label": "Claude 5 Hour", "window": {"id": "5h"}, "amount": {}}],
        "resetCredits": {"availableCount": 2, "redeemableCount": 1}}]})");
    REQUIRE(report);
    REQUIRE(report->providers.size() == 1);
    const auto& account = report->providers[0].accounts.at(0);
    CHECK(account.label == QStringLiteral("me@example.com"));
    CHECK(account.reset_target == QStringLiteral("anthropic/c1"));
    REQUIRE(account.limits.size() == 2);
    CHECK(account.limits[0].fraction == doctest::Approx(0.51F));
    CHECK(account.limits[0].resets_at == 1000);
    CHECK_FALSE(account.limits[1].fraction);
    CHECK(account.resets == 2);
    CHECK(account.usable == 1);
    const auto meter = report->meter();
    REQUIRE(meter);
    CHECK(meter->first == doctest::Approx(0.51F));
}
