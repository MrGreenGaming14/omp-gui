// The audit log: one `remote_audit` row per remote action, refused and denied ones included.

#include <algorithm>
#include <limits>

#include "loa/remote/remote.hpp"
#include "loa/runtime/db.hpp"

namespace loa::remote {

namespace {

constexpr std::string_view STEPS[] = {R"(CREATE TABLE IF NOT EXISTS remote_audit (
    id INTEGER PRIMARY KEY AUTOINCREMENT, at_ms INTEGER NOT NULL, host TEXT NOT NULL, session_id TEXT NOT NULL,
    action TEXT NOT NULL, target TEXT NOT NULL, outcome TEXT NOT NULL, detail TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS remote_audit_session ON remote_audit (session_id, id);
CREATE INDEX IF NOT EXISTS remote_audit_host ON remote_audit (host, id);)"};

// Milliseconds since the Unix epoch (0 before it).
std::int64_t to_ms(Time t) noexcept {
    return std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count());
}

template <typename E, std::size_t N> std::optional<E> parse(std::string_view text) {
    for (std::size_t i = 0; i < N; ++i) {
        if (to_string(static_cast<E>(i)) == text) return static_cast<E>(i);
    }
    return std::nullopt;
}

} // namespace

Audit::Audit(std::unique_ptr<runtime::Db> db) : db_(std::move(db)) {}
Audit::~Audit() = default;

Result<std::shared_ptr<Audit>> Audit::open(const fs::path& path) {
    auto db = runtime::Db::open(path);
    if (!db) return std::unexpected(db.error());
    if (auto ok = db->migrate(STEPS); !ok) return std::unexpected(ok.error());
    return std::shared_ptr<Audit>(new Audit(std::make_unique<runtime::Db>(std::move(*db))));
}

Result<std::int64_t> Audit::record(AuditRecord r) {
    std::lock_guard lock(mu_);
    auto ok = db_->exec("INSERT INTO remote_audit (at_ms, host, session_id, action, target, outcome, detail) VALUES (?, ?, ?, ?, ?, ?, ?)",
                        {to_ms(r.at), r.host, r.session_id, to_string(r.action), r.target, to_string(r.outcome), r.detail});
    if (!ok) return std::unexpected(ok.error());
    return db_->last_insert_id();
}

Result<std::vector<AuditRecord>> Audit::query(const AuditQuery& q) const {
    std::string sql = "SELECT id, at_ms, host, session_id, action, target, outcome, detail FROM remote_audit WHERE 1=1";
    std::vector<runtime::Value> binds;
    const auto filter = [&](bool on, const char* clause, runtime::Value value) {
        if (!on) return;
        sql += clause;
        binds.push_back(value);
    };
    filter(q.host.has_value(), " AND host = ?", q.host ? std::string_view(*q.host) : "");
    filter(q.session_id.has_value(), " AND session_id = ?", q.session_id ? std::string_view(*q.session_id) : "");
    filter(q.action.has_value(), " AND action = ?", q.action ? to_string(*q.action) : "");
    filter(q.outcome.has_value(), " AND outcome = ?", q.outcome ? to_string(*q.outcome) : "");
    filter(q.since.has_value(), " AND at_ms >= ?", q.since ? to_ms(*q.since) : 0);
    filter(q.until.has_value(), " AND at_ms < ?", q.until ? to_ms(*q.until) : 0);
    filter(q.before_id.has_value(), " AND id < ?", q.before_id.value_or(0));
    filter(true, " ORDER BY id DESC LIMIT ?", static_cast<std::int64_t>(std::min<std::size_t>(q.limit ? q.limit : 200, std::numeric_limits<std::int64_t>::max())));
    std::lock_guard lock(mu_);
    std::vector<AuditRecord> out;
    auto ok = db_->query(sql, binds, [&](const runtime::Row& row) -> Result<> {
        const auto action = parse<Action, 6>(row.text(4));
        const auto outcome = parse<Outcome, 6>(row.text(6));
        if (!action || !outcome) return fail(Errc::corrupt, "audit log: unknown action or outcome in row " + std::to_string(row.integer(0)));
        out.push_back(AuditRecord{row.integer(0), Time{} + std::chrono::milliseconds(std::max<std::int64_t>(0, row.integer(1))), row.text(2),
                                  row.text(3), *action, row.text(5), *outcome, row.text(7)});
        return {};
    });
    if (!ok) return std::unexpected(ok.error());
    return out;
}

} // namespace loa::remote
