#include <doctest/doctest.h>

#include "loa/settings/models.hpp"
#include "support.hpp"

using namespace loa::settings;
using namespace loa::settings::omp;

namespace {
const Validator accept{[](std::string, auto) { return loa::Result<>{}; }, [](std::string) { return loa::Result<>{}; }};

const std::string HAND = "## Review Mode\n\nWhen the active model role is `REVIEW`, be strict.\n";

struct Files {
    TempDir dir;
    OmpFiles files{dir.path};
    Files(const std::string& rules) {
        dir.write("config.yml", "modelRoles:\n  default: a/b\n  REVIEW: c/d\n");
        if (!rules.empty()) dir.write("RULES.md", rules);
    }
    std::vector<Workflow> load() { return load_workflows(files).value().first; }
};
} // namespace

TEST_CASE("workflow edits") {
    struct Case {
        const char* name;
        std::string rules;
        std::function<loa::Result<>(Files&)> run;
        std::vector<std::string> roles; // after the edit
        std::string rules_has;          // substring of RULES.md after the edit
    };
    const Case cases[] = {
        {"create managed copies default models", "# Mine\n",
         [](Files& f) {
             Rules r{.kind = Rules::Kind::Managed, .name = "Deep Research", .allowed = {"scout"}, .notes = "Be thorough.",
                     .description = "Big questions", .routing = {{"scout", "finds sources"}}, .steps = {"plan", "search"}};
             auto snap = load_workflows(f.files).value().second;
             return save_workflow(f.files, {role_for("Deep Research").value(), {}, r}, std::nullopt, snap, accept);
         },
         {"default", "REVIEW", "DEEP_RESEARCH"}, "# Mine\n\n<!-- omp-gui:workflow DEEP_RESEARCH -->\n## Deep Research Mode"},
        {"rename hand-written", HAND,
         [](Files& f) {
             auto [wfs, snap] = load_workflows(f.files).value();
             auto w = wfs.at(1);
             CHECK(w.rules.kind == Rules::Kind::HandWritten);
             w.role = "AUDIT";
             return save_workflow(f.files, w, "REVIEW", snap, accept);
         },
         {"default", "AUDIT"}, "role is `AUDIT`"},
        {"remove", HAND,
         [](Files& f) { return remove_workflow(f.files, "REVIEW", load_workflows(f.files).value().second, accept); }, {"default"}, ""},
        {"default is reserved", "",
         [](Files& f) { return remove_workflow(f.files, "default", load_workflows(f.files).value().second, accept); }, {"default", "REVIEW"}, ""},
        {"changed on disk", "",
         [](Files& f) {
             auto snap = load_workflows(f.files).value().second;
             f.dir.write("RULES.md", "edited elsewhere\n");
             return remove_workflow(f.files, "REVIEW", snap, accept);
         },
         {"default", "REVIEW"}, "edited elsewhere"},
        {"omp rejects", "",
         [](Files& f) {
             Validator no{[](std::string, auto) { return loa::fail(loa::Errc::rejected, "no"); }, {}};
             return remove_workflow(f.files, "REVIEW", load_workflows(f.files).value().second, no);
         },
         {"default", "REVIEW"}, ""},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            Files f(c.rules);
            auto r = c.run(f);
            std::vector<std::string> roles;
            for (const auto& w : f.load()) roles.push_back(w.role);
            CHECK(roles == c.roles);
            CHECK(f.dir.read("RULES.md").find(c.rules_has) != std::string::npos);
            CHECK(bool(r) == (std::string(c.name).find("create") == 0 || std::string(c.name).find("rename") == 0 || std::string(c.name) == "remove"));
        }
    }
}

TEST_CASE("managed sections round trip and malformed markers") {
    Files f("");
    Rules r{.kind = Rules::Kind::Managed, .name = "Fast", .disallowed = {"slowpoke"}, .blocks = {{"Style", "Short."}}};
    auto snap = load_workflows(f.files).value().second;
    REQUIRE(save_workflow(f.files, {"FAST", {Selector::parse("x/y").value()}, r}, std::nullopt, snap, accept));
    auto loaded = f.load();
    REQUIRE(loaded.size() == 3);
    CHECK(loaded[2].rules == r);
    CHECK(loaded[2].models.at(0).name == "x/y");

    f.dir.write("RULES.md", "<!-- omp-gui:workflow X -->\nno end\n");
    CHECK_FALSE(load_workflows(f.files));
}
