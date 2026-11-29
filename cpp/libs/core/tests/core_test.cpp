#include <doctest/doctest.h>

#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>

#include "loa/core/rewind.hpp"
#include "loa/core/testkit.hpp"
#include "loa/core/xml.hpp"

using namespace loa::core;
using testkit::DomFixture;

namespace {

constexpr NodeId TURN{2};
constexpr NodeId MSG{3};

// Session 1 > turn 2 > user message 3 "hi".
Dom seeded() {
    auto f = DomFixture::new_session();
    f.message(Role::User, "hi");
    return f.build();
}

std::string a(std::string_view s) { return std::string(s); }

} // namespace

TEST_CASE("patch sequences -> DOM") {
    struct Case {
        const char* name;
        std::function<Patch(const Dom&)> patch;
        const char* error; // expected message fragment, nullptr for success
    };
    const std::vector<Case> cases = {
        {"append", [](const Dom& d) { return d.prepare(Draft::append(MSG, " there"), 0); }, nullptr},
        {"set text", [](const Dom& d) { return d.prepare(Draft::set_text(MSG, "new"), 0); }, nullptr},
        {"clear text", [](const Dom& d) { return d.prepare(Draft::clear(MSG, a(TEXT)), 0); }, nullptr},
        {"insert at 0",
         [](const Dom& d) {
             return d.prepare(Draft::insert_at(TURN, 0, ElementKind::Message, {{a(attr::ROLE), Role::System}}), 0);
         },
         nullptr},
        {"index past end",
         [](const Dom& d) {
             return d.prepare(Draft::insert_at(TURN, 9, ElementKind::Message, {{a(attr::ROLE), Role::User}}), 0);
         },
         "is past the children"},
        {"x- attribute", [](const Dom& d) { return d.prepare(Draft::set(MSG, "x-uuid", "abc"), 0); }, nullptr},
        {"ext keeps any attr",
         [](const Dom& d) {
             return d.prepare(Draft::insert(MSG, ElementKind::Ext,
                                            {{a(attr::HARNESS), "c"}, {"any", Value::Bytes{1}}}, "{}"),
                              0);
         },
         nullptr},
        {"remove subtree", [](const Dom& d) { return d.prepare(Draft::remove(TURN), 0); }, nullptr},
        {"seq gap", [](const Dom& d) { return Patch{d.seq() + 2, TURN, 0, op::Remove{}}; }, "expects"},
        {"missing node", [](const Dom& d) { return d.prepare(Draft::append(NodeId{99}, "x"), 0); }, "doesn't exist"},
        {"second root",
         [](const Dom& d) { return d.prepare(Draft::insert(NodeId::DOCUMENT, ElementKind::Session), 0); }, "already has a root"},
        {"id reused",
         [](const Dom& d) {
             auto p = d.prepare(Draft::insert(TURN, ElementKind::Todo), 0);
             p.node = MSG;
             return p;
         },
         "was used before"},
        {"bad parent", [](const Dom& d) { return d.prepare(Draft::insert(NodeId{1}, ElementKind::Input), 0); }, "<input> can't sit under <session>"},
        {"missing required", [](const Dom& d) { return d.prepare(Draft::insert(TURN, ElementKind::Message), 0); },
         "requires attribute `role`"},
        {"bad enum", [](const Dom& d) { return d.prepare(Draft::set(MSG, a(attr::ROLE), "robot"), 0); }, "doesn't allow `robot`"},
        {"bad type", [](const Dom& d) { return d.prepare(Draft::set(TURN, a(attr::STARTED), "yesterday"), 0); },
         "expects Int, got Str"},
        {"unknown attr", [](const Dom& d) { return d.prepare(Draft::set(TURN, "colour", "red"), 0); }, "has no attribute `colour`"},
        {"clear required", [](const Dom& d) { return d.prepare(Draft::clear(MSG, a(attr::ROLE)), 0); }, "requires attribute"},
        {"text takes a string", [](const Dom& d) { return d.prepare(Draft::set(MSG, a(TEXT), 1), 0); }, "takes a string"},
    };
    for (const auto& c : cases) {
        CAPTURE(c.name);
        Dom dom = seeded();
        const Dom before = dom;
        const Patch patch = c.patch(dom);
        const auto checked = dom.check(patch);
        const auto applied = dom.apply(patch);
        CHECK(checked == applied);
        if (!c.error) {
            REQUIRE(applied.has_value());
            CHECK(dom.seq() == before.seq() + 1);
        } else {
            REQUIRE_FALSE(applied.has_value());
            CHECK(applied.error().msg.find(c.error) != std::string::npos);
            CHECK(dom == before);
        }
    }
    // A removed id is never handed out again, and remove takes the subtree.
    Dom dom = seeded();
    REQUIRE(dom.commit(Draft::remove(TURN), 0));
    CHECK(dom.size() == 1);
    CHECK_FALSE(dom.contains(MSG));
    CHECK(dom.prepare(Draft::insert(NodeId{1}, ElementKind::Turn), 0).node > MSG);
}

