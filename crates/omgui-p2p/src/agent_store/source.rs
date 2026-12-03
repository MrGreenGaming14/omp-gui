use super::{AgentStore, db_error};
use crate::source::{CHANGED, NOT_AUTHORIZED, REVOKED};
use crate::{HistoryHash, InputPin, NodeId, RunPhase};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::time::now_ms;
use rusqlite::{Connection, OptionalExtension, Transaction, TransactionBehavior, params};

pub(super) fn init(db: &Connection) -> Result<()> {
    db.execute_batch(
        "CREATE TABLE IF NOT EXISTS runner_source_selections (
             owner BLOB NOT NULL, agent BLOB NOT NULL, submission_id TEXT NOT NULL,
             digest BLOB NOT NULL CHECK (length(digest) = 32),
             path BLOB, stamp BLOB CHECK (length(stamp) = 32),
             CHECK ((path IS NULL) = (stamp IS NULL)),
             PRIMARY KEY (owner, agent, submission_id)
         ) WITHOUT ROWID;",
    ).map_err(db_error)
}

impl AgentStore {
    pub(crate) fn save_source_selection<R>(&self, agent: NodeId, id: &str, path: &[u8], digest: HistoryHash, stamp: &[u8; 32],
        finish: impl FnOnce(&Transaction<'_>, HistoryHash) -> Result<R>,
    ) -> Result<R> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let args = params![self.owner(), agent.as_bytes().as_slice(), id, digest.as_slice(), path, stamp.as_slice()];
        let inserted = tx.execute(
            "INSERT INTO runner_source_selections (owner, agent, submission_id, digest, path, stamp) VALUES (?1, ?2, ?3, ?4, ?5, ?6)
             ON CONFLICT DO NOTHING", args,
        ).map_err(db_error)?;
        if inserted == 0 {
            let (revoked, same): (bool, Option<bool>) = tx.query_row(
                "SELECT path IS NULL, digest = ?4 AND path = ?5 AND stamp = ?6 FROM runner_source_selections
                 WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3", args,
                |row| Ok((row.get(0)?, row.get(1)?)),
            ).map_err(db_error)?;
            if revoked { return fail(Errc::PermissionDenied, REVOKED); }
            if same != Some(true) { return fail(Errc::Conflict, "source selection already fixed; use a new submission ID"); }
        }
        let value = finish(&tx, digest)?;
        tx.commit().map_err(db_error)?;
        Ok(value)
    }

    pub(crate) fn source_selection(&self, agent: NodeId, id: &str, digest: HistoryHash) -> Result<(Vec<u8>, [u8; 32])> {
        let saved = self.db.locked().query_row(
            "SELECT path, stamp, digest = ?4 FROM runner_source_selections WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3",
            params![self.owner(), agent.as_bytes().as_slice(), id, digest.as_slice()],
            |row| Ok((row.get::<_, Option<Vec<u8>>>(0)?, row.get::<_, Option<Vec<u8>>>(1)?, row.get::<_, bool>(2)?)),
        ).optional().map_err(db_error)?;
        let Some((path, stamp, same)) = saved else { return fail(Errc::PermissionDenied, NOT_AUTHORIZED); };
        let (Some(path), Some(stamp)) = (path, stamp) else { return fail(Errc::PermissionDenied, REVOKED); };
        if !same { return fail(Errc::Conflict, CHANGED); }
        Ok((path, stamp.try_into().map_err(|_| Error::new(Errc::Corrupt, "invalid source selection"))?))
    }

    pub(crate) fn require_source_selection(&self, agent: NodeId, id: &str, digest: HistoryHash) -> Result<()> {
        let saved = self.db.locked().query_row(
            "SELECT path IS NOT NULL, digest = ?4 FROM runner_source_selections WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3",
            params![self.owner(), agent.as_bytes().as_slice(), id, digest.as_slice()],
            |row| Ok((row.get::<_, bool>(0)?, row.get::<_, bool>(1)?)),
        ).optional().map_err(db_error)?;
        match saved {
            Some((true, true)) => Ok(()),
            Some((true, false)) => fail(Errc::Conflict, CHANGED),
            Some((false, _)) => fail(Errc::PermissionDenied, REVOKED),
            None => fail(Errc::PermissionDenied, NOT_AUTHORIZED),
        }
    }

    pub(crate) fn revoke_source_selection(&self, agent: NodeId, id: &str) -> Result<()> {
        let affected = self.db.locked().execute(
            "UPDATE runner_source_selections SET path = NULL, stamp = NULL WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3",
            params![self.owner(), agent.as_bytes().as_slice(), id],
        ).map_err(db_error)?;
        if affected == 0 { return fail(Errc::NotFound, "no source selection for this submission"); }
        Ok(())
    }

    pub(crate) fn source_selection_revoked(&self, agent: NodeId, id: &str) -> Result<bool> {
        self.db.locked().query_row(
            "SELECT path IS NULL FROM runner_source_selections WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3",
            params![self.owner(), agent.as_bytes().as_slice(), id], |row| row.get(0),
        ).optional().map_err(db_error)?.ok_or_else(|| Error::new(Errc::NotFound, "no source selection for this submission"))
    }

