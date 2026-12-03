use super::{AgentStore, db_error};
use crate::{HistoryHash, NodeId};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Result, fail};
use rusqlite::{Connection, OptionalExtension, Transaction, params};

pub(super) fn init(db: &Connection) -> Result<()> {
    // Older clients must not mistake a source reference for either text or a portable pin.
    db.execute_batch(
        "CREATE TABLE IF NOT EXISTS agent_source_outbox (
            sequence INTEGER PRIMARY KEY, owner BLOB NOT NULL, agent BLOB NOT NULL, submission_id TEXT NOT NULL,
            text TEXT NOT NULL, version BLOB NOT NULL CHECK (length(version) = 32), run_id TEXT,
            UNIQUE (owner, agent, submission_id)
         );",
    ).map_err(db_error)
}

pub(super) fn next_sequence(db: &Connection) -> Result<i64> {
    db.query_row(
        "SELECT MAX(COALESCE((SELECT MAX(sequence) FROM agent_outbox_details), 0),
                    COALESCE((SELECT MAX(sequence) FROM agent_source_outbox), 0)) + 1",
        [], |row| row.get(0),
    ).map_err(db_error)
}

impl AgentStore {
    pub(crate) fn queue_source(&self, tx: &Transaction<'_>, agent: NodeId, id: &str, text: &str, version: HistoryHash) -> Result<()> {
        let key = params![self.owner(), agent.as_bytes().as_slice(), id];
        if tx.query_row(
            "SELECT EXISTS(SELECT 1 FROM agent_outbox WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3)",
            key, |row| row.get::<_, bool>(0),
        ).map_err(db_error)? {
            return fail(Errc::Conflict, "submission ID already has different text or input");
        }
        match source_matches(tx, self.owner(), agent, id, text, version)? {
            Some(true) => Ok(()),
            Some(false) => fail(Errc::Conflict, "submission ID already has different text or input"),
            None => {
                tx.execute(
                    "INSERT INTO agent_source_outbox (owner, agent, submission_id, text, version, sequence)
                     VALUES (?1, ?2, ?3, ?4, ?5, ?6)",
                    params![self.owner(), agent.as_bytes().as_slice(), id, text, version, next_sequence(tx)?],
                ).map_err(db_error)?;
                Ok(())
            }
        }
    }

    pub(crate) fn require_source_submission(&self, agent: NodeId, id: &str, text: &str, version: HistoryHash) -> Result<()> {
        let db = self.db.locked();
        match source_matches(&db, self.owner(), agent, id, text, version)? {
            Some(true) => Ok(()),
            Some(false) => fail(Errc::Conflict, "submission ID already has different text or input"),
            None if db.query_row(
                "SELECT EXISTS(SELECT 1 FROM agent_outbox WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3)",
                params![self.owner(), agent.as_bytes().as_slice(), id], |row| row.get::<_, bool>(0),
            ).map_err(db_error)? => fail(Errc::Conflict, "submission ID already has different text or input"),
            None => fail(Errc::NotFound, "queue an owner-only source submission before sending it"),
        }
    }

    pub(crate) fn source_receipt_matches(&self, agent: NodeId, id: &str, run: &str) -> Result<bool> {
        self.db.locked().query_row(
            "SELECT EXISTS(SELECT 1 FROM agent_source_outbox WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3 AND run_id = ?4)",
            params![self.owner(), agent.as_bytes().as_slice(), id, run], |row| row.get(0),
        ).map_err(db_error)
    }
}

fn source_matches(db: &Connection, owner: &[u8], agent: NodeId, id: &str, text: &str, version: HistoryHash) -> Result<Option<bool>> {
    db.query_row(
        "SELECT text = ?4 AND version = ?5 FROM agent_source_outbox WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3",
        params![owner, agent.as_bytes().as_slice(), id, text, version], |row| row.get(0),
    ).optional().map_err(db_error)
}
