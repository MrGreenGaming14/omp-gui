#include "loa/remote/audit.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <limits>
#include <utility>
#include <variant>

#include "loa/runtime/enum_names.hpp"
#include "loa/runtime/sqlite.hpp"

namespace loa::remote {

namespace sqlite = loa::runtime::sqlite;

namespace {

constexpr std::array<std::string_view, 6> ACTION_NAMES{"read", "write", "list", "edit", "command", "terminal"};
constexpr std::array<std::string_view, 6> OUTCOME_NAMES{"ok", "error", "refused", "denied", "cancelled", "timed_out"};

} // namespace

std::string_view to_string(Action action) noexcept { return ACTION_NAMES[static_cast<std::size_t>(action)]; }

std::optional<Action> parse_action(std::string_view text) noexcept { return loa::runtime::parse_name<Action>(ACTION_NAMES, text); }

bool mutates(Action action) noexcept {
    return action == Action::write || action == Action::edit || action == Action::command || action == Action::terminal;
}

std::string_view to_string(Outcome outcome) noexcept { return OUTCOME_NAMES[static_cast<std::size_t>(outcome)]; }

std::optional<Outcome> parse_outcome(std::string_view text) noexcept { return loa::runtime::parse_name<Outcome>(OUTCOME_NAMES, text); }

std::int64_t to_ms(Time t) noexcept {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
    return ms < 0 ? 0 : ms;
}

Time from_ms(std::int64_t ms) noexcept { return Time{} + std::chrono::milliseconds(ms < 0 ? 0 : ms); }

bool AuditQuery::matches(const AuditRecord& r) const {
    return (!host || *host == r.host) && (!session_id || *session_id == r.session_id) && (!action || *action == r.action) &&
           (!outcome || *outcome == r.outcome) && (!since || to_ms(r.at) >= to_ms(*since)) &&
           (!until || to_ms(r.at) < to_ms(*until)) && (!before_id || r.id < *before_id);
}

Result<std::optional<AuditRecord>> AuditSink::last() const {
    AuditQuery q;
    q.limit = 1;
    auto rows = query(q);
    if (!rows) return std::unexpected(rows.error());
    if (rows->empty()) return std::optional<AuditRecord>{};
    return std::optional<AuditRecord>{std::move(rows->back())};
}

Result<std::int64_t> MemoryAudit::record(NewRecord r) {
    std::lock_guard lock(mu_);
    const auto id = static_cast<std::int64_t>(rows_.size()) + 1;
    rows_.push_back(AuditRecord{id, from_ms(to_ms(r.at)), std::move(r.host), std::move(r.session_id), r.action, std::move(r.target),
                                r.outcome, std::move(r.detail)});
    return id;
}

Result<std::vector<AuditRecord>> MemoryAudit::query(const AuditQuery& q) const {
    std::lock_guard lock(mu_);
    std::vector<AuditRecord> out;
    for (auto it = rows_.rbegin(); it != rows_.rend() && out.size() < q.effective_limit(); ++it) {
        if (q.matches(*it)) out.push_back(*it);
    }
    return out;
}

const std::string_view AUDIT_SCHEMA = R"(CREATE TABLE IF NOT EXISTS remote_audit (
    id INTEGER PRIMARY KEY AUTOINCREMENT, at_ms INTEGER NOT NULL, host TEXT NOT NULL, session_id TEXT NOT NULL,
    action TEXT NOT NULL, target TEXT NOT NULL, outcome TEXT NOT NULL, detail TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS remote_audit_session ON remote_audit (session_id, id);
CREATE INDEX IF NOT EXISTS remote_audit_host ON remote_audit (host, id);)";

namespace {

Error db_error(sqlite3* db) { return Error::audit(sqlite3_errmsg(db)); }

} // namespace

Result<std::unique_ptr<SqliteAudit>> SqliteAudit::open(const std::filesystem::path& path) {
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK) {
        auto e = db ? db_error(db) : Error::audit(sqlite3_errstr(rc));
        sqlite3_close(db);
        return std::unexpected(std::move(e));
    }
    if (sqlite3_exec(db, std::string(AUDIT_SCHEMA).c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
        auto e = db_error(db);
        sqlite3_close(db);
        return std::unexpected(std::move(e));
    }
    return std::unique_ptr<SqliteAudit>(new SqliteAudit(db));
}

SqliteAudit::~SqliteAudit() { sqlite3_close(db_); }

Result<std::int64_t> SqliteAudit::record(NewRecord r) {
    std::lock_guard lock(mu_);
    static constexpr const char* SQL =
        "INSERT INTO remote_audit (at_ms, host, session_id, action, target, outcome, detail) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)";
    const sqlite::Bind binds[] = {to_ms(r.at), r.host, r.session_id, to_string(r.action), r.target, to_string(r.outcome), r.detail};
    if (auto ok = sqlite::execute(db_, SQL, binds, db_error); !ok) return std::unexpected(ok.error());
    return sqlite3_last_insert_rowid(db_);
}

Result<std::vector<AuditRecord>> SqliteAudit::query(const AuditQuery& q) const {
    std::string sql = "SELECT id, at_ms, host, session_id, action, target, outcome, detail FROM remote_audit WHERE 1=1";
    std::vector<std::variant<std::string, std::int64_t>> args;
    const auto filter = [&](const char* clause, auto value) {
        sql += clause;
        args.emplace_back(std::move(value));
    };
    if (q.host) filter(" AND host = ?", *q.host);
    if (q.session_id) filter(" AND session_id = ?", *q.session_id);
    if (q.action) filter(" AND action = ?", std::string(to_string(*q.action)));
    if (q.outcome) filter(" AND outcome = ?", std::string(to_string(*q.outcome)));
    if (q.since) filter(" AND at_ms >= ?", to_ms(*q.since));
    if (q.until) filter(" AND at_ms < ?", to_ms(*q.until));
    if (q.before_id) filter(" AND id < ?", *q.before_id);
    sql += " ORDER BY id DESC LIMIT ?";
    const auto limit = q.effective_limit();
    args.emplace_back(limit > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())
                          ? std::numeric_limits<std::int64_t>::max()
                          : static_cast<std::int64_t>(limit));

    std::lock_guard lock(mu_);
    std::vector<sqlite::Bind> binds;
    for (const auto& arg : args) std::visit([&](const auto& v) { binds.emplace_back(v); }, arg);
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
        out.push_back(AuditRecord{row.integer(0), from_ms(row.integer(1)), row.text(2), row.text(3), *action, row.text(5), *outcome,
                                  row.text(7)});
        return {};
    });
    if (!ok) return std::unexpected(ok.error());
    return out;
}

} // namespace loa::remote
