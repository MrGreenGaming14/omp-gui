#include <doctest/doctest.h>

#include "loa/app_runtime/lifecycle.hpp"
#include "loa/app_runtime/harnesses.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/harness/testing/scripted.hpp"

using namespace loa::app_runtime;

TEST_CASE("harnesses: replace, probe, select roles and default") {
    Harnesses harnesses;
    auto one = std::make_shared<loa::harness::testing::ScriptedAdapter>("omp");
    auto two = std::make_shared<loa::harness::testing::ScriptedAdapter>("codex");
    Harness omp;
    omp.id = "omp";
    omp.label = "Omp";
    omp.traits.has_roles = true;
    harnesses.add(one, omp);
    Harness codex;
    codex.id = "codex";
    codex.label = "Codex";
    codex.available = true;
    harnesses.add(two, codex);
    CHECK_FALSE(harnesses.runnable("omp"));
    CHECK(harnesses.runnable("codex") == two);
    CHECK(harnesses.default_id() == "codex");
    CHECK(harnesses.roles_id() == "omp");
    CHECK(harnesses.label("missing") == "missing");
    CHECK_FALSE(harnesses.traits("missing").has_roles);
    harnesses.set_availability("omp", loa::contracts::Availability::ready("/bin/omp", "1.0"));
    CHECK(harnesses.runnable("omp") == one);
    CHECK(harnesses.default_id() == "omp");
    CHECK(harnesses.get("omp")->executable == std::filesystem::path("/bin/omp"));
    harnesses.set_availability("omp", loa::contracts::Availability{}); // Unknown retains readiness and executable.
    CHECK(harnesses.get("omp")->available);
    CHECK(harnesses.get("omp")->executable.has_value());
    Harness replacement = *harnesses.get("omp");
    replacement.label = "new label";
    harnesses.add(one, std::move(replacement));
    CHECK(harnesses.list.size() == 2);
    CHECK(harnesses.label("omp") == "new label");
    harnesses.set_availability("omp", loa::contracts::Availability::unavailable(
                                          loa::contracts::AvailabilityStatus::NotInstalled, "missing"));
    CHECK_FALSE(harnesses.runnable("omp"));
    CHECK(harnesses.default_id() == "codex");
}

TEST_CASE("ResumeError classifies unsupported and malformed formats") {
    using E = loa::contracts::AdapterError;
    CHECK(ResumeError::from(E(E::Unsupported{"scripted", "resume"})).kind == ResumeError::Kind::Unsupported);
    CHECK(ResumeError::from(E(E::Format{"invalid"})).kind == ResumeError::Kind::Unsupported);
    CHECK(ResumeError::from(E(E::Protocol{"crashed"})).kind == ResumeError::Kind::Failed);
}
