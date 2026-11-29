#pragma once

// Thin SQLite statement helpers shared by the SQLite-backed stores. Callers choose the error type:
// every failure is reported through `err(db)`, built from `sqlite3_errmsg`.

#include <cstdint>
#include <expected>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace loa::runtime::sqlite {

using Bind = std::variant<std::nullptr_t, std::int64_t, std::string_view, std::span<const std::uint8_t>>;

// `sqlite3_errmsg(db)`.
[[nodiscard]] std::string errmsg(sqlite3* db);

enum class Step { row, done, error };

class Statement {
  public:
    Statement() = default;
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    ~Statement();
    // Prepares `sql` and binds `binds` to ?1..?N, with `SQLITE_TRANSIENT` copies.
    [[nodiscard]] bool prepare(sqlite3* db, std::string_view sql, std::span<const Bind> binds);
    [[nodiscard]] Step step();
    [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_; }

  private:
    sqlite3_stmt* stmt_ = nullptr;
};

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
    [[nodiscard]] std::vector<std::uint8_t> blob(int i) const;

  private:
    sqlite3_stmt* s_;
};

// `sqlite3_changes(db)`.
[[nodiscard]] int changes(sqlite3* db);

// Runs `sql` to completion; the number of rows changed.
template <class Err>
auto execute(sqlite3* db, std::string_view sql, std::span<const Bind> binds, Err err) -> std::expected<int, decltype(err(db))> {
    Statement st;
    if (!st.prepare(db, sql, binds)) return std::unexpected(err(db));
    Step s;
    while ((s = st.step()) == Step::row) {
    }
    if (s != Step::done) return std::unexpected(err(db));
    return changes(db);
}

// Calls `each(const Row&)` per row; stops at its first error.
template <class Err, class Each>
auto query(sqlite3* db, std::string_view sql, std::span<const Bind> binds, Err err, Each&& each)
    -> std::expected<void, decltype(err(db))> {
    Statement st;
    if (!st.prepare(db, sql, binds)) return std::unexpected(err(db));
    Step s;
    while ((s = st.step()) == Step::row) {
        if (auto ok = each(Row(st.get())); !ok) return std::unexpected(std::move(ok.error()));
    }
    if (s != Step::done) return std::unexpected(err(db));
    return {};
}

} // namespace loa::runtime::sqlite
