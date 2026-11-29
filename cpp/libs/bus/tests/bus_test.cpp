#include <doctest/doctest.h>

#include <fstream>
#include <functional>

#include "loa/bus/bus.hpp"
#include "loa/core/testkit.hpp"
#include "loa/runtime/tempfile.hpp"

using namespace loa;
using namespace loa::bus;
using core::Draft;
using core::NodeId;

namespace {

namespace fs = std::filesystem;

const NodeKey OWNER{{1}}, PEER{{2}};

// A session with a turn and a user message: patches 1..3.
core::Dom seeded() {
    auto f = core::testkit::DomFixture::new_session();
    f.message(core::Role::User, "hi");
    return f.build();
}

// Writes `dom`'s patches into a fresh journal at `dir` by replaying drafts.
void write_journal(const fs::path& dir, std::uint64_t patches) {
    auto j = Journal::create(dir, {.id = dir.filename().string()}).value();
    core::MemorySink sink;
    core::DomWriter w(sink);
    auto s = w.insert(NodeId::DOCUMENT, core::ElementKind::Session,
                      {{"id", "s"}, {"harness", "omp"}, {"node", "k"}, {"created", 1}});
    for (std::uint64_t i = 1; i < patches; ++i) (void)w.set(*s, "title", "t" + std::to_string(i));
    for (const auto& p : sink.patches()) REQUIRE(j.append(p));
}

void corrupt(const fs::path& file, std::function<void(std::string&)> edit) {
    std::ifstream in(file, std::ios::binary);
    std::string b((std::istreambuf_iterator<char>(in)), {});
    in.close();
    edit(b);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << b;
}

} // namespace

TEST_CASE("journal recovery matrix") {
    struct Case {
        const char* name;
        std::function<void(std::string&)> damage;
        Errc error;          // Errc::unknown: opens
        std::uint64_t seq;   // last seq after open
    };
    const Case cases[] = {
        {"clean", [](std::string&) {}, Errc::unknown, 4},
        {"torn tail", [](std::string& b) { b.resize(b.size() - 3); }, Errc::unknown, 3},
        {"torn header bytes", [](std::string& b) { b.append("\x05\x00", 2); }, Errc::unknown, 4},
        {"bad last crc", [](std::string& b) { b.back() ^= 1; }, Errc::unknown, 3},
        {"corrupt header", [](std::string& b) { b[0] = 'X'; }, Errc::corrupt, 0},
        {"wrong version", [](std::string& b) { b[8] = 9; }, Errc::corrupt, 0},
        {"damage before data", [](std::string& b) { b[b.size() - 45] ^= 1; }, Errc::corrupt, 0},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto tmp = runtime::TempDir::create().value();
            const auto dir = tmp.path() / "s1";
            write_journal(dir, 4);
            corrupt(dir / JOURNAL_FILE, c.damage);
            auto j = Journal::open(dir);
            if (c.error != Errc::unknown) {
                REQUIRE_FALSE(j);
                CHECK(j.error().code == c.error);
                continue;
            }
            REQUIRE(j);
            CHECK(j->last_seq() == c.seq);
            CHECK(j->load().value().seq() == c.seq);
            CHECK(Journal::inspect(dir).value().last_seq == c.seq);
        }
    }
}

TEST_CASE("journal lock, fork, truncate, snapshot, list") {
    auto tmp = runtime::TempDir::create().value();
    const auto dir = tmp.path() / "a";
    write_journal(dir, 5);
    auto j = Journal::open(dir).value();
    CHECK(Journal::open(dir).error().code == Errc::locked);
    CHECK(Journal::remove(dir).error().code == Errc::locked);
    CHECK(Journal::create(tmp.path() / "bad/id", {.id = "bad/id"}).error().code == Errc::invalid_argument);

    auto fork = j.fork(3, "b").value();
    CHECK(fork.meta().parent == "a");
    CHECK(fork.meta().forked_at == 3);
    const auto forked = fork.load().value();
    CHECK(forked.root()->str_attr("id") == "b");
    CHECK(forked.root()->str_attr("parent_session") == "a");
    CHECK(forked.root()->str_attr("title") == "t2");

    j.snapshot_every = 2;
    REQUIRE(j.snapshot(j.load().value()));
    REQUIRE(j.truncate(2));
    CHECK(j.last_seq() == 2);
    CHECK(Journal::read(dir).value().size() == 2);
    CHECK(Journal::read_dom(dir).value().root()->str_attr("title") == "t1");
    auto list = Journal::list(tmp.path()).value();
    REQUIRE(list.size() == 2);
    CHECK(list[1].parent == "a");
}

