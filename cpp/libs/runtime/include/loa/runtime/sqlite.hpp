#pragma once

// Legacy SQLite statement helpers; new code uses `loa/runtime/db.hpp`. Callers choose the error type:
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

#include "loa/runtime/db.hpp"

namespace loa::runtime::sqlite {

// Legacy names over `loa/runtime/db.hpp`; this header is deleted once its callers move to `Db`.
using Bind = Value;
using runtime::Row;
using runtime::Statement;
using runtime::Step;

// `sqlite3_errmsg(db)`.
[[nodiscard]] std::string errmsg(sqlite3* db);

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
