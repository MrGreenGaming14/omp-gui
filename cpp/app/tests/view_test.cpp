#include <doctest/doctest.h>

#include <string>
#include <variant>
#include <vector>

#include "areas/agents/agents.hpp"
#include "loa/app/view.hpp"
#include "loa/settings/app/toml.hpp"
#include "loa/settings/models/agents.hpp"
#include "loa/settings/models/selector.hpp"

namespace app_view = loa::app::view;
namespace app_settings = loa::app::view::settings;

TEST_CASE("theme: appearance round trips") {
    namespace domain = loa::settings::app;
    auto overrides = domain::toml::parse("\"color.accent\" = \"#ff0000\"\n[space]\nm = 12\n");
    REQUIRE(overrides);
    const domain::Appearance appearance{domain::ThemeRef{"/themes/neon.toml"}, *overrides};
    CHECK(app_view::from_view(app_view::to_view(appearance)) == appearance);
    CHECK(app_view::from_view(app_view::to_view(domain::Appearance{})) == domain::Appearance{});
}

TEST_CASE("surface: capture round trips") {
    using loa::surfaces::CaptureMode;
    for (const CaptureMode capture : {CaptureMode::Screencast, CaptureMode::VirtualDisplay}) {
        CHECK(app_view::capture_from_view(app_view::capture_to_view(capture)) == capture);
    }
}

TEST_CASE("agents: agent fields round trip") {
    namespace area = loa::app::areas::agents;
    namespace agents = loa::settings::models::agents;
    namespace shown = loa::view::settings::agents;
    const std::string plan =
        "---\nname: plan\n# why: planning only\ndescription: \"Software architect: plans\"\nmodel:\n  - \"@slow\"\n  - "
        "anthropic/claude-opus-5-5\nthinkingLevel: high\nspawns:\n  - explore\ntools: [read, grep]\noutput:\n  properties:\n    plan:\n      "
        "type: string\n---\nPlan first.\n";
    auto def = agents::parse(plan);
    REQUIRE(def);
    const shown::AgentFields fields = area::fields_of(*def);
    CHECK(fields.model == std::optional(shown::ModelSpec::chain({"@slow", "anthropic/claude-opus-5-5"})));
    CHECK(fields.tools == std::optional(std::vector<std::string>{"read", "grep"}));
    // Unedited fields leave the file byte identical.
    auto same = area::apply_fields(*def, fields);
    REQUIRE(same);
    CHECK(same->to_text() == plan);

    const shown::AgentFields edited{
        .name = "plan-copy",
        .description = "Plans",
        .model = shown::ModelSpec::one("@default"),
        .thinking_level = std::nullopt,
        .tools = std::vector<std::string>{"read", "bash"},
        .spawns = std::nullopt,
        .body = "New body\n",
    };
    auto back = area::apply_fields(*def, edited);
    REQUIRE(back);
    CHECK(area::fields_of(*back) == edited);
    const std::string text = back->to_text();
    INFO("unknown keys and comments survive: " << text);
    CHECK(text.find("# why: planning only") != std::string::npos);
    CHECK(text.find("output:\n  properties:\n") != std::string::npos);

    auto blank = agents::AgentDefinition::create("", "");
    REQUIRE(blank);
    auto blank_back = area::apply_fields(*blank, shown::AgentFields{});
    REQUIRE(blank_back);
    CHECK(area::fields_of(*blank_back) == shown::AgentFields{});
}

TEST_CASE("settings::projects: project settings round trip") {
    using loa::settings::PinnedFile;
    using loa::settings::ProjectSettings;
    const ProjectSettings settings{
        .instructions = "Use rustls.\nNo unsafe.",
        .pinned = {PinnedFile{"docs/ARCH.md", "the contract"}, PinnedFile{"src/main.rs", std::nullopt}},
        .digest_model = "anthropic/claude-haiku",
        .folder = std::filesystem::path("/work/my-proj"),
        .ideas_in_context = true,
    };
    CHECK(app_settings::settings_from_view(app_settings::settings_to_view(settings)) == settings);
    CHECK(app_settings::settings_from_view(app_settings::settings_to_view(ProjectSettings{})) == ProjectSettings{});
}

TEST_CASE("settings::workflows: workflow round trips each rules kind") {
    namespace w = loa::settings::models::workflows;
    using loa::settings::models::selector::Selector;
    const std::vector<w::Rules> kinds{
        w::Rules::none(),
        w::Rules::hand_written("## Mode\nText\n"),
        w::Rules::external("Outside formatting.\n"),
        w::Rules::managed("Review", {"reviewer"}, {"writer"}, "Notes",
                          w::ManagedFields{
                              .description = "Review changes.",
                              .routing = {w::RoutingNote{"reviewer", "Check assumptions."}},
                              .steps = {"Read the changes."},
                              .blocks = {w::RuleBlock{"Reporting", "List findings."}},
                          }),
    };
    for (const auto& rules : kinds) {
        const w::Workflow workflow{"REVIEW", {Selector::parse("provider/model:high").value(), Selector::parse("@default").value()}, rules};
        auto back = app_settings::from_view(app_settings::to_view(workflow));
        REQUIRE(back);
        CHECK(*back == workflow);
    }
}
