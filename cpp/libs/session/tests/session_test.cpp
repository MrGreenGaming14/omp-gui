#include <doctest/doctest.h>

#include <fstream>

#include "loa/core/testkit.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/session/session.hpp"

using namespace loa;
using namespace loa::session;
using core::Draft;
using core::NodeId;

namespace {

struct Fixture {
    runtime::TempDir tmp = runtime::TempDir::create().value();
    bus::Bus bus;
    Library lib{tmp.path(), bus, bus::NodeKey{{7}}};

    // Session `id` with two turns of one user message each.
    Writer seed(std::string_view id) {
        auto w = lib.create(id).value();
        core::DomWriter dw(*w);
        auto root = dw.insert(NodeId::DOCUMENT, core::ElementKind::Session,
                              {{"id", std::string(id)}, {"harness", "omp"}, {"node", "k"}, {"created", 1}})
                        .value();
        for (const char* text : {"first", "second"}) {
            auto turn = dw.insert(root, core::ElementKind::Turn).value();
            REQUIRE(dw.insert(turn, core::ElementKind::Message, {{"role", "user"}}, text));
        }
        return w;
    }
};

} // namespace

TEST_CASE("library lifecycle") {
    Fixture f;
    f.seed("a");
    contracts::SessionConfig config;
    struct Case {
        const char* name;
        std::function<Result<Branch>()> run;
        contracts::Mode mode;
        std::uint64_t dom_seq; // seq of the returned DOM (fork) or 0 (fresh)
        const char* seeded;    // in the new session's context
    };
    const Case cases[] = {
        {"native fork", [&] { return f.lib.fork("a", 3, "b", true, config); }, contracts::Mode::fork, 6, nullptr},
        {"seeded fork", [&] { return f.lib.fork("a", 5, "c", false, config); }, contracts::Mode::start, 0, "first"},
        {"compact", [&] { return f.lib.compact("a", "they said hi", "smol", "d", config); }, contracts::Mode::start, 0, "said hi"},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            config = {};
            auto branch = c.run().value();
            CHECK(branch.mode == c.mode);
            CHECK(branch.dom.seq() == c.dom_seq);
            if (c.mode == contracts::Mode::fork) CHECK(branch.dom.root()->str_attr("parent_session") == "a");
            else CHECK(config.parent_session == "a");
            if (c.seeded) CHECK(config.context->find(c.seeded) != std::string::npos);
        }
    }
    CHECK(f.lib.turn_seqs("a").value().size() == 2);
    CHECK(f.lib.before_turn("a", NodeId{5}).value().seq() == 3);
    CHECK(f.lib.through_turn("a", NodeId{2}).value().seq() == 3);
    CHECK(f.lib.truncate("a", 3).value()->seq() == 3);
    CHECK(f.lib.list().value().size() >= 2);
    REQUIRE(f.lib.remove("a"));
    CHECK_FALSE(f.lib.open("a"));
}

TEST_CASE("a seeded fork carries the history it continues") {
    Fixture f;
    f.seed("a");
    contracts::SessionConfig config;
    auto branch = f.lib.fork("a", 5, "c", false, config).value();
    REQUIRE(branch.history.root());
    core::DomWriter dw(*branch.writer);
    auto root = dw.insert(NodeId::DOCUMENT, core::ElementKind::Session, {{"id", "c"}, {"harness", "omp"}, {"node", "k"}, {"created", 1}}).value();
    REQUIRE(copy_history(branch.history, *branch.writer, root));
    const auto dom = branch.writer->with_dom([](const core::Dom& d) { return d; });
    const auto turns = dom.children_of_kind(root, core::ElementKind::Turn);
    REQUIRE(turns.size() == 2);
    CHECK(dom.children(turns[0]->id).front()->text == "first");
}

TEST_CASE("plan gate and plan review") {
    Fixture f;
    auto w = f.seed("p");
    auto& gate = *f.lib.plans;
    CHECK(gate.permit("p").error().code == Errc::unsupported);
    gate.enforce_through_approvals("p");
    auto permit = gate.permit("p").value();
    CHECK(gate.active("p"));
    const auto dom = w->with_dom([](const core::Dom& d) { return d; });
    const auto step = plan::begin(dom, *w).value();
    const auto decision = plan::submit(*w, NodeId{1}, step, "1. do it").value();
    std::vector<contracts::Command> sent;
    const Send send = [&](contracts::Command c) {
        sent.push_back(std::move(c));
        return Result<>{};
    };
    struct Case {
        plan::Verdict verdict;
        bool executes;
    };
    for (auto c : {Case{plan::Reject{"more"}, false}, Case{plan::Approve{}, true}}) {
        auto now = w->with_dom([](const core::Dom& d) { return d; });
        auto out = plan::answer(send, now, *w, decision, "me", c.verdict, std::move(permit)).value();
        CHECK(std::holds_alternative<plan::Execute>(out) == c.executes);
        if (auto* r = std::get_if<plan::Revise>(&out)) permit = std::move(r->permit);
    }
    CHECK(sent.size() == 1);
    CHECK_FALSE(gate.active("p"));
}

TEST_CASE("turn hooks") {
    auto tmp = runtime::TempDir::create().value();
    std::filesystem::create_directories(tmp.path() / ".omp/rules");
    std::ofstream(tmp.path() / ".omp/rules/a.md") << "always on";
    std::ofstream(tmp.path() / ".omp/rules/b.md") << "---\ndescription: \"when testing\"\n---\nbody";
    const auto rules = hooks::discover_rules(tmp.path(), tmp.path() / "home");
    REQUIRE(rules.size() == 2);
    CHECK(rules[0].always);
    CHECK(rules[1].description == "when testing");
    contracts::SessionConfig config;
    auto h = hooks::TurnHooks::start(config, hooks::rules_context(rules));
    CHECK(config.context->find("always on") != std::string::npos);
    struct Case {
        std::optional<std::string> rules;
        const char* note;
        const char* expected_prefix;
    };
    const Case cases[] = {{h.rules(), nullptr, "go"},
                          {h.rules(), "check tests", "[Advisor note"},
                          {std::string("new"), nullptr, "[The project rules changed]"}};
    for (const auto& c : cases) {
        if (c.note) h.advise(c.note);
        CHECK(h.before_turn(c.rules, "go").starts_with(c.expected_prefix));
    }
    CHECK_FALSE(hooks::advisor_note(" ok. "));
    CHECK(hooks::advisor_note("Run the tests.") == "Run the tests.");
}
