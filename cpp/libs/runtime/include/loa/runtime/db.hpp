#pragma once

// The one SQLite helper (link `loa::runtime_sqlite`). Every store opens its database with
// `Db::open` (WAL + pragmas), brings the schema up with `migrate` (PRAGMA user_version), and
// talks to it through `exec`/`query` with values bound to ?1..?N.
//
//   auto db = Db::open(dir / "grants.db");
//   if (!db) return std::unexpected(db.error());
//   static constexpr std::string_view schema[] = {"CREATE TABLE grant(id TEXT PRIMARY KEY, body BLOB)"};
//   if (auto ok = db->migrate(schema); !ok) return ok;
//   db->query("SELECT id FROM grant WHERE body IS NOT ?1", {nullptr}, [&](const Row& r) { ids.push_back(r.text(0)); });

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "loa/runtime/error.hpp"

struct sqlite3;
struct sqlite3_stmt;

namespace loa::runtime {

// A bound parameter. Text and blobs are copied by SQLite (`SQLITE_TRANSIENT`).
using Value = std::variant<std::nullptr_t, std::int64_t, std::string_view, std::span<const std::uint8_t>>;

enum class Step { row, done, error };

// A prepared statement; finalized on destruction.
class Statement {
  public:
    Statement() = default;
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    ~Statement();
    [[nodiscard]] bool prepare(sqlite3* db, std::string_view sql, std::span<const Value> binds);
    [[nodiscard]] Step step();
    [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_; }

  private:
    sqlite3_stmt* stmt_ = nullptr;
};

// The current row of a `query`; columns are 0-based.
class Row {
  public:
    explicit Row(sqlite3_stmt* s) : s_(s) {}
    [[nodiscard]] bool is_null(int i) const;
    [[nodiscard]] std::string text(int i) const;
    [[nodiscard]] std::optional<std::string> opt_text(int i) const { return is_null(i) ? std::nullopt : std::optional(text(i)); }
    [[nodiscard]] std::int64_t integer(int i) const;
    [[nodiscard]] std::optional<std::int64_t> opt_integer(int i) const {
        return is_null(i) ? std::nullopt : std::optional(integer(i));
    }
    [[nodiscard]] double real(int i) const;
    [[nodiscard]] std::vector<std::uint8_t> blob(int i) const;

  private:
    sqlite3_stmt* s_;
};

struct DbOptions {
    bool read_only = false;
    bool wal = true;          // journal_mode=WAL, synchronous=NORMAL
    bool foreign_keys = true; // foreign_keys=ON
    std::chrono::milliseconds busy_timeout{5000};
};

class Db {
  public:
    // Opens (creating parent directories and the file unless read-only) and applies the pragmas.
    // ":memory:" opens a private in-memory database.
    [[nodiscard]] static Result<Db> open(const std::filesystem::path& path, const DbOptions& options = {});

    Db(Db&& other) noexcept : db_(std::exchange(other.db_, nullptr)) {}
    Db& operator=(Db&& other) noexcept;
    Db(const Db&) = delete;
    Db& operator=(const Db&) = delete;
    ~Db();

    // Runs one statement to completion; the number of rows changed.
    [[nodiscard]] Result<int> exec(std::string_view sql, std::span<const Value> binds = {});
    [[nodiscard]] Result<int> exec(std::string_view sql, std::initializer_list<Value> binds) {
        return exec(sql, std::span<const Value>(binds.begin(), binds.size()));
    }
    // Runs several `;`-separated statements without parameters (schema scripts).
    [[nodiscard]] Result<> script(std::string_view sql);

    // Calls `each(const Row&)` per row. `each` returns void, bool (false stops early) or Result<>
    // (an error stops and is returned).
    template <class Each>
    [[nodiscard]] Result<> query(std::string_view sql, std::span<const Value> binds, Each&& each);
    template <class Each>
    [[nodiscard]] Result<> query(std::string_view sql, std::initializer_list<Value> binds, Each&& each) {
        return query(sql, std::span<const Value>(binds.begin(), binds.size()), std::forward<Each>(each));
    }

    // Brings the schema to `steps.size()`: step i runs (as a script) when user_version == i, then
    // user_version becomes i + 1, each in its own transaction. A newer on-disk version than the
    // code knows is `Errc::corrupt`.
    [[nodiscard]] Result<> migrate(std::span<const std::string_view> steps);

    // BEGIN IMMEDIATE; `body()` -> Result<>; COMMIT on success, ROLLBACK otherwise.
    template <class Body>
    [[nodiscard]] Result<> transaction(Body&& body);

    [[nodiscard]] std::int64_t last_insert_id() const noexcept;
    [[nodiscard]] int changes() const noexcept;
    [[nodiscard]] sqlite3* handle() const noexcept { return db_; }

    // The connection's last failure as an Error ("<what>: <sqlite message>"), code mapped from the
    // SQLite result (busy, locked, conflict for constraints, corrupt, permission_denied, io).
    [[nodiscard]] Error error(std::string_view what) const;

  private:
    explicit Db(sqlite3* db) noexcept : db_(db) {}
    sqlite3* db_ = nullptr;
};

template <class Each>
Result<> Db::query(std::string_view sql, std::span<const Value> binds, Each&& each) {
    Statement st;
    if (!st.prepare(db_, sql, binds)) return std::unexpected(error(sql));
    Step s;
    while ((s = st.step()) == Step::row) {
        const Row row(st.get());
        using R = std::invoke_result_t<Each&, const Row&>;
        if constexpr (std::is_void_v<R>) {
            each(row);
        } else if constexpr (std::is_same_v<R, bool>) {
            if (!each(row)) return {};
        } else {
            if (auto ok = each(row); !ok) return std::unexpected(std::move(ok.error()));
        }
    }
    if (s != Step::done) return std::unexpected(error(sql));
    return {};
}

template <class Body>
Result<> Db::transaction(Body&& body) {
    if (auto ok = exec("BEGIN IMMEDIATE"); !ok) return std::unexpected(std::move(ok.error()));
    Result<> r = body();
    if (!r) {
        (void)exec("ROLLBACK");
        return r;
    }
    if (auto ok = exec("COMMIT"); !ok) {
        (void)exec("ROLLBACK");
        return std::unexpected(std::move(ok.error()));
    }
    return {};
}

} // namespace loa::runtime
