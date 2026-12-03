mod client;
mod executor;
mod placement;
mod source;
mod source_outbox;
mod summary;

use crate::protocols::agent::check_delivery_size;
use crate::client::ClientSubmission;
use crate::{AgentDecision, AgentDelivery, AgentDisposition, AgentReceipt, AgentReply, AgentReport, AgentRequest, AgentSubmission, DeliveryBody, HistoryHash, InputPin, NodeId, ReportBody};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::text::random_hex;
use omgui_util::time::now_ms;
use prost::Message;
use rusqlite::types::ValueRef;
use rusqlite::{Connection, OptionalExtension, Row, ToSql, Transaction, TransactionBehavior, params};
use std::path::Path;
use std::sync::Mutex;

pub(crate) struct AgentStore {
    owner: NodeId,
    db: Mutex<Connection>,
}

impl AgentStore {
    pub(crate) fn open(path: &Path, owner: NodeId) -> Result<Self> {
        let db = Connection::open(path).map_err(db_error)?;
        db.execute_batch(
            "PRAGMA foreign_keys = ON;
             CREATE TABLE IF NOT EXISTS agent_outbox (
                 owner BLOB NOT NULL, agent BLOB NOT NULL, submission_id TEXT NOT NULL,
                 text TEXT NOT NULL, run_id TEXT,
                 PRIMARY KEY (owner, agent, submission_id)
             ) WITHOUT ROWID;
             CREATE INDEX IF NOT EXISTS agent_outbox_pending
                 ON agent_outbox (owner, agent, submission_id) WHERE run_id IS NULL;
             CREATE TABLE IF NOT EXISTS agent_outbox_details (
                 sequence INTEGER PRIMARY KEY, owner BLOB NOT NULL, agent BLOB NOT NULL, submission_id TEXT NOT NULL,
                 pin BLOB CHECK (length(pin) = 32),
                 UNIQUE (owner, agent, submission_id),
                 FOREIGN KEY (owner, agent, submission_id) REFERENCES agent_outbox (owner, agent, submission_id)
             );
             CREATE TABLE IF NOT EXISTS runner_assignments (
                 owner BLOB NOT NULL, agent BLOB NOT NULL, run_id TEXT NOT NULL, attempt_id TEXT NOT NULL,
                 PRIMARY KEY (owner, agent, run_id, attempt_id)
             ) WITHOUT ROWID;
             CREATE TABLE IF NOT EXISTS agent_runs (
                 owner BLOB NOT NULL, run_id TEXT NOT NULL, client BLOB NOT NULL,
                 submission_id TEXT NOT NULL, text TEXT NOT NULL, runner BLOB, attempt_id TEXT,
                 PRIMARY KEY (owner, run_id), UNIQUE (owner, client, submission_id),
                 CHECK ((runner IS NULL) = (attempt_id IS NULL))
             ) WITHOUT ROWID;
             CREATE TABLE IF NOT EXISTS agent_run_inputs (
                 owner BLOB NOT NULL, run_id TEXT NOT NULL, scope TEXT NOT NULL, commit_hash BLOB NOT NULL CHECK (length(commit_hash) = 32),
                 PRIMARY KEY (owner, run_id), UNIQUE (owner, scope),
                 FOREIGN KEY (owner, run_id) REFERENCES agent_runs (owner, run_id)
             ) WITHOUT ROWID;
             CREATE TABLE IF NOT EXISTS agent_deliveries (
                 cursor INTEGER PRIMARY KEY AUTOINCREMENT,
                 owner BLOB NOT NULL, run_id TEXT NOT NULL, runner BLOB, report_id TEXT, delivery BLOB NOT NULL,
                 UNIQUE (owner, run_id, report_id),
                 FOREIGN KEY (owner, run_id) REFERENCES agent_runs (owner, run_id)
             );
             CREATE INDEX IF NOT EXISTS agent_deliveries_read
                 ON agent_deliveries (owner, run_id, cursor) WHERE runner IS NULL;
             CREATE INDEX IF NOT EXISTS agent_deliveries_poll
                 ON agent_deliveries (owner, runner, cursor) WHERE runner IS NOT NULL;
             CREATE TABLE IF NOT EXISTS agent_decisions (
                 owner BLOB NOT NULL, run_id TEXT NOT NULL, decision_id TEXT NOT NULL,
                 report_cursor INTEGER NOT NULL REFERENCES agent_deliveries (cursor),
                 expires_ms INTEGER NOT NULL, allow INTEGER,
                 PRIMARY KEY (owner, run_id, decision_id),
                 FOREIGN KEY (owner, run_id) REFERENCES agent_runs (owner, run_id)
             ) WITHOUT ROWID;",
        ).map_err(db_error)?;
        placement::init(&db)?;
        executor::init(&db)?;
        client::init(&db)?;
        source::init(&db)?;
        source_outbox::init(&db)?;
        Ok(Self { owner, db: Mutex::new(db) })
    }