TEST_CASE("writer: subscribers, lag, coalescing, peers") {
    struct Case {
        const char* name;
        Policy policy;
        int appends;
        std::size_t events; // queued events after the appends
        bool lagged;
    };
    const Case cases[] = {
        {"every patch", Policy::every_patch(8), 3, 3, false},
        {"coalescing", Policy::coalescing(1), 3, 1, false},
        {"lagging", Policy::every_patch(2), 3, 2, true},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            SessionWriter w({"s1", OWNER, OWNER, seeded(), nullptr, {}});
            int woken = 0;
            auto [dom, sub] = w.subscribe(c.policy, [&] { ++woken; });
            for (int i = 0; i < c.appends; ++i) REQUIRE(w.commit_at(Draft::append(NodeId{3}, "x"), 1));
            CHECK(woken > 0);
            std::size_t got = 0;
            bool lagged = false;
            while (auto e = sub.try_recv()) {
                if (std::holds_alternative<event::Lagged>(*e)) lagged = true;
                else ++got;
                if (!lagged) REQUIRE(apply_to(std::move(*e), dom).value());
            }
            CHECK(got == c.events);
            CHECK(lagged == c.lagged);
            if (!lagged) CHECK(dom.get(NodeId{3})->text == "hixxx");
        }
    }
    Bus bus;
    bool allow = false;
    auto owner = bus.open({"s1", OWNER, OWNER, seeded(), nullptr,
                           [&](auto&&...) { return allow ? Result<>{} : fail(Errc::permission_denied, "no"); }})
                     .value();
    CHECK(bus.open({"s1", OWNER, OWNER, {}, nullptr, {}}).error().code == Errc::already_exists);
    CHECK(owner->request(PEER, {}, Draft::append(NodeId{3}, "!"), 1).error().code == Errc::permission_denied);
    allow = true;
    CHECK(owner->request(PEER, 1, Draft::append(NodeId{3}, "!"), 1).error().code == Errc::conflict);
    const auto patch = owner->request(PEER, 3, Draft::append(NodeId{3}, "!"), 1).value();
    SessionWriter mirror({"s1", OWNER, PEER, seeded(), nullptr, {}});
    CHECK(mirror.commit_at(Draft::append(NodeId{3}, "?"), 1).error().code == Errc::permission_denied);
    REQUIRE(mirror.replicate(decode_patch(encode_patch(patch)).value()));
    CHECK(mirror.with_dom([](const core::Dom& d) { return d == decode_dom(encode_dom(d)).value(); }));
    auto [_, sub] = owner->subscribe(Policy::every_patch(4));
    bus.close("s1");
    CHECK(owner->commit_at(Draft::append(NodeId{3}, "x"), 1).error().code == Errc::closed);
    CHECK(sub.ended());
}

TEST_CASE("journaled writer reopens to the same DOM") {
    auto tmp = runtime::TempDir::create().value();
    const auto dir = tmp.path() / "s1";
    core::Dom expected;
    {
        auto journal = std::make_unique<Journal>(Journal::create(dir, {.id = "s1"}).value());
        journal->snapshot_every = 3;
        SessionWriter w({"s1", OWNER, OWNER, {}, std::move(journal), {}});
        core::DomWriter dw(w);
        auto s = dw.insert(NodeId::DOCUMENT, core::ElementKind::Session,
                           {{"id", "s1"}, {"harness", "omp"}, {"node", "k"}, {"created", 1}});
        for (int i = 0; i < 7; ++i) REQUIRE(dw.set(*s, "title", "t" + std::to_string(i)));
        expected = w.with_dom([](const core::Dom& d) { return d; });
    }
    CHECK(Journal::read_dom(dir).value() == expected);
    CHECK(Journal::read_dom(dir, 2).value().root()->str_attr("title") == "t0");
}
