// Byte-exact checks against Rust goldens in `cpp/tests/golden/remote`: the `remote_audit` schema as SQLite stores it
// for a C++-created database, and the lines `KnownHosts::add` appends (`cpp/tests/format_golden_gen`).

#include <doctest/doctest.h>

#include <sqlite3.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <vector>

#include "loa/remote/audit.hpp"
#include "loa/remote/known_hosts.hpp"
#include "loa/runtime/tempfile.hpp"
#include "sshd.hpp"

using namespace loa::remote;
namespace fs = std::filesystem;

namespace {

const fs::path GOLDEN = fs::path(LOA_GOLDEN_DIR) / "remote";

using Row = std::tuple<std::string, std::string, std::string, std::string>;

// Every `sqlite_master` row but `rootpage`, in creation order.
std::vector<Row> master(sqlite3* db) {
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(db, "SELECT type, name, tbl_name, coalesce(sql, '') FROM sqlite_master ORDER BY rowid", -1, &st,
                               nullptr) == SQLITE_OK);
    std::vector<Row> rows;
    const auto text = [&](int i) { return std::string(reinterpret_cast<const char*>(sqlite3_column_text(st, i))); };
    while (sqlite3_step(st) == SQLITE_ROW) rows.emplace_back(text(0), text(1), text(2), text(3));
    sqlite3_finalize(st);
    return rows;
}

} // namespace

TEST_CASE("format: a remote_audit database created here stores the Rust schema statements") {
    sqlite3* rust = nullptr;
    REQUIRE(sqlite3_open(":memory:", &rust) == SQLITE_OK);
    const auto schema = test::slurp(GOLDEN / "remote_audit.sql");
    REQUIRE(sqlite3_exec(rust, schema.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    const auto expected = master(rust);
    sqlite3_close(rust);
    REQUIRE(expected.size() == 4); // table, sqlite_sequence, two indexes

    const auto dir = *loa::runtime::TempDir::create();
    const auto path = dir.path() / "audit.db";
    REQUIRE(SqliteAudit::open(path));
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    CHECK(master(db) == expected);
    sqlite3_close(db);
}

TEST_CASE("format: known_hosts lines appended here match the Rust KnownHosts::add bytes") {
    const auto key = [](const char* name) {
        auto parsed = PublicKey::from_openssh(test::slurp(GOLDEN / name));
        REQUIRE(parsed);
        return *parsed;
    };
    const auto a = key("known_hosts.a.pub"), b = key("known_hosts.b.pub");
    CHECK(a.to_openssh() + "\n" == test::slurp(GOLDEN / "known_hosts.a.pub"));
    CHECK(b.to_openssh() + "\n" == test::slurp(GOLDEN / "known_hosts.b.pub"));

    const auto dir = *loa::runtime::TempDir::create();
    const auto file = dir.path() / "kh";
    fs::copy_file(GOLDEN / "known_hosts.before", file);
    const KnownHosts kh({file}, file);
    REQUIRE(kh.add("10.0.0.5", 2200, a));
    REQUIRE(kh.add("h", 22, b));
    REQUIRE(kh.add("::1", 2222, a));
    REQUIRE(kh.add("Web.Example", 22, b));
    CHECK(test::slurp(file) == test::slurp(GOLDEN / "known_hosts.after"));
    // Read back, every appended entry is trusted for its own host.
    CHECK(kh.check("::1", 2222, a)->kind == HostKeyStatus::Kind::trusted);
    CHECK(kh.check("web.example", 22, b)->kind == HostKeyStatus::Kind::trusted);
}
