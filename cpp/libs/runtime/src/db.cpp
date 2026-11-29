#include "loa/runtime/db.hpp"

#include <sqlite3.h>

#include <system_error>

namespace loa::runtime {

Statement::~Statement() { sqlite3_finalize(stmt_); }

bool Statement::prepare(sqlite3* db, std::string_view sql, std::span<const Value> binds) {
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

double Row::real(int i) const { return sqlite3_column_double(s_, i); }

std::vector<std::uint8_t> Row::blob(int i) const {
    const auto* p = static_cast<const std::uint8_t*>(sqlite3_column_blob(s_, i));
    return p ? std::vector<std::uint8_t>(p, p + sqlite3_column_bytes(s_, i)) : std::vector<std::uint8_t>{};
}

namespace {

Errc code_of(int rc) noexcept {
    switch (rc & 0xff) {
    case SQLITE_BUSY: return Errc::busy;
    case SQLITE_LOCKED: return Errc::locked;
    case SQLITE_CONSTRAINT: return Errc::conflict;
    case SQLITE_CORRUPT:
    case SQLITE_NOTADB: return Errc::corrupt;
    case SQLITE_PERM:
    case SQLITE_READONLY:
    case SQLITE_AUTH: return Errc::permission_denied;
    case SQLITE_NOTFOUND: return Errc::not_found;
    case SQLITE_INTERRUPT: return Errc::cancelled;
    case SQLITE_MISUSE:
    case SQLITE_RANGE: return Errc::internal;
    case SQLITE_ERROR: return Errc::invalid_argument;
    default: return Errc::io;
    }
}

} // namespace

Result<Db> Db::open(const std::filesystem::path& path, const DbOptions& options) {
    const bool memory = path == ":memory:";
    if (!memory && !options.read_only && path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) return fail(Errc::io, "creating " + path.parent_path().string() + ": " + ec.message());
    }
    const int flags = (options.read_only ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) |
                      SQLITE_OPEN_NOMUTEX;
    sqlite3* raw = nullptr;
    const int rc = sqlite3_open_v2(path.string().c_str(), &raw, flags, nullptr);
    Db db(raw);
    if (rc != SQLITE_OK) {
        if (raw == nullptr) return fail(Errc::io, "opening " + path.string() + ": out of memory");
        return std::unexpected(db.error("opening " + path.string()));
    }
    sqlite3_extended_result_codes(raw, 1);
    sqlite3_busy_timeout(raw, static_cast<int>(options.busy_timeout.count()));
    std::string pragmas;
    if (options.wal && !memory && !options.read_only) pragmas += "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;";
    if (options.foreign_keys) pragmas += "PRAGMA foreign_keys=ON;";
    if (!pragmas.empty())
        if (auto ok = db.script(pragmas); !ok) return std::unexpected(std::move(ok.error()));
    return db;
}

Db& Db::operator=(Db&& other) noexcept {
    if (this != &other) {
        sqlite3_close_v2(db_);
        db_ = std::exchange(other.db_, nullptr);
    }
    return *this;
}

Db::~Db() { sqlite3_close_v2(db_); }

Result<int> Db::exec(std::string_view sql, std::span<const Value> binds) {
    Statement st;
    if (!st.prepare(db_, sql, binds)) return std::unexpected(error(sql));
    Step s;
    while ((s = st.step()) == Step::row) {
    }
    if (s != Step::done) return std::unexpected(error(sql));
    return sqlite3_changes(db_);
}

Result<> Db::script(std::string_view sql) {
    const std::string text(sql);
    char* msg = nullptr;
    const int rc = sqlite3_exec(db_, text.c_str(), nullptr, nullptr, &msg);
    if (rc == SQLITE_OK) return {};
    std::string what = msg ? msg : sqlite3_errstr(rc);
    sqlite3_free(msg);
    return fail(code_of(rc), std::move(what));
}

Result<> Db::migrate(std::span<const std::string_view> steps) {
    std::int64_t version = 0;
    if (auto ok = query("PRAGMA user_version", {}, [&](const Row& r) { version = r.integer(0); }); !ok) return ok;
    if (version > static_cast<std::int64_t>(steps.size()))
        return fail(Errc::corrupt, "database schema version " + std::to_string(version) + " is newer than this build (" +
                                       std::to_string(steps.size()) + ")");
    for (auto i = static_cast<std::size_t>(version); i < steps.size(); ++i) {
        auto ok = transaction([&]() -> Result<> {
            if (auto r = script(steps[i]); !r) return r;
            return script("PRAGMA user_version=" + std::to_string(i + 1));
        });
        if (!ok) return fail(ok.error().code, "migration " + std::to_string(i + 1) + ": " + ok.error().msg);
    }
    return {};
}

std::int64_t Db::last_insert_id() const noexcept { return sqlite3_last_insert_rowid(db_); }

int Db::changes() const noexcept { return sqlite3_changes(db_); }

Error Db::error(std::string_view what) const {
    const int rc = db_ ? sqlite3_extended_errcode(db_) : SQLITE_MISUSE;
    std::string msg(what);
    msg += ": ";
    msg += db_ ? sqlite3_errmsg(db_) : "no database";
    return Error(code_of(rc), std::move(msg));
}

} // namespace loa::runtime
