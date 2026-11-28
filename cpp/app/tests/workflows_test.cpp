// The workflows area (port of `loa-app/src/areas/workflows/tests.rs`): reading and editing
// omp's workflows through the screen, stale-write protection, the commands, the session config
// it contributes, and the role picks and switches that run through sessions, models and
// decisions.

#include <fstream>
#include <sstream>

#include <doctest/doctest.h>

#include "areas/decisions/decisions.hpp"
#include "areas/workflows/workflows.hpp"
#include "loa/core/schema.hpp"
#include "loa/ui/shell/sidebar.hpp"
#include "support/test_app.hpp"

using namespace loa::app;
using loa::app::testing::FakeHarness;
using loa::app::testing::TestApp;
namespace wf = loa::app::areas::workflows;
namespace screen = loa::ui::settings::workflows;
namespace shown = loa::view::settings::workflows;
namespace local = loa::ui::settings::workflows::local;
namespace fs = std::filesystem;

namespace {

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

void write_file(const fs::path& path, std::string_view text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

// The app with omp's `config.yml` and `RULES.md` in `<dir>/omp`, on the workflows screen.
struct WorkflowsApp : TestApp {
    fs::path agent = dir.path() / "omp";

    explicit WorkflowsApp(std::string harness = "fake") : TestApp(FakeHarness(std::move(harness))) {
        write_file(agent / "config.yml", "modelRoles:\n  default: provider/model\n  DEEP: provider/deep\n");
        write_file(agent / "RULES.md", "## Deep Mode\nWhen the active model role is `DEEP`.\nOriginal.\n");
        send(wf::State::message(wf::msg::Open{}));
    }

    [[nodiscard]] wf::State& area() const { return TestApp::area<wf::State>(); }
    void local(screen::Local message) { send(wf::State::message(wf::msg::Screen{screen::Message{std::move(message)}})); }
    // Hands the screen's `intent` to the area as the screen itself emits it.
    void intent(shown::Intent intent) { send(wf::State::message(wf::msg::Screen{screen::Message{std::move(intent)}})); }
    [[nodiscard]] fs::path rules() const { return agent / "RULES.md"; }
    [[nodiscard]] shown::Workflow draft() const { return area().screen().draft().workflow; }
    // Appends `text` to the raw Markdown editor.
    void append(std::string_view text) { local(local::Text{area().screen().text() + std::string(text)}); }
};

// An omp session that switches models between turns, with `config` as omp's `config.yml`.
FakeHarness role_harness(bool effort) {
    auto caps = loa::contracts::Capabilities::builder().model_switch(loa::contracts::ModelSwitch::PerTurn).build();
    static const loa::harness::testing::ScriptedModel models[] = {{"provider/deep", {"high"}}};
    auto harness = FakeHarness("omp").with_capabilities(caps).with_models(models);
    return effort ? std::move(harness).with_effort() : std::move(harness);
}

struct RoleApp : TestApp {
    RoleApp(std::string_view config, bool effort) : TestApp(role_harness(effort)) {
        write_file(dir.path() / "omp" / "config.yml", config);
    }
};

constexpr std::string_view DEEP = "modelRoles:\n  DEEP: provider/deep:high\n";
constexpr std::string_view NOTE_FOR = "The active model role is `DEEP`. Follow the RULES.md section for that role.";

std::optional<std::string> role_of(const App& app) {
    const auto* active = app.ctx.runtime.sessions().active();
    const auto* root = active ? active->dom().root() : nullptr;
    auto value = root ? root->str_attr(loa::core::attr::MODEL_ROLE) : std::nullopt;
    return value ? std::optional<std::string>(*value) : std::nullopt;
}

bool sent(const App& app, std::string_view text) {
    const auto* active = app.ctx.runtime.sessions().active();
    if (!active || active->is_busy()) return false;
    for (const auto& node : active->dom().iter())
        if (node.text == text) return true;
    return false;
}

bool decision_waits(const App& app) { return app.areas.get<loa::app::areas::decisions::State>()->focused(); }

void open(TestApp& test, const std::string& id) {
    namespace layout = loa::ui::shell::layout;
    namespace sidebar = loa::ui::shell::sidebar;
    test.send(msg::Shell{layout::msg::Sidebar{sidebar::msg::Emit{loa::view::shell::sidebar_intent::OpenSession{id}}}});
}

bool prompted(const TestApp& test, std::string_view part) {
    const auto prompts = test.harness.seen().prompts;
    return std::ranges::any_of(prompts, [&](const auto& p) { return p.find(part) != std::string::npos; });
}

bool prompted_exactly(const TestApp& test, std::string_view text) {
    const auto prompts = test.harness.seen().prompts;
    return std::ranges::find(prompts, text) != prompts.end();
}

void dismiss(TestApp& test) { test.send(test.area<loa::app::areas::decisions::State>().dismiss()); }

} // namespace

TEST_CASE("workflows: loads and edits hand-written rules") {
    WorkflowsApp test;
    const auto& workflows = test.area().workflows();
    CHECK(std::ranges::any_of(workflows, [](const auto& w) { return w.rules.kind == wf::domain::Rules::Kind::HandWritten; }));
    CHECK(test.app->ctx.screen() == area_id::WORKFLOWS);
    test.local(local::Open{"DEEP"});
    test.append("Updated.\n");
    test.local(local::Save{});
    CHECK(read_file(test.rules()).find("Updated.") != std::string::npos);
    CHECK(test.notice() == "Workflow saved");
}

TEST_CASE("workflows: creates a structured workflow and reopens the same fields") {
    WorkflowsApp test;
    const auto original = read_file(test.rules());
    test.local(local::New{});
    test.local(local::Name{"Review"});
    test.local(local::Description{"Use for documentation review."});
    test.local(local::SetAccess{"reader", screen::Access::Allow});
    test.local(local::Routing{"reader", "Check examples."});
    test.local(local::AddStep{});
    test.local(local::Step{0, "Read the change."});
    test.local(local::AddStep{});
    test.local(local::Step{1, "Summarize findings."});
    test.local(local::AddBlock{});
    test.local(local::BlockHeading{0, "Reporting"});
    test.local(local::BlockText{0, "Cite the relevant files."});
    test.local(local::Save{});
    const auto written = read_file(test.rules());
    CHECK(written == original +
                         "\n<!-- omp-gui:workflow REVIEW -->\n## Review Mode\n\n"
                         "When the active model role is `REVIEW`, operate in Review Mode.\n\n"
                         "- Allowed agents: `reader`. Route work only to these agents.\n"
                         "\n<!-- loa:workflow-field -->\n### When to use\n\nUse for documentation review.\n"
                         "\n<!-- loa:workflow-field -->\n### Routing\n\n- `reader`: Check examples.\n"
                         "\n<!-- loa:workflow-field -->\n### Steps\n\n1. Read the change.\n2. Summarize findings.\n"
                         "\n<!-- loa:workflow-field -->\n### Reporting\n\nCite the relevant files.\n"
                         "<!-- /omp-gui:workflow -->\n");
    test.local(local::Open{"DEEP"});
    test.local(local::Open{"REVIEW"});
    auto draft = test.draft();
    CHECK(draft.models == std::vector<std::string>{"provider/model"});
    const shown::ManagedFields fields{
        .description = "Use for documentation review.",
        .routing = {shown::RoutingNote{"reader", "Check examples."}},
        .steps = {"Read the change.", "Summarize findings."},
        .blocks = {shown::RuleBlock{"Reporting", "Cite the relevant files."}},
    };
    CHECK(draft.rules == shown::Rules{shown::rules::Managed{"Review", {"reader"}, {}, "", fields}});
    test.local(local::CopyFrom{"REVIEW"});
    test.local(local::Name{"Second review"});
    test.local(local::Save{});
    const auto saved = read_file(test.rules());
    CHECK(saved.starts_with(written));
    CHECK(saved.find("<!-- omp-gui:workflow SECOND_REVIEW -->") != std::string::npos);
    const auto copy = test.draft();
    const auto* copied = std::get_if<shown::rules::Managed>(&copy.rules);
    REQUIRE(copied != nullptr);
    CHECK(copied->fields == fields);
}

TEST_CASE("workflows: copies hand-written rules without changing the source") {
    WorkflowsApp test;
    const auto original = read_file(test.rules());
    test.local(local::CopyFrom{"DEEP"});
    test.local(local::Name{"Study"});
    test.local(local::Save{});
    const auto written = read_file(test.rules());
    const std::string marker = "\n<!-- omp-gui:workflow STUDY -->\n";
    const auto at = written.find(marker);
    REQUIRE(at != std::string::npos);
    CHECK(written.substr(0, at) == original);
    CHECK(written.substr(at + marker.size()).find(original) != std::string::npos);
    test.local(local::Open{"STUDY"});
    const auto study = test.draft();
    const auto* managed = std::get_if<shown::rules::Managed>(&study.rules);
    REQUIRE(managed != nullptr);
    auto trimmed = original;
    while (trimmed.ends_with('\n')) trimmed.pop_back();
    CHECK(managed->notes == trimmed);
}

TEST_CASE("workflows: outside edits open as raw Markdown and save in place") {
    WorkflowsApp test;
    const std::string body =
        "## Deep Mode\n\nKeep this custom preamble.\n\nWhen the active model role is `DEEP`, read the examples.\n\n"
        "<!-- loa:workflow-field -->\n### Symbols\n\nOutside notation.\n";
    const std::string suffix = "\n## Unrelated\nKeep this too.\n";
    auto marked = [&](const std::string& b) { return "<!-- omp-gui:workflow DEEP -->\n" + b + "<!-- /omp-gui:workflow -->\n" + suffix; };
    write_file(test.rules(), marked(body));
    test.send(wf::State::message(wf::msg::Edit{"DEEP"}));
    CHECK(std::holds_alternative<shown::rules::External>(test.draft().rules));
    test.local(local::Save{});
    auto external_edit = body;
    external_edit.replace(external_edit.find("read the examples"), std::string_view("read the examples").size(), "review the examples");
    test.intent(shown::intent::Close{});
    CHECK_FALSE(test.app->ctx.screen().has_value());
    write_file(test.rules(), marked(external_edit));
    test.send(wf::State::message(wf::msg::Open{}));
    test.local(local::Save{});
    CHECK(read_file(test.rules()) == marked(external_edit));
    test.append("Add a source link.\n");
    test.local(local::Save{});
    const auto saved = read_file(test.rules());
    const auto edited = external_edit + "Add a source link.\n";
    CHECK(saved == marked(edited));
    test.local(local::CopyFrom{"DEEP"});
    test.local(local::Save{});
    const auto copied = read_file(test.rules());
    CHECK(copied.starts_with(saved));
    CHECK(copied.find("<!-- omp-gui:workflow DEEP_COPY -->") != std::string::npos);
    const auto copy = test.draft();
    const auto* managed = std::get_if<shown::rules::Managed>(&copy.rules);
    REQUIRE(managed != nullptr);
    auto trimmed = edited;
    while (trimmed.ends_with('\n')) trimmed.pop_back();
    CHECK(managed->notes == trimmed);
}

TEST_CASE("workflows: saving disables editor actions until the file is reloaded") {
    WorkflowsApp test;
    test.local(local::New{});
    test.local(local::Name{"Review"});
    test.local(local::Description{"Original draft."});
    auto save = test.app->update(wf::State::message(wf::msg::Screen{screen::Message{screen::Local{local::Save{}}}}));
    CHECK(test.area().busy() == std::optional<std::string_view>("Saving workflow…"));
    test.local(local::Description{"Late edit."});
    const auto draft = test.draft();
    const auto* managed = std::get_if<shown::rules::Managed>(&draft.rules);
    REQUIRE(managed != nullptr);
    CHECK(managed->fields.description == "Original draft.");
    test.run(std::move(save));
    CHECK_FALSE(test.area().busy().has_value());
    test.local(local::Description{"Next edit."});
    test.local(local::Save{});
    CHECK(read_file(test.rules()).find("Next edit.") != std::string::npos);
}

TEST_CASE("workflows: a stale save does not overwrite external changes") {
    WorkflowsApp test;
    test.local(local::Open{"DEEP"});
    write_file(test.rules(), "outside edit\n");
    test.local(local::Save{});
    CHECK(read_file(test.rules()) == "outside edit\n");
    CHECK(test.area().screen().error() == std::optional<shown::Error>(shown::error::ChangedOnDisk{}));
    CHECK(test.area().workflows().size() == 2);
}

TEST_CASE("workflows: reload then save keeps the version on disk") {
    WorkflowsApp test;
    test.local(local::Open{"DEEP"});
    test.append("Draft.\n");
    const std::string outside = "## Deep Mode\nWhen the active model role is `DEEP`.\nChanged outside.\n";
    write_file(test.rules(), outside);
    test.local(local::Save{});
    CHECK(read_file(test.rules()) == outside);
    test.intent(shown::intent::Reload{});
    test.local(local::Save{});
    CHECK(read_file(test.rules()) == outside);
}

TEST_CASE("workflows: picking without a session updates the composer model and role") {
    WorkflowsApp test("omp");
    test.send(wf::State::message(wf::msg::Pick{"DEEP"}));
    const auto* picked = test.app->ctx.composer.models().second;
    REQUIRE(picked != nullptr);
    CHECK(picked->role == std::optional<std::string>("DEEP"));
}

TEST_CASE("workflows: a harness other than omp cannot pick a workflow") {
    WorkflowsApp test("other");
    test.send(wf::State::message(wf::msg::Pick{"DEEP"}));
    CHECK(test.notice() == "Available with OMP sessions");
}

TEST_CASE("workflows: the selected role is disclosed in a new session's config") {
    WorkflowsApp test("omp");
    test.send(wf::State::message(wf::msg::Pick{"DEEP"}));
    test.session("hello");
    const auto seen = test.harness.seen();
    REQUIRE_FALSE(seen.configs.empty());
    const auto& config = seen.configs.back();
    CHECK(config.model_role == std::optional<std::string>("DEEP"));
    CHECK(config.instructions == std::optional<std::string>(NOTE_FOR));
}

TEST_CASE("workflows: contribute discloses the role only to omp sessions that have one") {
    WorkflowsApp test;
    const auto& area = test.area();
    loa::contracts::SessionConfig config;
    config.model_role = "DEEP";
    area.contribute(config, Target{"omp", nullptr, false}, test.app->ctx);
    CHECK(config.instructions == std::optional<std::string>(NOTE_FOR));
    loa::contracts::SessionConfig other;
    other.model_role = "DEEP";
    area.contribute(other, Target{"claude", nullptr, false}, test.app->ctx);
    CHECK_FALSE(other.instructions.has_value());
    loa::contracts::SessionConfig none;
    area.contribute(none, Target{"omp", nullptr, true}, test.app->ctx);
    CHECK_FALSE(none.instructions.has_value());
}

TEST_CASE("workflows: a role switch reads the resolved directory and discloses once") {
    RoleApp test(DEEP, true);
    test.session("hello");
    test.command("sessions.role.DEEP");
    test.until("role switched", [](const App& app) { return role_of(app) == "DEEP"; });
    test.prompt("first");
    test.until("first turn ends", [](const App& app) { return !app.ctx.composer.is_busy(); });
    test.prompt("second");
    test.until("second turn ends", [](const App& app) { return !app.ctx.composer.is_busy(); });
    const auto seen = test.harness.seen();
    REQUIRE_FALSE(seen.models.empty());
    CHECK(seen.models.back() == "provider/deep");
    REQUIRE_FALSE(seen.efforts.empty());
    CHECK(seen.efforts.back() == "high");
    CHECK(prompted_exactly(test, "The active model role is now `DEEP`.\n\nfirst"));
    CHECK(prompted_exactly(test, "second"));
}

TEST_CASE("workflows: a mid-turn role pick precedes the queued prompt") {
    RoleApp test(DEEP, true);
    test.session("hello");
    test.prompt("ask");
    test.until("decision waits", decision_waits);
    test.command("sessions.role.DEEP");
    test.prompt("queued");
    CHECK(test.harness.seen().models.empty());
    CHECK_FALSE(prompted(test, "queued"));
    dismiss(test);
    test.until("queued prompt completes", [](const App& app) { return sent(app, "The active model role is now `DEEP`.\n\nqueued"); });
    CHECK(test.harness.seen().efforts == std::vector<std::string>{"high"});
}

TEST_CASE("workflows: a failed role switch releases the held prompt") {
    RoleApp test("modelRoles:\n  GONE: provider/missing\n", true);
    test.session("hello");
    test.prompt("ask");
    test.until("decision waits", decision_waits);
    test.command("sessions.role.GONE");
    test.prompt("queued");
    dismiss(test);
    test.until("the held prompt goes out without a role note", [](const App& app) { return sent(app, "queued"); });
    test.until("the composer is ready", [](const App& app) { return !app.ctx.composer.is_busy(); });
    CHECK_FALSE(role_of(*test.app).has_value());
}

TEST_CASE("workflows: a prompt sent while an idle session switches waits for the switch") {
    RoleApp test(DEEP, true);
    test.session("hello");
    auto switch_ = test.app->command(loa::ui::shell::palette::CommandId("sessions.role.DEEP"));
    test.prompt("during");
    CHECK_MESSAGE(!prompted(test, "during"), "sent before the switch ended");
    CHECK(test.app->ctx.composer.is_busy());
    test.run(std::move(switch_));
    test.until("the held prompt goes out with the role note",
               [](const App& app) { return sent(app, "The active model role is now `DEEP`.\n\nduring"); });
    CHECK_FALSE(test.app->ctx.composer.is_busy());
}

TEST_CASE("workflows: the role note stays with the session that switched") {
    RoleApp test(DEEP, true);
    const auto first = test.session("hello");
    test.command("sessions.role.DEEP");
    test.until("role switched", [](const App& app) { return role_of(app) == "DEEP"; });
    test.command("session.new");
    const auto second = test.session("other");
    CHECK(first != second);
    open(test, first);
    test.prompt("back");
    test.until("the first session answers", [](const App& app) { return sent(app, "The active model role is now `DEEP`.\n\nback"); });
    const auto seen = test.harness.seen();
    CHECK(prompted_exactly(test, "other"));
    CHECK(std::ranges::count_if(seen.prompts, [](const auto& p) { return p.find("The active model role") != std::string::npos; }) == 1);
}

TEST_CASE("workflows: a resumed session is told the role its DOM records") {
    RoleApp test(DEEP, true);
    const auto id = test.session("hello");
    test.command("sessions.role.DEEP");
    test.until("role switched", [](const App& app) { return role_of(app) == "DEEP"; });
    test.reopen();
    open(test, id);
    test.prompt("again");
    test.until("the resumed session answers", [](const App& app) {
        return sent(app, "again") || sent(app, "The active model role is now `DEEP`.\n\nagain");
    });
    const auto seen = test.harness.seen();
    CHECK(seen.resumes == 1);
    REQUIRE_FALSE(seen.configs.empty());
    const auto& config = seen.configs.back();
    CHECK(config.session_id == id);
    CHECK(config.instructions == std::optional<std::string>(NOTE_FOR));
}

TEST_CASE("workflows: a refused thinking level still records the role") {
    RoleApp test(DEEP, false);
    test.session("hello");
    test.command("sessions.role.DEEP");
    test.until("role recorded", [](const App& app) { return role_of(app) == "DEEP"; });
    CHECK(test.harness.seen().models == std::vector<std::string>{"provider/deep"});
    CHECK_MESSAGE(test.notice().find("high thinking wasn't applied") != std::string::npos, test.notice());
}

TEST_CASE("workflows: role commands follow config changes") {
    RoleApp test(DEEP, true);
    test.session("hello");
    auto has = [&](std::string_view title) {
        const auto titles = test.palette_titles();
        return std::ranges::find(titles, title) != titles.end();
    };
    CHECK(has("Model role: DEEP (provider/deep:high)"));
    write_file(test.dir.path() / "omp" / "config.yml", "modelRoles:\n  DEEP: provider/deep:high\n  STUDY: provider/deep\n");
    CHECK(has("Model role: STUDY (provider/deep)"));
    test.prompt("/role");
    CHECK(test.notice() == "Name a model role: /role <DEEP|STUDY>");
}

TEST_CASE("workflows: commands edit and use every workflow") {
    WorkflowsApp test;
    test.intent(shown::intent::Close{});
    std::vector<std::string> titles;
    for (const auto& row : test.area().commands(test.app->ctx)) titles.push_back(row.title);
    for (const auto* title : {"New workflow", "Edit workflow: DEEP", "Edit workflow: default", "Use workflow: DEEP"})
        CHECK(std::ranges::find(titles, title) != titles.end());
    test.command("workflows.edit.DEEP");
    CHECK(test.app->ctx.screen() == area_id::WORKFLOWS);
    CHECK(test.area().screen().selected() == std::optional<std::string_view>("DEEP"));
    test.command("workflows.edit.MISSING");
    CHECK(test.notice() == "No workflow MISSING");
    CHECK_FALSE(test.area().screen().selected().has_value());
    test.command("workflows.new");
    CHECK_FALSE(test.area().screen().selected().has_value());
}

TEST_CASE("workflows: another models page is forwarded to the models area") {
    WorkflowsApp test;
    test.send(wf::State::message(wf::msg::ShowPage{wf::Page::Settings}));
    CHECK(test.app->ctx.screen() == area_id::MODELS);
    // The models screen's Workflows page is drawn by this area.
    test.send(area_message(area_id::MODELS, to::models::Show{wf::Page::Workflows}));
    CHECK(test.app->ctx.screen() == area_id::WORKFLOWS);
}
