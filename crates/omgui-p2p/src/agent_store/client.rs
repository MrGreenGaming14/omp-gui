use super::{AgentStore, db_error};
use crate::{HistoryHash, HistoryRun, NodeId};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result};
use omgui_util::text::random_hex;
use rusqlite::{Connection, OptionalExtension, Row, TransactionBehavior, params};
use std::collections::HashMap;
use std::ffi::OsString;
use std::path::{Path, PathBuf};

pub(super) fn init(db: &Connection) -> Result<()> {
    db.execute_batch(
        "CREATE TABLE IF NOT EXISTS agent_client_active (
             owner BLOB PRIMARY KEY, agent BLOB NOT NULL
         ) WITHOUT ROWID;
         CREATE TABLE IF NOT EXISTS agent_client_selection (
             owner BLOB NOT NULL, agent BLOB NOT NULL, submission_id TEXT NOT NULL,
             PRIMARY KEY (owner, agent)
         ) WITHOUT ROWID;
         CREATE TABLE IF NOT EXISTS agent_client_result_source (
             owner BLOB NOT NULL, agent BLOB NOT NULL, run_id TEXT NOT NULL, pin BLOB NOT NULL, source BLOB NOT NULL,
             PRIMARY KEY (owner, agent, run_id, pin)
         ) WITHOUT ROWID;
         CREATE TABLE IF NOT EXISTS agent_client_save (
             owner BLOB NOT NULL, agent BLOB NOT NULL, run_id TEXT NOT NULL, pin BLOB NOT NULL, name TEXT NOT NULL,
             path BLOB NOT NULL, stage TEXT NOT NULL, complete INTEGER NOT NULL DEFAULT 0,
             PRIMARY KEY (owner, agent, run_id, pin, name)
         ) WITHOUT ROWID;",
    ).map_err(db_error)?;
    // Existing selections referenced only the legacy text/portable outbox. The write
    // below now checks both outboxes; neither owns the selection.
    if db.query_row("SELECT EXISTS(SELECT 1 FROM pragma_foreign_key_list('agent_client_selection'))",
        [], |row| row.get::<_, bool>(0)).map_err(db_error)? {
        let tx = db.unchecked_transaction().map_err(db_error)?;
        tx.execute_batch(
            "ALTER TABLE agent_client_selection RENAME TO agent_client_selection_legacy;
             CREATE TABLE agent_client_selection (
                 owner BLOB NOT NULL, agent BLOB NOT NULL, submission_id TEXT NOT NULL,
                 PRIMARY KEY (owner, agent)
             ) WITHOUT ROWID;
             INSERT INTO agent_client_selection SELECT * FROM agent_client_selection_legacy;
             DROP TABLE agent_client_selection_legacy;",
        ).map_err(db_error)?;
        tx.commit().map_err(db_error)?;
    }
    Ok(())
}

impl AgentStore {
    pub(crate) fn active_client_agent(&self) -> Result<Option<NodeId>> {
        let db = self.db.locked();
        db.query_row("SELECT agent FROM agent_client_active WHERE owner = ?1", [self.owner()], |row| node_id(row, 0))
            .optional().map_err(db_error)
    }

    pub(crate) fn set_active_client_agent(&self, agent: Option<NodeId>) -> Result<()> {
        let db = self.db.locked();
        if let Some(agent) = agent {
            db.execute("INSERT INTO agent_client_active VALUES (?1, ?2) ON CONFLICT (owner) DO UPDATE SET agent = excluded.agent",
                params![self.owner(), agent.as_bytes().as_slice()])
        } else {
            db.execute("DELETE FROM agent_client_active WHERE owner = ?1", [self.owner()])
        }.map(|_| ()).map_err(db_error)
    }

    pub(crate) fn active_client_submission(&self, agent: NodeId) -> Result<Option<String>> {
        self.db.locked().query_row("SELECT submission_id FROM agent_client_selection WHERE owner = ?1 AND agent = ?2",
            params![self.owner(), agent.as_bytes().as_slice()], |row| row.get(0)).optional().map_err(db_error)
    }

    pub(crate) fn set_active_client_submission(&self, agent: NodeId, id: Option<&str>) -> Result<()> {
        let db = self.db.locked();
        let owner = self.owner();
        let agent = agent.as_bytes().as_slice();
        if let Some(id) = id {
            let updated = db.execute(
                "INSERT INTO agent_client_selection (owner, agent, submission_id)
                 SELECT ?1, ?2, ?3
                 WHERE EXISTS (SELECT 1 FROM agent_outbox WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3)
                    OR EXISTS (SELECT 1 FROM agent_source_outbox WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3)
                 ON CONFLICT (owner, agent) DO UPDATE SET submission_id = excluded.submission_id",
                params![owner, agent, id],
            ).map_err(db_error)?;
            if updated == 0 { return Err(Error::new(Errc::NotFound, "there is no local submission with that ID")); }
        } else {
            db.execute("DELETE FROM agent_client_selection WHERE owner = ?1 AND agent = ?2", params![owner, agent]).map_err(db_error)?;
        }
        Ok(())
    }