    fn owner(&self) -> &[u8] { self.owner.as_bytes() }

    pub(crate) fn queue(&self, agent: NodeId, id: &str, text: &str) -> Result<()> {
        self.queue_pinned(agent, id, text, None)
    }

    pub(crate) fn queue_pinned(&self, agent: NodeId, id: &str, text: &str, pin: Option<HistoryHash>) -> Result<()> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let owner = self.owner();
        let agent: &[u8] = agent.as_bytes();
        let pin = pin.as_ref().map(|hash| hash.as_slice());
        if tx.query_row(
            "SELECT EXISTS(SELECT 1 FROM agent_source_outbox WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3)",
            params![owner, agent, id], |row| row.get::<_, bool>(0),
        ).map_err(db_error)? {
            return fail(Errc::Conflict, "submission ID already has different text or input");
        }
        let inserted = tx.execute(
            "INSERT INTO agent_outbox (owner, agent, submission_id, text) VALUES (?1, ?2, ?3, ?4)
             ON CONFLICT (owner, agent, submission_id) DO NOTHING",
            params![owner, agent, id, text],
        ).map_err(db_error)?;
        if inserted != 0 {
            tx.execute(
                "INSERT INTO agent_outbox_details (owner, agent, submission_id, pin, sequence) VALUES (?1, ?2, ?3, ?4, ?5)",
                params![owner, agent, id, pin, source_outbox::next_sequence(&tx)?],
            ).map_err(db_error)?;
        } else if !tx.query_row(
            "SELECT o.text = ?4 AND d.pin IS ?5 FROM agent_outbox o
             LEFT JOIN agent_outbox_details d USING (owner, agent, submission_id)
             WHERE o.owner = ?1 AND o.agent = ?2 AND o.submission_id = ?3",
            params![owner, agent, id, text, pin], |row| row.get::<_, bool>(0),
        ).map_err(db_error)? {
            return fail(Errc::Conflict, "submission ID already has different text or input");
        }
        tx.commit().map_err(db_error)
    }

    pub(crate) fn accepted(&self, agent: NodeId, id: &str, run_id: &str, source_only: bool) -> Result<()> {
        let update = if source_only {
            "UPDATE agent_source_outbox SET run_id = ?4 WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3
             AND (run_id IS NULL OR run_id = ?4)"
        } else {
            "UPDATE agent_outbox SET run_id = ?4 WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3
             AND (run_id IS NULL OR run_id = ?4)"
        };
        let updated = self.db.locked().execute(update, params![self.owner(), agent.as_bytes().as_slice(), id, run_id]).map_err(db_error)?;
        if updated == 0 { return fail(Errc::Conflict, "receipt does not match the queued submission"); }
        Ok(())
    }

    pub(crate) fn pending(&self, agent: NodeId) -> Result<Vec<AgentSubmission>> {
        let db = self.db.locked();
        let mut stmt = db.prepare(
            "SELECT o.submission_id, o.text FROM agent_outbox o
             LEFT JOIN agent_outbox_details d USING (owner, agent, submission_id)
             WHERE o.owner = ?1 AND o.agent = ?2 AND o.run_id IS NULL AND d.pin IS NULL ORDER BY o.submission_id",
        ).map_err(db_error)?;
        let rows = stmt.query_map(params![self.owner(), agent.as_bytes().as_slice()], |row| {
            Ok(AgentSubmission { submission_id: row.get(0)?, text: row.get(1)? })
        }).map_err(db_error)?;
        rows.collect::<rusqlite::Result<_>>().map_err(db_error)
    }

    pub(crate) fn submissions(&self, agent: NodeId) -> Result<Vec<ClientSubmission>> {
        let db = self.db.locked();
        // Rows from older versions have no recorded order; show them first by ID.
        let mut stmt = db.prepare(
            "SELECT o.submission_id, o.text, o.run_id, d.pin, 0 AS source_only, d.sequence FROM agent_outbox o
             LEFT JOIN agent_outbox_details d USING (owner, agent, submission_id) WHERE o.owner = ?1 AND o.agent = ?2
             UNION ALL
             SELECT submission_id, text, run_id, version, 1, sequence FROM agent_source_outbox WHERE owner = ?1 AND agent = ?2
             ORDER BY sequence, submission_id",
        ).map_err(db_error)?;
        let rows = stmt.query_map(params![self.owner(), agent.as_bytes().as_slice()], read_submission).map_err(db_error)?;
        rows.collect::<rusqlite::Result<_>>().map_err(db_error)
    }

    pub(crate) fn submission(&self, agent: NodeId, id: &str) -> Result<Option<ClientSubmission>> {
        self.db.locked().query_row(
            "SELECT o.submission_id, o.text, o.run_id, d.pin, 0 FROM agent_outbox o
             LEFT JOIN agent_outbox_details d USING (owner, agent, submission_id)
             WHERE o.owner = ?1 AND o.agent = ?2 AND o.submission_id = ?3
             UNION ALL
             SELECT submission_id, text, run_id, version, 1 FROM agent_source_outbox WHERE owner = ?1 AND agent = ?2 AND submission_id = ?3",
            params![self.owner(), agent.as_bytes().as_slice(), id], read_submission,
        ).optional().map_err(db_error)
    }

    pub(crate) fn remember_assignment(&self, agent: NodeId, run_id: &str, attempt: &str) -> Result<()> {
        self.db.locked().execute("INSERT INTO runner_assignments VALUES (?1, ?2, ?3, ?4) ON CONFLICT DO NOTHING",
            params![self.owner(), agent.as_bytes().as_slice(), run_id, attempt]).map_err(db_error)?;
        Ok(())
    }

    pub(crate) fn require_assignment(&self, run: &crate::HistoryRun, attempt: &str) -> Result<()> {
        if let Some(running) = self.managed_running(run, attempt)? {
            return if running { Ok(()) } else { fail(Errc::PermissionDenied, "this managed attempt is not running on this node") };
        }
        let held: bool = self.db.locked().query_row("SELECT EXISTS (SELECT 1 FROM runner_assignments WHERE owner=?1 AND agent=?2 AND run_id=?3 AND attempt_id=?4)",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt], |r| r.get(0)).map_err(db_error)?;
        if !held { return fail(Errc::PermissionDenied, "this node did not receive this run and attempt assignment"); }
        Ok(())
    }

    pub(crate) fn assign(&self, run_id: &str, runner: NodeId) -> Result<String> {
        let owner = self.owner();
        let runner: &[u8] = runner.as_bytes();
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let current = tx.query_row(
            "SELECT runner IS NOT NULL, CASE WHEN runner = ?3 THEN attempt_id END,
                EXISTS (SELECT 1 FROM agent_run_inputs i WHERE i.owner = r.owner AND i.run_id = r.run_id)
             FROM agent_runs r WHERE owner = ?1 AND run_id = ?2",
            params![owner, run_id, runner], |row| Ok((row.get::<_, bool>(0)?, row.get::<_, Option<String>>(1)?, row.get::<_, bool>(2)?)),
        ).optional().map_err(db_error)?;
        let Some((assigned, same_attempt, pinned)) = current else { return fail(Errc::NotFound, "unknown agent run"); };
        if pinned { return fail(Errc::Conflict, "a run with pinned input requires a managed task plan"); }
        placement::reject_planned_assignment(&tx, owner, run_id)?;
        if let Some(attempt) = same_attempt { return Ok(attempt); }
        if assigned { return fail(Errc::Conflict, "agent run is already assigned to a different runner"); }
        placement::require_legacy_capacity(&tx, owner)?;

        let attempt_id = random_hex(16);
        let text = tx.query_row(
            "UPDATE agent_runs SET runner = ?3, attempt_id = ?4 WHERE owner = ?1 AND run_id = ?2 RETURNING text",
            params![owner, run_id, runner, attempt_id], |row| row.get(0),
        ).map_err(db_error)?;
        let delivery = AgentDelivery { cursor: 0, run_id: run_id.into(), attempt_id, body: Some(DeliveryBody::Assignment(text)) };
        append_delivery(&tx, owner, Some(runner), &delivery)?;
        tx.commit().map_err(db_error)?;
        Ok(delivery.attempt_id)
    }

    pub(crate) fn apply(&self, peer: NodeId, request: AgentRequest) -> Result<AgentReply> {
        match request {
            AgentRequest::Connect => fail(Errc::Protocol, "connection checks do not use the agent store"),
            AgentRequest::Runner(_) => fail(Errc::Protocol, "runner operations require the authenticated runner handler"),
            AgentRequest::Submit { submission_id, text } => self.submit(peer, submission_id, &text, None),
            AgentRequest::SubmitPinned { .. } => fail(Errc::Protocol, "pinned submissions require verified input"),
            AgentRequest::SubmitSource { submission_id, text, version } => {
                let pin = InputPin { run_id: crate::source::scope(peer, &submission_id)?,
                    commit: version.to_vec(), source: peer.as_bytes().to_vec() };
                self.submit(peer, submission_id, &text, Some(pin))
            }
            AgentRequest::Read { run_id, after } => self.next_delivery(
                "SELECT delivery, cursor FROM agent_deliveries
                 WHERE owner = ?1 AND run_id = ?2 AND cursor > ?3 AND runner IS NULL ORDER BY cursor LIMIT 1",
                run_id, after,
            ),
            AgentRequest::Poll { after } => self.next_delivery(
                "SELECT d.delivery, d.cursor FROM agent_deliveries d
                 WHERE d.owner = ?1 AND d.runner = ?2 AND d.cursor > ?3
                 AND NOT EXISTS (
                     SELECT 1 FROM agent_run_attempts a
                     WHERE a.owner = d.owner AND a.run_id = d.run_id AND a.assignment_cursor = d.cursor
                     AND a.phase = 3 AND NOT a.uncertain AND length(a.checkpoint) = 0
                 )
                 AND NOT EXISTS (
                     SELECT 1 FROM agent_runs r JOIN agent_run_attempts a USING (owner, run_id, attempt_id)
                     WHERE r.owner = d.owner AND r.run_id = d.run_id
                     AND (a.phase NOT IN (1, 2) OR d.cursor < a.assignment_cursor)
                 ) ORDER BY d.cursor LIMIT 1",
                peer.as_bytes().as_slice(), after,
            ),
            AgentRequest::Report { run_id, attempt_id, event_id, body } => self.report(peer, run_id, attempt_id, AgentReport { event_id, body: Some(body), checkpoint: None }),
            AgentRequest::Checkpoint { run_id, attempt_id, commit } => {
                use std::fmt::Write;
                let mut event_id = String::with_capacity(11 + 64);
                event_id.push_str("checkpoint:");
                for b in commit { write!(event_id, "{b:02x}").unwrap(); }
                // Older readers still receive a normal progress event and advance their cursor.
                let event = AgentReport { event_id, body: Some(ReportBody::Progress("Checkpoint saved".into())), checkpoint: Some(crate::CheckpointRef { producer: peer.as_bytes().to_vec(), commit: commit.to_vec() }) };
                self.report(peer, run_id, attempt_id, event)
            }
            AgentRequest::Decide { run_id, decision_id, allow } => self.decide(run_id, decision_id, allow),
            AgentRequest::DecisionState { run_id, decision_id } => self.decision_state(&run_id, decision_id),
        }
    }

    pub(crate) fn pinned_receipt(&self, client: NodeId, id: &str, text: &str, scope: &str, commit: HistoryHash) -> Result<Option<AgentReceipt>> {
        // An exact retry can return its original durable receipt without re-reading immutable files.
        Ok(saved_run(&self.db.locked(), self.owner(), client, id, text, Some((scope, &commit)))?
            .map(|run_id| AgentReceipt { submission_id: id.into(), run_id }))
    }

    pub(crate) fn submit(&self, client: NodeId, submission_id: String, text: &str, pin: Option<InputPin>) -> Result<AgentReply> {
        let owner = self.owner();
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let input = pin.as_ref().map(|p| (p.run_id.as_str(), p.commit.as_slice()));
        let run_id = match saved_run(&tx, owner, client, &submission_id, text, input)? {
            Some(run_id) => run_id,
            None => {
                let run_id = random_hex(16);
                tx.execute(
                    "INSERT INTO agent_runs (owner, run_id, client, submission_id, text) VALUES (?1, ?2, ?3, ?4, ?5)",
                    params![owner, run_id, client.as_bytes().as_slice(), submission_id, text],
                ).map_err(db_error)?;
                if let Some(pin) = &pin {
                    tx.execute(
                        "INSERT INTO agent_run_inputs (owner, run_id, scope, commit_hash) VALUES (?1, ?2, ?3, ?4)",
                        params![owner, run_id, pin.run_id, pin.commit],
                    ).map_err(db_error)?;
                }
                placement::plan_submission(&tx, owner, &run_id, text.len(), pin)?;
                run_id
            }
        };
        tx.commit().map_err(db_error)?;
        Ok(AgentReply::Receipt(AgentReceipt { submission_id, run_id }))
    }

    fn next_delivery(&self, query: &str, target: impl ToSql, after: u64) -> Result<AgentReply> {
        let Ok(after) = i64::try_from(after) else { return Ok(AgentReply::Empty); };
        let delivery = self.db.locked().query_row(query, params![self.owner(), target, after], read_delivery)
            .optional().map_err(db_error)?;
        Ok(delivery.map_or(AgentReply::Empty, AgentReply::Delivery))
    }

    fn report(&self, runner: NodeId, run_id: String, attempt_id: String, event: AgentReport) -> Result<AgentReply> {
        let owner = self.owner();
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let route = placement::report_route(&tx, owner, runner, &run_id, &attempt_id)?;
        if route == placement::ReportRoute::Inactive && event.checkpoint.is_none() {
            return fail(Errc::PermissionDenied, "reports require a running attempt");
        }

        let saved = tx.query_row(
            "SELECT delivery, cursor FROM agent_deliveries WHERE owner = ?1 AND run_id = ?2 AND report_id = ?3",
            params![owner, run_id, event.event_id], read_delivery,
        ).optional().map_err(db_error)?;
        if let Some(saved) = saved {
            if saved.attempt_id == attempt_id && matches!(saved.body, Some(DeliveryBody::Report(report)) if report == event) {
                return Ok(AgentReply::Recorded);
            }
            return fail(Errc::Conflict, "report ID already has different content");
        }
        if route == placement::ReportRoute::Inactive {
            return fail(Errc::PermissionDenied, "reports require a running attempt");
        }
        if route == placement::ReportRoute::Running {
            placement::note_report(&tx, owner, &run_id, &attempt_id, &event)?;
        }
        let delivery = AgentDelivery {
            cursor: 0, run_id, attempt_id, body: Some(DeliveryBody::Report(event)),
        };
        append_delivery(&tx, owner, None, &delivery)?;
        tx.commit().map_err(db_error)?;
        Ok(AgentReply::Recorded)
    }

    fn decision_state(&self, run_id: &str, decision_id: String) -> Result<AgentReply> {
        let allow = self.db.locked().query_row(
            "SELECT allow FROM agent_decisions WHERE owner = ?1 AND run_id = ?2 AND decision_id = ?3",
            params![self.owner(), run_id, decision_id], |row| row.get::<_, Option<bool>>(0),
        ).optional().map_err(db_error)?;
        match allow {
            Some(Some(allow)) => Ok(AgentReply::Decided(AgentDisposition { decision_id, allow })),
            Some(None) => Ok(AgentReply::Empty),
            None => fail(Errc::NotFound, "unknown agent decision"),
        }
    }

    fn decide(&self, run_id: String, decision_id: String, allow: bool) -> Result<AgentReply> {
        let owner = self.owner();
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let saved = tx.query_row(
            "SELECT d.delivery, d.cursor, q.allow, q.expires_ms, r.runner, r.attempt_id, a.phase
             FROM agent_decisions q JOIN agent_deliveries d ON d.cursor = q.report_cursor
             JOIN agent_runs r ON r.owner = q.owner AND r.run_id = q.run_id
             LEFT JOIN agent_run_attempts a ON a.owner = r.owner AND a.run_id = r.run_id AND a.attempt_id = r.attempt_id
             WHERE q.owner = ?1 AND q.run_id = ?2 AND q.decision_id = ?3",
            params![owner, run_id, decision_id],
            |row| Ok((read_delivery(row)?, row.get::<_, Option<bool>>(2)?, row.get::<_, i64>(3)?,
                row.get::<_, Vec<u8>>(4)?, row.get::<_, String>(5)?, row.get::<_, Option<i32>>(6)?)),
        ).optional().map_err(db_error)?;
        let Some((request, saved, expires, runner, attempt_id, phase)) = saved else {
            return fail(Errc::NotFound, "unknown agent decision");
        };
        if let Some(allow) = saved {
            return Ok(AgentReply::Decided(AgentDisposition { decision_id, allow }));
        }
        if request.attempt_id != attempt_id || phase.is_some_and(|p| p != crate::RunPhase::Running as i32) {
            return fail(Errc::Conflict, "the requesting attempt is no longer running");
        }
        if expires <= now_ms() {
            return fail(Errc::Conflict, "the decision request has expired");
        }
        tx.execute(
            "UPDATE agent_decisions SET allow = ?4 WHERE owner = ?1 AND run_id = ?2 AND decision_id = ?3 AND allow IS NULL",
            params![owner, run_id, decision_id, allow],
        ).map_err(db_error)?;
        let disposition = AgentDisposition { decision_id, allow };
        let delivery = AgentDelivery { cursor: 0, run_id, attempt_id, body: Some(DeliveryBody::Decision(disposition.clone())) };
        append_delivery(&tx, owner, Some(&runner), &delivery)?;
        tx.commit().map_err(db_error)?;
        Ok(AgentReply::Decided(disposition))
    }
}

