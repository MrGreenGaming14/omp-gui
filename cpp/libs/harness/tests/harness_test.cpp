#include <doctest/doctest.h>

#include <atomic>

#include "loa/harness/harness.hpp"
#include "loa/runtime/tempfile.hpp"

using namespace loa;
using namespace loa::harness;
namespace fs = std::filesystem;
using contracts::SessionState;

namespace {

const fs::path FIXTURES = LOA_HARNESS_FIXTURES;

// A scripted harness: `sh` echoes each line back. A prompt opens a turn; its echo ends it unless
// the text is "hold". `crash` makes the child exit.
struct Scripted {
    std::atomic<bool> turn{false};
    core::NodeId root;
};

Harness scripted_row(std::shared_ptr<Scripted> s) {
    Harness h;
    h.meta = {"scripted", "Scripted", "", "sh", {}};
    h.dialect = [s] {
        Dialect d;
        d.launch = [](const contracts::SessionConfig&, contracts::Mode, const core::Dom&) -> Result<contracts::Launch> {
            return contracts::Launch{{.program = "/bin/sh", .args = {"-c", "while read l; do [ \"$l\" = '\"crash\"' ] && exit 3; echo \"$l\"; done"}},
                                     contracts::Wire::json_lines};
        };
        d.open = [s](Engine& e, contracts::Mode, const core::Dom&) -> Result<> {
            auto root = e.writer().insert(core::NodeId::DOCUMENT, core::ElementKind::Session,
                                          {{"id", "s"}, {"harness", "scripted"}, {"node", "n"}, {"created", 1}});
            if (!root) return std::unexpected(root.error());
            s->root = *root;
            return {};
        };
        d.send = [s](Engine& e, const contracts::Command& c) -> Result<> {
            const auto& p = std::get<contracts::Prompt>(c);
            s->turn = true;
            return e.write(Json(p.text));
        };
        d.decode = [s](Engine&, Json frame) {
            if (frame.as_string() && *frame.as_string() != "hold") s->turn = false;
        };
        d.closed = [s](Engine&, const Error&) { s->turn = false; };
        d.state = [s] { return s->turn ? SessionState::Running : SessionState::Idle; };
        d.caps = {.interrupt = false};
        return d;
    };
    return h;
}

} // namespace

TEST_CASE("catalog rows") {
    struct Case {
        std::string_view id;
        bool account, native, sessions_import;
    };
    const Case cases[] = {{"omp", true, true, true},       {"claude-code", true, true, true}, {"codex", true, true, true},
                          {"opencode", true, true, false}, {"acp", true, false, false},     {"omp2", false, false, false}};
    REQUIRE(catalog().size() == std::size(cases));
    for (const auto& c : cases) {
        CAPTURE(c.id);
        const Harness* h = find(c.id);
        REQUIRE(h);
        CHECK(!h->meta.label.empty());
        CHECK(h->dialect().launch);
        CHECK(static_cast<bool>(h->account) == c.account);
        CHECK(h->native.has_value() == c.native);
        if (h->native) CHECK(static_cast<bool>(h->native->list) == c.sessions_import);
    }
    CHECK(find("omp")->meta.traits.approval_modes.size() == 4);
    CHECK_FALSE(find("nope"));
}

TEST_CASE("engine lifecycle over a scripted child") {
    auto s = std::make_shared<Scripted>();
    const Harness h = scripted_row(s);
    core::MemorySink sink;
    auto e = Engine::start(h, {}, contracts::Mode::start, sink).value();
    struct Case {
        const char* name;
        contracts::Command command;
        Errc error; // unknown: ok
        SessionState after;
    };
    const Case cases[] = {
        {"turn", contracts::Prompt{"go", {}, ""}, Errc::unknown, SessionState::Idle},
        {"unsupported op", contracts::Interrupt{}, Errc::unsupported, SessionState::Idle},
        {"held turn", contracts::Prompt{"hold", {}, ""}, Errc::unknown, SessionState::Running},
        {"busy", contracts::Prompt{"again", {}, ""}, Errc::busy, SessionState::Running},
    };
    for (const auto& c : cases) {
        CAPTURE(c.name);
        auto r = e->send(c.command);
        CHECK(r.has_value() == (c.error == Errc::unknown));
        if (!r) CHECK(r.error().code == c.error);
        if (c.after == SessionState::Idle) CHECK(e->wait_idle(ms(5000)));
        else CHECK(e->wait_idle(ms(200)).error().code == Errc::timeout);
        CHECK(e->state() == c.after);
    }
    REQUIRE(e->write(Json("crash")));
    CHECK(e->wait_idle(ms(5000)).error().code == Errc::closed);
    CHECK(e->send(contracts::Prompt{"x", {}, ""}).error().code == Errc::closed);
    CHECK(sink.dom().root()->str_attr("harness") == "scripted");
}

TEST_CASE("native import/export round trips") {
    struct Case {
        std::string_view harness;
        fs::path file;
        const char* out;
    };
    const Case cases[] = {
        {"omp", FIXTURES / "omp/native/v1.jsonl", "out.jsonl"},
        {"omp", FIXTURES / "omp/native/branches.jsonl", "out.jsonl"},
        {"codex", FIXTURES / "codex/rollout-basic.jsonl", "rollout-out.jsonl"},
        {"claude-code", FIXTURES / "claude/native/11111111-2222-4333-8444-555555555555.jsonl", "out.jsonl"},
        {"opencode", FIXTURES / "opencode/native.json", "out.json"},
    };
    for (const auto& c : cases) {
        CAPTURE(c.file);
        const auto& native = *find(c.harness)->native;
        core::MemorySink first;
        REQUIRE(native.import(c.file, first));
        const auto dom = first.dom();
        CHECK(dom.root());
        CHECK(native_harness_of(c.file) == c.harness);
        auto tmp = runtime::TempDir::create().value();
        REQUIRE(native.export_(dom, tmp.path() / c.out));
        core::MemorySink second;
        REQUIRE(native.import(tmp.path() / c.out, second));
        CHECK(second.dom().size() == dom.size());
    }
}
