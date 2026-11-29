#include "loa/runtime/sqlite.hpp"

#include <sqlite3.h>

namespace loa::runtime::sqlite {

std::string errmsg(sqlite3* db) { return sqlite3_errmsg(db); }

int changes(sqlite3* db) { return sqlite3_changes(db); }

} // namespace loa::runtime::sqlite