fn read_submission(row: &Row<'_>) -> rusqlite::Result<ClientSubmission> {
    Ok(ClientSubmission { submission_id: row.get(0)?, text: row.get(1)?, run_id: row.get(2)?, input: row.get(3)?, source_only: row.get(4)? })
}

fn saved_run(db: &Connection, owner: &[u8], client: NodeId, id: &str, text: &str, input: Option<(&str, &[u8])>) -> Result<Option<String>> {
    let (scope, commit) = input.unzip();
    let saved = db.query_row(
        "SELECT r.run_id, r.text = ?4 AND i.commit_hash IS ?5 AND i.scope IS ?6
         FROM agent_runs r LEFT JOIN agent_run_inputs i USING (owner, run_id)
         WHERE r.owner = ?1 AND r.client = ?2 AND r.submission_id = ?3",
        params![owner, client.as_bytes().as_slice(), id, text, commit, scope],
        |row| Ok((row.get::<_, String>(0)?, row.get::<_, bool>(1)?)),
    ).optional().map_err(db_error)?;
    match saved {
        Some((run_id, true)) => Ok(Some(run_id)),
        Some((_, false)) => fail(Errc::Conflict, "submission ID already has different text or input"),
        None => Ok(None),
    }
}

fn append_delivery(tx: &Transaction<'_>, owner: &[u8], runner: Option<&[u8]>, delivery: &AgentDelivery) -> Result<()> {
    let report = match &delivery.body {
        Some(DeliveryBody::Report(report)) => Some(report),
        _ => None,
    };
    check_delivery_size(delivery)?;
    tx.execute(
        "INSERT INTO agent_deliveries (owner, run_id, runner, report_id, delivery) VALUES (?1, ?2, ?3, ?4, ?5)",
        params![owner, delivery.run_id, runner, report.map(|report| report.event_id.as_str()), delivery.encode_to_vec()],
    ).map_err(db_error)?;
    if let Some(ReportBody::DecisionRequested(decision)) = report.and_then(|report| report.body.as_ref()) {
        record_decision(tx, owner, delivery, decision)?;
    }
    Ok(())
}