    pub(crate) fn client_result_source(&self, run: &HistoryRun, pin: HistoryHash) -> Result<Option<NodeId>> {
        self.db.locked().query_row(
            "SELECT source FROM agent_client_result_source WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND pin = ?4",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, pin.as_slice()], |row| node_id(row, 0),
        ).optional().map_err(db_error)
    }

    pub(crate) fn remember_client_result_source(&self, run: &HistoryRun, pin: HistoryHash, source: NodeId) -> Result<()> {
        self.db.locked().execute(
            "INSERT INTO agent_client_result_source VALUES (?1, ?2, ?3, ?4, ?5)
             ON CONFLICT (owner, agent, run_id, pin) DO UPDATE SET source = excluded.source",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, pin.as_slice(), source.as_bytes().as_slice()],
        ).map(|_| ()).map_err(db_error)
    }

    pub(crate) fn client_saved_paths(&self, run: &HistoryRun, pin: HistoryHash) -> Result<HashMap<String, PathBuf>> {
        let db = self.db.locked();
        let mut stmt = db.prepare(
            "SELECT name, path FROM agent_client_save WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND pin = ?4 AND complete",
        ).map_err(db_error)?;
        let rows = stmt.query_map(params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, pin.as_slice()], |row| {
            Ok((row.get(0)?, decode_path(row.get(1)?)?))
        }).map_err(db_error)?;
        rows.collect::<rusqlite::Result<_>>().map_err(db_error)
    }

    pub(crate) fn client_saved_path(&self, run: &HistoryRun, pin: HistoryHash, name: &str) -> Result<Option<PathBuf>> {
        self.db.locked().query_row(
            "SELECT path FROM agent_client_save WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND pin = ?4 AND name = ?5 AND complete",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, pin.as_slice(), name],
            |row| decode_path(row.get(0)?),
        ).optional().map_err(db_error)
    }

    /// Stage before committing the intent so an unwritable directory can be retried elsewhere.
    /// Once recorded, publish behind an immediate transaction to serialize crash recovery.
    pub(crate) fn publish_client_save(
        &self, run: &HistoryRun, pin: HistoryHash, name: &str,
        destination: impl FnOnce() -> Result<PathBuf>, prepare: impl FnOnce(&Path) -> Result<()>,
        publish: impl FnOnce(&Path, &Path) -> Result<()>,
    ) -> Result<PathBuf> {
        let mut db = self.db.locked();
        let key = params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, pin.as_slice(), name];
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let lookup = |db: &Connection| db.query_row(
            "SELECT path, stage, complete FROM agent_client_save WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND pin = ?4 AND name = ?5",
            key, |row| Ok((decode_path(row.get(0)?)?, row.get::<_, String>(1)?, row.get::<_, bool>(2)?)),
        );
        match lookup(&tx).optional().map_err(db_error)? {
            Some((path, _, true)) => return Ok(path),
            Some(_) => {}
            None => {
                let path = destination()?;
                let stage = format!(".omp-maestro-{}", random_hex(16));
                tx.execute("INSERT INTO agent_client_save (owner, agent, run_id, pin, name, path, stage) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
                    params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, pin.as_slice(), name, encode_path(&path), stage],
                ).map_err(db_error)?;
                prepare(&path.with_file_name(stage))?;
            }
        }
        tx.commit().map_err(db_error)?;

        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let (path, stage, saved) = lookup(&tx).map_err(db_error)?;
        if saved { return Ok(path); }
        let stage = path.with_file_name(stage);
        publish(&path, &stage)?;
        tx.execute("UPDATE agent_client_save SET complete = 1 WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND pin = ?4 AND name = ?5", key)
            .map_err(db_error)?;
        tx.commit().map_err(db_error)?;
        // The destination and completion are durable; a crash or cleanup failure here
        // can leave only a harmless hidden extra link, not another exported result.
        let _ = std::fs::remove_file(stage);
        Ok(path)
    }
}

fn node_id(row: &Row<'_>, index: usize) -> rusqlite::Result<NodeId> {
    let bytes: Vec<u8> = row.get(index)?;
    let bytes = bytes.try_into().map_err(|_| rusqlite::Error::InvalidQuery)?;
    NodeId::from_bytes(&bytes).map_err(|_| rusqlite::Error::InvalidQuery)
}

#[cfg(unix)]
fn encode_path(path: &Path) -> Vec<u8> {
    use std::os::unix::ffi::OsStrExt;
    path.as_os_str().as_bytes().to_vec()
}

#[cfg(unix)]
fn decode_path(raw: Vec<u8>) -> rusqlite::Result<PathBuf> {
    use std::os::unix::ffi::OsStringExt;
    Ok(OsString::from_vec(raw).into())
}

#[cfg(windows)]
fn encode_path(path: &Path) -> Vec<u8> {
    use std::os::windows::ffi::OsStrExt;
    path.as_os_str().encode_wide().flat_map(u16::to_le_bytes).collect()
}

#[cfg(windows)]
fn decode_path(raw: Vec<u8>) -> rusqlite::Result<PathBuf> {
    use std::os::windows::ffi::OsStringExt;
    let (wide, []) = raw.as_chunks::<2>() else { return Err(rusqlite::Error::InvalidQuery) };
    let wide: Vec<_> = wide.iter().copied().map(u16::from_le_bytes).collect();
    Ok(OsString::from_wide(&wide).into())
}
