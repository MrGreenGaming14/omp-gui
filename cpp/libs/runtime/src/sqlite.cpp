#include "loa/runtime/sqlite.hpp"

#include <sqlite3.h>

namespace loa::runtime::sqlite {

std::string errmsg(sqlite3* db) { return sqlite3_errmsg(db); }

int changes(sqlite3* db) { return sqlite3_changes(db); }

Statement::~Statement() { sqlite3_finalize(stmt_); }

bool Statement::prepare(sqlite3* db, std::string_view sql, std::span<const Bind> binds) {
    if (sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt_, nullptr) != SQLITE_OK) return false;
    int index = 1;
    for (const auto& bind : binds) {
        int rc = SQLITE_OK;
        if (std::holds_alternative<std::nullptr_t>(bind)) rc = sqlite3_bind_null(stmt_, index);
        else if (const auto* n = std::get_if<std::int64_t>(&bind)) rc = sqlite3_bind_int64(stmt_, index, *n);
        else if (const auto* s = std::get_if<std::string_view>(&bind))
            rc = sqlite3_bind_text(stmt_, index, s->data(), static_cast<int>(s->size()), SQLITE_TRANSIENT);
        else {
            const auto& b = std::get<std::span<const std::uint8_t>>(bind);
            rc = sqlite3_bind_blob(stmt_, index, b.data(), static_cast<int>(b.size()), SQLITE_TRANSIENT);
        }
        if (rc != SQLITE_OK) return false;
        ++index;
    }
    return true;
}

Step Statement::step() {
    const int rc = sqlite3_step(stmt_);
    return rc == SQLITE_ROW ? Step::row : rc == SQLITE_DONE ? Step::done : Step::error;
}

bool Row::is_null(int i) const { return sqlite3_column_type(s_, i) == SQLITE_NULL; }

std::string Row::text(int i) const {
    const auto* p = sqlite3_column_text(s_, i);
    return p ? std::string(reinterpret_cast<const char*>(p), static_cast<std::size_t>(sqlite3_column_bytes(s_, i))) : std::string();
}

std::int64_t Row::integer(int i) const { return sqlite3_column_int64(s_, i); }

std::vector<std::uint8_t> Row::blob(int i) const {
    const auto* p = static_cast<const std::uint8_t*>(sqlite3_column_blob(s_, i));
    return p ? std::vector<std::uint8_t>(p, p + sqlite3_column_bytes(s_, i)) : std::vector<std::uint8_t>{};
}

} // namespace loa::runtime::sqlite