TEST_CASE("from_parts and MemorySink round trip") {
    const Dom dom = seeded();
    std::vector<Node> nodes;
    for (const Node& n : dom.iter()) nodes.push_back(n);
    CHECK(Dom::from_parts(nodes, dom.next_id(), dom.seq()).value() == dom);
    CHECK(Dom::from_parts(nodes, MSG, 0).error().code == loa::Errc::corrupt);
    auto detached = nodes;
    detached[1].children.clear();
    CHECK(Dom::from_parts(detached, dom.next_id(), 0).error().msg.find("unreachable") != std::string::npos);

    MemorySink sink;
    const DomWriter w = DomWriter(sink).at(7);
    auto s = w.insert(NodeId::DOCUMENT, ElementKind::Session,
                      {{a(attr::ID), "s"}, {a(attr::HARNESS), "h"}, {a(attr::NODE), "k"}, {a(attr::CREATED), 1}});
    const NodeId turn = w.insert(s.value(), ElementKind::Turn, {{a(attr::STATUS), TurnStatus::Running}}).value();
    REQUIRE(w.close(turn, TurnStatus::Done));
    CHECK_FALSE(w.append(NodeId{77}, "x"));
    Dom replayed;
    for (const Patch& p : sink.patches()) REQUIRE(replayed.apply(p));
    CHECK(replayed == sink.dom());
    CHECK(sink.dom().get(turn)->int_attr(attr::ENDED) == 7);
}

TEST_CASE("xml render") {
    auto f = DomFixture::new_session();
    f.message(Role::User, "hi").call("bash", {{"x-n", 1.0}}).decision(DecisionKind::Question);
    const NodeId d = f.last;
    f.commit(Draft::set(d, a(attr::OPTIONS), std::vector<std::string>{"Yes", "It's \\ fine"}));
    Attrs raw{{a(attr::HARNESS), "c"},
              {"raw", Value::Bytes{0x00, 0xff, 'h', 'i'}},
              {"weird name", "a"},
              {"_xA", "b"},
              {"x-l", Value::List{Value(1), Value(Value::Bytes{1, 2})}}};
    f.add(f.session, ElementKind::Ext, std::move(raw), "a < b && \"d\"\r");
    const std::string expected = R"(<?xml version="1.0" encoding="UTF-8"?>
<!-- loa session dom: schema 1, seq 7, next nid 7 -->
<session nid="1" created.int="1" harness="omp" id="s1" node="k">
  <turn nid="2">
    <message nid="3" role="user">hi</message>
    <call nid="4" tool="bash" x-n.float="1.0">
      <decision nid="5" kind="question" options.list="['Yes', 'It\'s \\ fine']"/>
    </call>
  </turn>
  <ext nid="6" _x005F_xA="b" harness="c" raw.bytes="AP9oaQ==" weird_x0020_name="a" x-l.list="[1, bytes(AQI=)]">a &lt; b &amp;&amp; "d"&#x0D;</ext>
</session>
)";
    CHECK(xml::to_string(f.dom) == expected);

    // Rust `{:?}` float forms the golden doesn't reach.
    auto g = DomFixture::new_session();
    g.commit(Draft::set(g.session, "x-f", Value::List{1e16, 1.5e-5, 0.25, -0.0}));
    CHECK(xml::to_string(g.dom).find(R"(x-f.list="[1e16, 1.5e-5, 0.25, -0.0]")") != std::string::npos);
}

