#include <doctest/doctest.h>

#include <array>
#include <functional>

#include "loa/runtime/db.hpp"
#include "loa/runtime/fs.hpp"

using namespace loa::runtime;
using loa::Errc;

namespace {
constexpr std::array<std::string_view, 2> steps = {
    "CREATE TABLE t (k TEXT PRIMARY KEY, v INTEGER)",
    "ALTER TABLE t ADD COLUMN b BLOB",
};
} // namespace

TEST_CASE("Db") {
    auto db = Db::open(":memory:");
    REQUIRE(db);
    REQUIRE(db->migrate(steps));
    REQUIRE(db->exec("INSERT INTO t (k, v) VALUES (?1, ?2)", {std::string_view("a"), std::int64_t{1}}));

    struct Case {
        const char* name;
        std::function<loa::Result<>()> act;
        std::optional<Errc> error;
        std::int64_t rows;
    };
    const Case cases[] = {
        {"insert", [&]() -> loa::Result<> { return db->exec("INSERT INTO t (k) VALUES ('b')").transform([](int) {}); }, {}, 2},
        {"constraint -> conflict", [&]() -> loa::Result<> { return db->exec("INSERT INTO t (k) VALUES ('a')").transform([](int) {}); },
         Errc::conflict, 1},
        {"rollback on error",
         [&] {
             return db->transaction([&]() -> loa::Result<> {
                 if (auto r = db->exec("INSERT INTO t (k) VALUES ('c')"); !r) return std::unexpected(r.error());
                 return loa::fail(Errc::cancelled, "stop");
             });
         },
         Errc::cancelled, 1},
        {"bad sql -> error", [&] { return db->script("NOT SQL"); }, Errc::unknown, 1},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto r = c.act();
            if (c.error) {
                REQUIRE_FALSE(r);
                if (*c.error != Errc::unknown) CHECK(r.error().code == *c.error);
            } else {
                CHECK(r);
            }
            std::int64_t rows = 0;
            REQUIRE(db->query("SELECT count(*) FROM t", {}, [&](const Row& row) { rows = row.integer(0); }));
            CHECK(rows == c.rows);
        }
    }
}

TEST_CASE("Db migrate versions") {
    auto dir = TempDir::create();
    REQUIRE(dir);
    const auto path = dir->path() / "x.db";
    {
        auto db = Db::open(path);
        REQUIRE(db);
        REQUIRE(db->migrate(steps));
        REQUIRE(db->migrate(steps)); // idempotent
    }
    auto db = Db::open(path);
    REQUIRE(db);
    auto older = db->migrate(std::span(steps).first(1));
    REQUIRE_FALSE(older);
    CHECK(older.error().code == Errc::corrupt);
}
