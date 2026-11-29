#include "loa/remote/audit.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <limits>

#include "loa/runtime/enum_names.hpp"
#include "loa/runtime/sqlite.hpp"

namespace loa::remote {

namespace sqlite = loa::runtime::sqlite;

namespace {

constexpr std::array<std::string_view, 6> ACTION_NAMES{"read", "write", "list", "edit", "command", "terminal"};
constexpr std::array<std::string_view, 6> OUTCOME_NAMES{"ok", "error", "refused", "denied", "cancelled", "timed_out"};

// Milliseconds since the Unix epoch (0 before it), as the `at_ms` column stores them.
std::int64_t to_ms(Time t) noexcept {
    return std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count());
}

Error db_error(sqlite3* db) { return Error::audit(sqlite3_errmsg(db)); }

// Opens `path` and creates the table; the error, with the handle closed, on failure.
Result<sqlite3*> open_db(const char* path) {
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc == SQLITE_OK && sqlite3_exec(db, std::string(AUDIT_SCHEMA).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK) return db;
    auto e = db ? db_error(db) : Error::audit(sqlite3_errstr(rc));
    sqlite3_close(db);
    return std::unexpected(std::move(e));
}

} // namespace

const std::string_view AUDIT_SCHEMA = R"(CREATE TABLE IF NOT EXISTS remote_audit (
    id INTEGER PRIMARY KEY AUTOINCREMENT, at_ms INTEGER NOT NULL, host TEXT NOT NULL, session_id TEXT NOT NULL,
    action TEXT NOT NULL, target TEXT NOT NULL, outcome TEXT NOT NULL, detail TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS remote_audit_session ON remote_audit (session_id, id);
CREATE INDEX IF NOT EXISTS remote_audit_host ON remote_audit (host, id);)";

std::string_view to_string(Action action) noexcept { return ACTION_NAMES[static_cast<std::size_t>(action)]; }
std::optional<Action> parse_action(std::string_view text) noexcept { return loa::runtime::parse_name<Action>(ACTION_NAMES, text); }
std::string_view to_string(Outcome outcome) noexcept { return OUTCOME_NAMES[static_cast<std::size_t>(outcome)]; }
std::optional<Outcome> parse_outcome(std::string_view text) noexcept { return loa::runtime::parse_name<Outcome>(OUTCOME_NAMES, text); }

Result<std::unique_ptr<AuditSink>> AuditSink::open(const std::filesystem::path& path) {
    auto db = open_db(path.c_str());
    if (!db) return std::unexpected(db.error());
    return std::unique_ptr<AuditSink>(new AuditSink(*db));
}

MemoryAudit::MemoryAudit() : AuditSink(open_db(":memory:").value_or(nullptr)) {}

AuditSink::~AuditSink() { sqlite3_close(db_); }

Result<std::int64_t> AuditSink::record(NewRecord r) {
    std::lock_guard lock(mu_);
    static constexpr const char* SQL =
        "INSERT INTO remote_audit (at_ms, host, session_id, action, target, outcome, detail) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)";
    const sqlite::Bind binds[] = {to_ms(r.at), r.host, r.session_id, to_string(r.action), r.target, to_string(r.outcome), r.detail};
    if (auto ok = sqlite::execute(db_, SQL, binds, db_error); !ok) return std::unexpected(ok.error());
    return sqlite3_last_insert_rowid(db_);
}

Result<std::vector<AuditRecord>> AuditSink::query(const AuditQuery& q) const {
    std::string sql = "SELECT id, at_ms, host, session_id, action, target, outcome, detail FROM remote_audit WHERE 1=1";
    std::vector<sqlite::Bind> binds;
    const auto filter = [&](const char* clause, sqlite::Bind value) {
        sql += clause;
        binds.push_back(value);
    };
    if (q.host) filter(" AND host = ?", std::string_view(*q.host));
    if (q.session_id) filter(" AND session_id = ?", std::string_view(*q.session_id));
    if (q.action) filter(" AND action = ?", to_string(*q.action));
    if (q.outcome) filter(" AND outcome = ?", to_string(*q.outcome));
    if (q.since) filter(" AND at_ms >= ?", to_ms(*q.since));
    if (q.until) filter(" AND at_ms < ?", to_ms(*q.until));
    if (q.before_id) filter(" AND id < ?", *q.before_id);
    const auto limit = q.limit == 0 ? std::size_t{200} : q.limit;
    filter(" ORDER BY id DESC LIMIT ?", static_cast<std::int64_t>(std::min<std::size_t>(limit, std::numeric_limits<std::int64_t>::max())));

    std::lock_guard lock(mu_);
    std::vector<AuditRecord> out;
    auto ok = sqlite::query(db_, sql, binds, db_error, [&](const sqlite::Row& row) -> Result<void> {
        const auto action_text = row.text(4);
        const auto outcome_text = row.text(6);
        const auto action = parse_action(action_text);
        if (!action) {
            return std::unexpected(Error::audit("Conversion error from type Text at index: 4, unknown Action `" + action_text + "`"));
        }
        const auto outcome = parse_outcome(outcome_text);
        if (!outcome) {
            return std::unexpected(Error::audit("Conversion error from type Text at index: 6, unknown Outcome `" + outcome_text + "`"));
        }
        out.push_back(AuditRecord{row.integer(0), Time{} + std::chrono::milliseconds(std::max<std::int64_t>(0, row.integer(1))), row.text(2),
                                  row.text(3), *action, row.text(5), *outcome, row.text(7)});
        return {};
    });
    if (!ok) return std::unexpected(ok.error());
    return out;
}

Result<std::optional<AuditRecord>> AuditSink::last() const {
    auto rows = query(AuditQuery{.limit = 1});
    if (!rows) return std::unexpected(rows.error());
    if (rows->empty()) return std::optional<AuditRecord>{};
    return std::optional<AuditRecord>{std::move(rows->back())};
}

} // namespace loa::remote