TEST_CASE("rewind") {
    auto running = [](DomFixture& f) {
        f.turn();
        const NodeId turn = f.last;
        f.commit(Draft::set(turn, a(attr::STATUS), TurnStatus::Running));
        f.call("bash", {{a(attr::STATUS), CallStatus::Running}});
        return std::pair{turn, f.last};
    };
    {
        // Rewinding past running work cancels it (deepest first) and removes it.
        auto f = DomFixture::new_session();
        const Dom target = f.build();
        auto [turn, call] = running(f);
        f.commit(Draft::set(f.session, a(attr::MODEL), "m2"));
        const auto plan = rewind::plan(f.dom, target);
        CHECK(plan.cancel == std::vector{call, turn});
        CHECK(plan.resume.empty());
        CHECK(plan.apply ==
              rewind::Apply(rewind::Drafts{{Draft::remove(turn), Draft::clear(f.session, a(attr::MODEL))}}));
    }
    {
        // Rewinding into unfinished work resumes it; grown text replays as an append.
        auto f = DomFixture::new_session();
        auto [turn, call] = running(f);
        f.commit(Draft::set_text(call, "Hel"));
        const Dom target = f.build();
        f.commit(Draft::append(call, "lo")).commit(Draft::set(call, a(attr::STATUS), CallStatus::Done));
        f.commit(Draft::set(turn, a(attr::STATUS), TurnStatus::Done));
        const auto plan = rewind::plan(f.dom, target);
        CHECK(plan.cancel.empty());
        CHECK(plan.resume == std::vector{turn, call});
        const auto& drafts = std::get<rewind::Drafts>(plan.apply).drafts;
        for (const Draft& d : drafts) f.commit(d);
        CHECK(rewind::drafts(f.dom, target).value().empty());
    }
    {
        // Restoring removed nodes needs a fork at the target's position.
        auto f = DomFixture::new_session();
        auto [turn, call] = running(f);
        const Dom target = f.build();
        f.commit(Draft::remove(turn));
        const auto fork = std::get<rewind::Fork>(rewind::plan(f.dom, target).apply);
        CHECK(fork.seq == target.seq());
        CHECK(fork.why.find(std::to_string(turn.value)) != std::string::npos);
    }
    {
        // An <ext> attribute named `#text` that changed can't be set back.
        auto f = DomFixture::new_session();
        const NodeId ext = f.add(f.session, ElementKind::Ext, {{a(attr::HARNESS), "c"}, {a(TEXT), "x"}});
        const Dom with = f.build();
        std::vector<Node> nodes;
        for (const Node& n : with.iter()) nodes.push_back(n);
        nodes[1].attrs.insert_or_assign(a(TEXT), Value("y"));
        const Dom other = Dom::from_parts(nodes, with.next_id(), with.seq()).value();
        CHECK(rewind::drafts(with, other).error().msg.find(std::to_string(ext.value)) != std::string::npos);
    }
}

namespace {
// Port of `loa_util::Semantic`, the enum the Rust str_enum test runs over.
enum class Semantic : std::uint8_t { Ok, Warn, Error, Muted, Busy, Accent, Neutral };
} // namespace
template <>
struct loa::core::StrEnum<Semantic> {
    static constexpr auto values =
        std::to_array<std::string_view>({"ok", "warn", "error", "muted", "busy", "accent", "neutral"});
};

TEST_CASE("str enum: variants round trip through every form") {
    const auto every = all<Semantic>();
    CHECK(every.size() == 7);
    for (std::size_t i = 0; i < every.size(); ++i) {
        const auto v = every[i];
        CHECK(static_cast<std::size_t>(v) == i);
        CHECK(as_str(v) == StrEnum<Semantic>::values[i]);
        CHECK(parse<Semantic>(std::string(as_str(v))) == v);
        const Value value(v);
        CHECK(value.as_str() == as_str(v));
    }
    CHECK_FALSE(parse<Semantic>("Ok"));
    CHECK_FALSE(parse<Semantic>("nope"));
    for (auto v : all<TodoState>()) CHECK(parse<TodoState>(as_str(v)) == v);
}
