// `SqliteAudit` and `MemoryAudit` filter alike; `remote_audit` rows read back as written.

#include <doctest/doctest.h>

#include <filesystem>

#include "loa/remote/audit.hpp"
#include "loa/runtime/tempfile.hpp"
#include "sshd.hpp"

using namespace loa::remote;
using std::chrono::milliseconds;
using std::chrono::seconds;

namespace {

struct Row {
    const char* host;
    const char* session;
    Action action;
    const char* target;
    Outcome outcome;
    const char* detail;
};

const Row ROWS[] = {
    {"db", "s1", Action::write, "/etc/app.conf", Outcome::ok, "12 bytes"},
    {"db", "s2", Action::command, "rm -rf /", Outcome::refused, "blocked by policy"},
    {"web", "s1", Action::terminal, "", Outcome::denied, "user declined"},
    {"web", "s1", Action::read, "/var/log/na\xC3\xAFve \xE2\x9C\x93.log", Outcome::timed_out, ""},
};

} // namespace

TEST_CASE("both sinks filter the same and sqlite survives reopen") {
    const auto dir = *loa::runtime::TempDir::create();
    const auto path = dir.path() / "audit.db";
    const Time t0 = Time{} + seconds(1'700'000'000);
    MemoryAudit memory;
    const std::pair<const char*, Outcome> rows[] = {{"s1", Outcome::ok}, {"s2", Outcome::refused}, {"s1", Outcome::denied}};
    for (std::size_t i = 0; i < 3; ++i) {
        NewRecord row{t0 + seconds(i), "db", rows[i].first, Action::write, "/etc/app.conf", rows[i].second, ""};
        auto sqlite = SqliteAudit::open(path);
        REQUIRE(sqlite);
        REQUIRE((*sqlite)->record(row));
        REQUIRE(memory.record(row));
    }
    auto sqlite = SqliteAudit::open(path);
    REQUIRE(sqlite);
    for (const AuditSink* sink : {static_cast<const AuditSink*>(sqlite->get()), static_cast<const AuditSink*>(&memory)}) {
        AuditQuery by_session;
        by_session.session_id = "s1";
        const auto s1 = sink->query(by_session);
        REQUIRE(s1);
        REQUIRE(s1->size() == 2);
        CHECK((*s1)[0].outcome == Outcome::denied);
        CHECK((*s1)[0].at == t0 + seconds(2));
        CHECK((*s1)[1].outcome == Outcome::ok);
        CHECK((*s1)[1].at == t0);
        AuditQuery refused;
        refused.outcome = Outcome::refused;
        refused.since = t0 + seconds(1);
        CHECK(sink->query(refused)->at(0).session_id == "s2");
        AuditQuery page;
        page.before_id = (*s1)[0].id;
        page.limit = 1;
        CHECK(sink->query(page)->at(0).session_id == "s2");
        CHECK((*sink->last())->id == (*s1)[0].id);
    }
}

TEST_CASE("remote_audit rows written here read back identically after reopen") {
    const auto dir = *loa::runtime::TempDir::create();
    const auto path = dir.path() / "audit.db";
    const Time t0 = Time{} + milliseconds(1'700'000'000'123);
    {
        auto audit = SqliteAudit::open(path);
        REQUIRE(audit);
        for (std::size_t i = 0; i < std::size(ROWS); ++i) {
            const auto& g = ROWS[i];
            const auto id = (*audit)->record(NewRecord{t0 + milliseconds(i * 1001), g.host, g.session, g.action, g.target, g.outcome, g.detail});
            REQUIRE(id);
            CHECK(*id == static_cast<std::int64_t>(i) + 1);
        }
    }
    auto audit = SqliteAudit::open(path);
    REQUIRE(audit);
    const auto rows = (*audit)->query({});
    REQUIRE(rows);
    REQUIRE(rows->size() == 4);
    for (std::size_t i = 0; i < 4; ++i) {
        const auto& got = (*rows)[3 - i];
        const auto& g = ROWS[i];
        CHECK(got == AuditRecord{static_cast<std::int64_t>(i) + 1, t0 + milliseconds(i * 1001), g.host, g.session, g.action, g.target, g.outcome,
                                 g.detail});
    }
    // Appending keeps the ids going.
    CHECK(*(*audit)->record(NewRecord{t0, "db", "s3", Action::list, "/", Outcome::ok, "0 entries"}) == 5);
}

TEST_CASE("actions and outcomes keep their Rust names") {
    CHECK(to_string(Action::command) == "command");
    CHECK(parse_action("terminal") == Action::terminal);
    CHECK_FALSE(parse_action("Command"));
    CHECK(to_string(Outcome::timed_out) == "timed_out");
    CHECK(parse_outcome("cancelled") == Outcome::cancelled);
    CHECK(mutates(Action::terminal));
    CHECK_FALSE(mutates(Action::list));
}