    pub(crate) fn assigned_source_runs(&self) -> Result<Vec<String>> {
        let db = self.db.locked();
        let mut stmt = db.prepare_cached(
            "SELECT r.run_id FROM agent_runs r JOIN agent_run_inputs i USING (owner, run_id)
             JOIN agent_run_attempts a USING (owner, run_id, attempt_id)
             WHERE r.owner = ?1 AND substr(i.scope, 1, length(?2)) = ?2 AND a.phase = ?3
             ORDER BY r.run_id",
        ).map_err(db_error)?;
        let rows = stmt.query_map(params![self.owner(), crate::source::PREFIX, RunPhase::Assigned as i32], |r| r.get(0)).map_err(db_error)?;
        rows.collect::<rusqlite::Result<_>>().map_err(db_error)
    }

    pub(crate) fn retire_source_assignment(&self, runner: NodeId, run: &str, attempt: &str, pin: &InputPin, reason: &str) -> Result<bool> {
        if crate::source::owner_and_id(pin)?.0 != runner || crate::source::definitive_decline(reason).is_none() {
            return fail(Errc::PermissionDenied, "only the addressed source owner may decline an unstarted assignment");
        }
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        // Close, rather than delete, the exact old attempt. It had no effects or checkpoint.
        // Keeping it noncurrent fences late Poll/Begin and excludes it from reservations.
        let changed = tx.execute(
            "UPDATE agent_run_attempts AS a SET phase = ?8, reason = ?9, confirmed_ms = ?10
             WHERE a.owner = ?1 AND a.run_id = ?2 AND a.attempt_id = ?3 AND a.runner = ?4
                   AND a.phase = ?7 AND NOT a.uncertain AND length(a.checkpoint) = 0
               AND EXISTS (SELECT 1 FROM agent_runs r JOIN agent_run_inputs i USING (owner, run_id)
                           WHERE r.owner = a.owner AND r.run_id = a.run_id AND r.attempt_id = a.attempt_id
                             AND r.runner = ?4 AND r.client = ?4 AND i.scope = ?5 AND i.commit_hash = ?6)",
            params![self.owner(), run, attempt, runner.as_bytes().as_slice(), pin.run_id, pin.commit,
                RunPhase::Assigned as i32, RunPhase::Stopped as i32, reason, now_ms()],
        ).map_err(db_error)?;
        if changed == 0 { return Ok(false); }
        tx.execute("UPDATE agent_runs SET runner = NULL, attempt_id = NULL WHERE owner = ?1 AND run_id = ?2",
            params![self.owner(), run]).map_err(db_error)?;
        tx.execute("UPDATE agent_run_plans SET waiting_reason = ?3 WHERE owner = ?1 AND run_id = ?2",
            params![self.owner(), run, reason]).map_err(db_error)?;
        tx.commit().map_err(db_error)?;
        Ok(true)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn key(seed: u8) -> NodeId { iroh::SecretKey::from_bytes(&[seed; 32]).public() }

    #[test]
    fn maestro_recovery_source_registry_transaction_and_revocation_survive_reopen() {
        let dir = tempfile::tempdir().unwrap();
        let db = dir.path().join("agent.sqlite");
        let (owner, agent, other) = (key(1), key(2), key(3));
        let (id, path, digest, stamp) = ("a".repeat(32), b"some-local-path", [5; 32], [6; 32]);
        let store = AgentStore::open(&db, owner).unwrap();
        let failed: Result<()> = store.save_source_selection(agent, &id, path, digest, &stamp, |_, _| fail(Errc::Conflict, "submission conflict"));
        assert_eq!(failed.unwrap_err().code, Errc::Conflict);
        assert_eq!(store.require_source_selection(agent, &id, digest).unwrap_err().code, Errc::PermissionDenied);
        store.save_source_selection(agent, &id, path, digest, &stamp, |_, _| Ok(())).unwrap();
        assert_eq!(store.source_selection(agent, &id, digest).unwrap(), (path.to_vec(), stamp));
        assert_eq!(store.require_source_selection(other, &id, digest).unwrap_err().code, Errc::PermissionDenied);
        assert_eq!(store.require_source_selection(agent, &id, [9; 32]).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.save_source_selection(agent, &id, b"other-path", digest, &stamp, |_, _| Ok(())).unwrap_err().code, Errc::Conflict);
        assert_eq!(AgentStore::open(&db, other).unwrap().require_source_selection(agent, &id, digest).unwrap_err().code, Errc::PermissionDenied);
        store.revoke_source_selection(agent, &id).unwrap();
        drop(store);
        let store = AgentStore::open(&db, owner).unwrap();
        assert!(store.source_selection_revoked(agent, &id).unwrap());
        assert_eq!(store.source_selection(agent, &id, digest).unwrap_err().msg, REVOKED);
        assert_eq!(store.save_source_selection(agent, &id, path, digest, &stamp, |_, _| Ok(())).unwrap_err().msg, REVOKED);
    }
}