fn record_decision(tx: &Transaction<'_>, owner: &[u8], delivery: &AgentDelivery, decision: &AgentDecision) -> Result<()> {
    let inserted = tx.execute(
        "INSERT INTO agent_decisions (owner, run_id, decision_id, report_cursor, expires_ms) VALUES (?1, ?2, ?3, ?4, ?5)
         ON CONFLICT (owner, run_id, decision_id) DO NOTHING",
        params![owner, delivery.run_id, decision.decision_id, tx.last_insert_rowid(), decision.expires_ms],
    ).map_err(db_error)?;
    if inserted == 0 {
        let saved = tx.query_row(
            "SELECT d.delivery, d.cursor FROM agent_deliveries d JOIN agent_decisions a ON a.report_cursor = d.cursor
             WHERE a.owner = ?1 AND a.run_id = ?2 AND a.decision_id = ?3",
            params![owner, delivery.run_id, decision.decision_id], read_delivery,
        ).map_err(db_error)?;
        if saved.attempt_id != delivery.attempt_id
            || !matches!(saved.body, Some(DeliveryBody::Report(AgentReport { body: Some(ReportBody::DecisionRequested(saved)), .. })) if &saved == decision)
        {
            return fail(Errc::Conflict, "decision ID already has different parameters");
        }
    }
    Ok(())
}

fn read_delivery(row: &Row<'_>) -> rusqlite::Result<AgentDelivery> {
    let bytes = match row.get_ref(0)? {
        ValueRef::Blob(bytes) => bytes,
        value => return Err(rusqlite::Error::InvalidColumnType(0, "delivery".into(), value.data_type())),
    };
    let mut delivery = AgentDelivery::decode(bytes).map_err(|error| {
        rusqlite::Error::FromSqlConversionFailure(0, rusqlite::types::Type::Blob, Box::new(error))
    })?;
    delivery.cursor = row.get::<_, i64>(1)? as u64;
    Ok(delivery)
}

fn db_error(error: rusqlite::Error) -> Error { Error::new(Errc::Io, format!("agent database: {error}")) }
