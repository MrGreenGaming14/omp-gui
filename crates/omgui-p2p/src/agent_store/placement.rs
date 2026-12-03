use super::{AgentStore, append_delivery, db_error};
use crate::protocols::agent::check_managed_size;
use crate::runner::{effects_overlap, key};
use crate::{AgentDelivery, AgentReport, Bid, DeliveryBody, EndAttempt, Handoff, HistoryHash, HistoryRun, InputPin, ManagedAssignment, NodeId, ReportBody, ResumePoint, RunAttempt, RunPhase, RunState, TaskSpec};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::text::random_hex;
use omgui_util::time::now_ms;
use prost::Message;
use rusqlite::{Connection, OptionalExtension, Row, TransactionBehavior, params};
use std::cmp::Reverse;
use std::collections::HashMap;

const WAITING: i32 = RunPhase::Waiting as i32;
const ASSIGNED: i32 = RunPhase::Assigned as i32;
const RUNNING: i32 = RunPhase::Running as i32;
const STOPPED: i32 = RunPhase::Stopped as i32;
const COMPLETED: i32 = RunPhase::Completed as i32;
const NO_RUNNER: &str = "waiting for an eligible runner";
const ATTEMPT_ID_BYTES: usize = 16;

pub(super) fn init(db: &Connection) -> Result<()> {
    db.execute_batch(
        "CREATE TABLE IF NOT EXISTS agent_default_plan (
             owner BLOB PRIMARY KEY NOT NULL, spec BLOB NOT NULL
         ) WITHOUT ROWID;
         CREATE TABLE IF NOT EXISTS agent_run_plans (
             owner BLOB NOT NULL, run_id TEXT NOT NULL, spec BLOB NOT NULL, waiting_reason TEXT NOT NULL,
             PRIMARY KEY (owner, run_id), FOREIGN KEY (owner, run_id) REFERENCES agent_runs (owner, run_id)
         ) WITHOUT ROWID;
         CREATE TABLE IF NOT EXISTS agent_run_attempts (
             owner BLOB NOT NULL, run_id TEXT NOT NULL, attempt_id TEXT NOT NULL,
             runner BLOB NOT NULL, previous TEXT,
             phase INTEGER NOT NULL CHECK (phase IN (1, 2, 3, 4)),
             assignment_cursor INTEGER NOT NULL REFERENCES agent_deliveries (cursor),
             missing_bytes BLOB NOT NULL CHECK (length(missing_bytes) = 8),
             checkpoint BLOB NOT NULL DEFAULT X'', reason TEXT NOT NULL DEFAULT '', last_step TEXT NOT NULL DEFAULT '',
             confirmed_ms INTEGER NOT NULL, uncertain INTEGER NOT NULL DEFAULT 0, end_without_pin INTEGER NOT NULL DEFAULT 0,
             PRIMARY KEY (owner, run_id, attempt_id), UNIQUE (owner, run_id, previous),
             FOREIGN KEY (owner, run_id) REFERENCES agent_run_plans (owner, run_id),
             FOREIGN KEY (owner, run_id, previous) REFERENCES agent_run_attempts (owner, run_id, attempt_id)
         ) WITHOUT ROWID;
         CREATE INDEX IF NOT EXISTS agent_run_attempts_reserved ON agent_run_attempts (owner, run_id)
             WHERE phase IN (1, 2) OR uncertain;",
    ).map_err(db_error)
}

impl AgentStore {
    pub(crate) fn set_default_plan(&self, spec: Option<&TaskSpec>) -> Result<()> {
        let owner = self.owner();
        if let Some(spec) = spec {
            if spec.inputs.iter().any(|pin| crate::source::is_source(&pin.run_id)) {
                return fail(Errc::InvalidArgument, "a default plan cannot select an owner-only source");
            }
            spec.validate()?;
            self.db.locked().execute(
                "INSERT INTO agent_default_plan VALUES (?1, ?2) ON CONFLICT (owner) DO UPDATE SET spec = excluded.spec",
                params![owner, spec.encode_to_vec()],
            ).map_err(db_error)?;
        } else {
            self.db.locked().execute("DELETE FROM agent_default_plan WHERE owner = ?1", [owner]).map_err(db_error)?;
        }
        Ok(())
    }

    pub(crate) fn plan(&self, run_id: &str, mut spec: TaskSpec) -> Result<TaskSpec> {
        spec.validate()?;
        let owner = self.owner();
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let row = tx.query_row(
            "SELECT r.runner IS NOT NULL, p.spec, length(CAST(r.text AS BLOB)), i.scope, i.commit_hash, r.client
             FROM agent_runs r LEFT JOIN agent_run_plans p USING (owner, run_id)
             LEFT JOIN agent_run_inputs i USING (owner, run_id)
             WHERE r.owner = ?1 AND r.run_id = ?2",
            params![owner, run_id], |r| {
                let scope: Option<String> = r.get(3)?;
                let pin = scope.map(|run_id| -> rusqlite::Result<_> {
                    let source = if crate::source::is_source(&run_id) { r.get(5)? } else { owner.to_vec() };
                    Ok(InputPin { run_id, commit: r.get(4)?, source })
                }).transpose()?;
                Ok((r.get::<_, bool>(0)?, r.get::<_, Option<Vec<u8>>>(1)?, r.get::<_, i64>(2)?, pin))
            },
        ).optional().map_err(db_error)?;
        let Some((assigned, saved, text_len, pin)) = row else { return fail(Errc::NotFound, "unknown agent run"); };
        bind_input(&mut spec, pin)?;
        if let Some(saved) = saved {
            return if decode_spec(&saved)? == spec { Ok(spec) }
                else { fail(Errc::Conflict, "this run already has a different task specification") };
        }
        if assigned { return fail(Errc::Conflict, "this run has a manual assignment"); }
        check_managed_size(run_id.len(), ATTEMPT_ID_BYTES * 2, text_len as usize, &spec)?;
        insert_plan(&tx, owner, run_id, &spec.encode_to_vec())?;
        tx.commit().map_err(db_error)?;
        Ok(spec)
    }

    pub(crate) fn spec(&self, run_id: &str) -> Result<TaskSpec> {
        load_spec(&self.db.locked(), self.owner(), run_id)
    }

    pub(crate) fn may_read_input(&self, peer: NodeId, scope: &HistoryRun) -> Result<bool> {
        if scope.agent != self.owner || crate::source::is_source(&scope.run_id) { return Ok(false); }
        self.db.locked().query_row(
            "SELECT EXISTS (
                SELECT 1 FROM agent_run_inputs i JOIN agent_runs r USING (owner, run_id)
                JOIN agent_run_attempts a USING (owner, run_id, attempt_id)
                WHERE i.owner = ?1 AND i.scope = ?2 AND r.runner = ?3 AND a.runner = ?3 AND a.phase IN (?4, ?5)
             )",
            params![self.owner(), scope.run_id, peer.as_bytes().as_slice(), ASSIGNED, RUNNING],
            |r| r.get(0),
        ).map_err(db_error)
    }

    pub(crate) fn may_quote_input(&self, task: &str, scope: &HistoryRun, pin: HistoryHash) -> Result<bool> {
        if scope.agent != self.owner || crate::source::is_source(&scope.run_id) { return Ok(false); }
        self.db.locked().query_row(
            "SELECT EXISTS (
                SELECT 1 FROM agent_run_inputs i JOIN agent_runs r USING (owner, run_id)
                JOIN agent_run_plans p USING (owner, run_id)
                LEFT JOIN agent_run_attempts a USING (owner, run_id, attempt_id)
                WHERE i.owner = ?1 AND i.run_id = ?2 AND i.scope = ?3 AND i.commit_hash = ?4
                AND (r.attempt_id IS NULL OR (a.phase = ?5 AND NOT a.uncertain AND length(a.checkpoint) = 32))
             )",
            params![self.owner(), task, scope.run_id, pin.as_slice(), STOPPED], |r| r.get(0),
        ).map_err(db_error)
    }

    pub(crate) fn waiting(&self) -> Result<Vec<String>> {
        let db = self.db.locked();
        let mut stmt = db.prepare(
            "SELECT r.run_id FROM agent_runs r JOIN agent_run_plans p USING (owner, run_id)
             WHERE r.owner = ?1 AND r.attempt_id IS NULL ORDER BY r.run_id",
        ).map_err(db_error)?;
        let rows = stmt.query_map([self.owner()], |r| r.get(0)).map_err(db_error)?;
        rows.collect::<rusqlite::Result<_>>().map_err(db_error)
    }

    pub(crate) fn run_state(&self, run_id: &str) -> Result<RunState> {
        current_state(&self.db.locked(), self.owner(), run_id)
    }

    pub(crate) fn handoff_replay(&self, h: &Handoff) -> Result<Option<RunState>> {
        verify_handoff(&self.db.locked(), self.owner(), h)
    }

    pub(crate) fn place(&self, run_id: &str, handoff: Option<&Handoff>, bids: &[(NodeId, Bid, u64)], fallback: &str,
                        enrolled: impl Fn(NodeId) -> bool) -> Result<RunState> {
        let owner = self.owner();
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        if let Some(h) = handoff {
            if h.run_id != run_id { return fail(Errc::Conflict, "handoff belongs to a different run"); }
            if let Some(saved) = verify_handoff(&tx, owner, h)? { return Ok(saved); }
        }
        let mut state = current_state(&tx, owner, run_id)?;
        if handoff.is_none() && state.phase != WAITING { return Ok(state); }
        let spec = load_spec(&tx, owner, run_id)?;
        let source_owner = spec.source_owner()?;
        let target = source_owner.as_ref().map(|key| key.as_bytes().as_slice()).or_else(|| handoff.map(|h| h.target.as_slice()));
        let now = now_ms();
        let candidate = if source_owner.is_some_and(|owner| !bids.iter().any(|(peer, bid, _)| *peer == owner && bid.reason.is_empty())) {
            Err(fallback)
        } else {
            match reservations(&tx, owner, &spec)? {
                Ok(usage) => choose(&spec, bids, now, target, &usage, &enrolled, fallback),
                Err(reason) => Err(reason),
            }
        };
        let (runner, bid) = match candidate {
            Ok(winner) => winner,
            Err(reason) => {
                if handoff.is_some() { return fail(Errc::Conflict, reason); }
                tx.execute("UPDATE agent_run_plans SET waiting_reason = ?3 WHERE owner = ?1 AND run_id = ?2", params![owner, run_id, reason]).map_err(db_error)?;
                tx.commit().map_err(db_error)?;
                state.reason = reason.into();
                return Ok(state);
            }
        };
        let attempt_id = random_hex(ATTEMPT_ID_BYTES);
        let text = tx.query_row(
            "UPDATE agent_runs SET runner = ?3, attempt_id = ?4 WHERE owner = ?1 AND run_id = ?2 RETURNING text",
            params![owner, run_id, runner.as_bytes().as_slice(), attempt_id], |r| r.get(0),
        ).map_err(db_error)?;
        let resume = handoff.map(|h| ResumePoint { attempt_id: h.previous.clone(), checkpoint: h.checkpoint.clone(), source: h.source.clone() });
        let assignment = ManagedAssignment { text, spec: Some(spec), resume };
        let delivery = AgentDelivery { cursor: 0, run_id: run_id.into(), attempt_id, body: Some(DeliveryBody::Managed(assignment)) };
        append_delivery(&tx, owner, Some(runner.as_bytes()), &delivery)?;
        tx.execute(
            "INSERT INTO agent_run_attempts (owner, run_id, attempt_id, runner, previous, phase, assignment_cursor, missing_bytes, confirmed_ms)
             VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)",
            params![owner, run_id, delivery.attempt_id, runner.as_bytes().as_slice(), handoff.map(|h| h.previous.as_str()),
                ASSIGNED, tx.last_insert_rowid(), bid.missing_bytes.to_le_bytes().as_slice(), now],
        ).map_err(db_error)?;
        tx.commit().map_err(db_error)?;
        Ok(RunState { run_id: delivery.run_id, phase: ASSIGNED, runner: runner.as_bytes().to_vec(), attempt_id: delivery.attempt_id,
            confirmed_ms: now, ..RunState::default() })
    }

    pub(crate) fn begin(&self, peer: NodeId, a: &RunAttempt) -> Result<()> {
        let owner = self.owner();
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let phase: Option<i32> = tx.query_row(
            "SELECT a.phase FROM agent_runs r JOIN agent_run_attempts a USING (owner, run_id, attempt_id)
             WHERE r.owner = ?1 AND r.run_id = ?2 AND r.attempt_id = ?3 AND r.runner = ?4",
            params![owner, a.run_id, a.attempt_id, peer.as_bytes().as_slice()], |r| r.get(0),
        ).optional().map_err(db_error)?;
        match phase {
            Some(RUNNING) => return Ok(()),
            Some(ASSIGNED) => {}
            _ => return fail(Errc::PermissionDenied, "begin requires the current managed assignment"),
        }
        tx.execute(
            "UPDATE agent_run_attempts SET phase = ?4, confirmed_ms = ?5 WHERE owner = ?1 AND run_id = ?2 AND attempt_id = ?3",
            params![owner, a.run_id, a.attempt_id, RUNNING, now_ms()],
        ).map_err(db_error)?;
        tx.commit().map_err(db_error)
    }

    pub(crate) fn end(&self, peer: NodeId, a: &EndAttempt) -> Result<()> {
        let owner = self.owner();
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let saved = tx.query_row(
            "SELECT a.phase, a.checkpoint, a.reason, a.uncertain, a.end_without_pin, a.attempt_id = r.attempt_id
             FROM agent_run_attempts a JOIN agent_runs r USING (owner, run_id)
             WHERE a.owner = ?1 AND a.run_id = ?2 AND a.attempt_id = ?3 AND a.runner = ?4",
            params![owner, a.run_id, a.attempt_id, peer.as_bytes().as_slice()],
            |r| Ok((r.get::<_, i32>(0)?, r.get::<_, Vec<u8>>(1)?, r.get::<_, String>(2)?, r.get::<_, bool>(3)?, r.get::<_, bool>(4)?, r.get::<_, bool>(5)?)),
        ).optional().map_err(db_error)?;
        let Some((phase, pin, reason, uncertain, end_without_pin, current)) = saved else {
            return fail(Errc::PermissionDenied, "end requires this runner's managed assignment");
        };
        let terminal = if a.completed { COMPLETED } else { STOPPED };
        let supplied_pin = !a.checkpoint.is_empty();
        if matches!(phase, STOPPED | COMPLETED) {
            if phase == terminal && reason == a.reason && uncertain == a.uncertain
                && if end_without_pin { !supplied_pin } else { a.checkpoint == pin }
            { return Ok(()); }
            return fail(Errc::Conflict, "this attempt has a different terminal outcome");
        }
        if !current || !(phase == RUNNING || (phase == ASSIGNED && a.uncertain)) {
            return fail(Errc::Conflict, "only the current active attempt may end");
        }
        if (a.completed && a.uncertain) || (!a.uncertain && !supplied_pin) || (supplied_pin && a.checkpoint != pin) {
            return fail(Errc::Conflict, "ending this attempt requires its latest reported checkpoint");
        }
        tx.execute(
            "UPDATE agent_run_attempts SET phase = ?4, reason = ?5, confirmed_ms = ?6, uncertain = ?7, end_without_pin = ?8
             WHERE owner = ?1 AND run_id = ?2 AND attempt_id = ?3",
            params![owner, a.run_id, a.attempt_id, terminal, a.reason, now_ms(), a.uncertain, !supplied_pin],
        ).map_err(db_error)?;
        tx.commit().map_err(db_error)
    }
}

pub(super) fn plan_submission(db: &Connection, owner: &[u8], run_id: &str, text_len: usize, pin: Option<InputPin>) -> Result<()> {
    let saved: Option<Vec<u8>> = db.query_row("SELECT spec FROM agent_default_plan WHERE owner = ?1", [owner], |r| r.get(0))
        .optional().map_err(db_error)?;
    if let Some(encoded) = saved {
        let mut spec = decode_spec(&encoded)?;
        let changed = bind_input(&mut spec, pin)?;
        check_managed_size(run_id.len(), ATTEMPT_ID_BYTES * 2, text_len, &spec)?;
        let encoded = if changed { spec.encode_to_vec() } else { encoded };
        insert_plan(db, owner, run_id, &encoded)?;
    }
    Ok(())
}

fn bind_input(spec: &mut TaskSpec, pin: Option<InputPin>) -> Result<bool> {
    let source = pin.as_ref().filter(|p| crate::source::is_source(&p.run_id));
    if spec.inputs.iter().any(|p| {
        if let Some(source) = source { p != source } else { crate::source::is_source(&p.run_id) }
    }) {
        return fail(Errc::Conflict, "an owner-only task must use just the exact accepted source");
    }
    let Some(pin) = pin else { return Ok(false); };
    let mut missing = true;
    for other in spec.inputs.iter().filter(|p| p.run_id == pin.run_id) {
        if *other != pin { return fail(Errc::Conflict, "task specification conflicts with the accepted input"); }
        missing = false;
    }
    if missing {
        spec.inputs.push(pin);
        spec.validate()?;
    }
    Ok(missing)
}

fn insert_plan(db: &Connection, owner: &[u8], run_id: &str, spec: &[u8]) -> Result<()> {
    db.execute("INSERT INTO agent_run_plans VALUES (?1, ?2, ?3, ?4)", params![owner, run_id, spec, NO_RUNNER]).map_err(db_error)?;
    Ok(())
}

fn decode_spec(bytes: &[u8]) -> Result<TaskSpec> {
    TaskSpec::decode(bytes).map_err(|e| Error::new(Errc::Io, format!("invalid saved task specification: {e}")))
}

fn load_spec(db: &Connection, owner: &[u8], run_id: &str) -> Result<TaskSpec> {
    let spec: Option<Vec<u8>> = db.query_row("SELECT spec FROM agent_run_plans WHERE owner = ?1 AND run_id = ?2", params![owner, run_id], |r| r.get(0))
        .optional().map_err(db_error)?;
    match spec { Some(bytes) => decode_spec(&bytes), None => fail(Errc::NotFound, "this run has no managed task specification") }
}

fn state_row(run_id: &str, r: &Row<'_>) -> rusqlite::Result<RunState> {
    Ok(RunState { run_id: run_id.into(), phase: r.get(0)?, runner: r.get(1)?, attempt_id: r.get(2)?, checkpoint: r.get(3)?,
        reason: r.get(4)?, last_step: r.get(5)?, confirmed_ms: r.get(6)?, uncertain: r.get(7)?, reachable: None })
}

fn current_state(db: &Connection, owner: &[u8], run_id: &str) -> Result<RunState> {
    db.query_row(
        "SELECT COALESCE(a.phase, r.runner IS NOT NULL), COALESCE(r.runner, X''), COALESCE(r.attempt_id, ''),
                COALESCE(a.checkpoint, X''), COALESCE(a.reason, p.waiting_reason,
                    CASE WHEN r.runner IS NULL THEN 'awaiting authority task requirements' ELSE '' END),
                COALESCE(a.last_step, ''),
                COALESCE(a.confirmed_ms, 0), COALESCE(a.uncertain, 0)
         FROM agent_runs r LEFT JOIN agent_run_plans p USING (owner, run_id) LEFT JOIN agent_run_attempts a USING (owner, run_id, attempt_id)
         WHERE r.owner = ?1 AND r.run_id = ?2",
        params![owner, run_id], |r| state_row(run_id, r),
    ).optional().map_err(db_error)?.ok_or_else(|| Error::new(Errc::NotFound, "unknown agent run"))
}

fn verify_handoff(db: &Connection, owner: &[u8], h: &Handoff) -> Result<Option<RunState>> {
    h.validate()?;
    if load_spec(db, owner, &h.run_id)?.source_owner()?.is_some_and(|source| source.as_bytes().as_slice() != h.target) {
        return fail(Errc::PermissionDenied, "only the source owner can run this task");
    }
    let saved = db.query_row(
        "SELECT s.phase, s.runner, s.attempt_id, s.checkpoint, s.reason, s.last_step, s.confirmed_ms, s.uncertain, p.checkpoint
         FROM agent_run_attempts s JOIN agent_run_attempts p
         ON p.owner = s.owner AND p.run_id = s.run_id AND p.attempt_id = s.previous
         WHERE s.owner = ?1 AND s.run_id = ?2 AND s.previous = ?3",
        params![owner, h.run_id, h.previous], |r| Ok((state_row(&h.run_id, r)?, r.get::<_, Vec<u8>>(8)?)),
    ).optional().map_err(db_error)?;
    if let Some((successor, pin)) = saved {
        if successor.runner == h.target && pin == h.checkpoint { return Ok(Some(successor)); }
        return fail(Errc::Conflict, "this attempt already has a successor with different parameters");
    }
    let current = current_state(db, owner, &h.run_id)?;
    if current.phase != STOPPED || current.uncertain || current.attempt_id != h.previous
        || current.checkpoint != h.checkpoint || current.runner == h.target
    {
        return fail(Errc::Conflict, "handoff requires a confirmed stopped attempt, its reported pin and a different runner");
    }
    Ok(None)
}

#[derive(Default)]
struct Usage { slots: u64, memory: u128, disk: u128 }

fn legacy_active(db: &Connection, owner: &[u8]) -> Result<bool> {
    // The old protocol has no confirmed-stop operation, so it cannot release an unknown footprint.
    db.query_row(
        "SELECT EXISTS (SELECT 1 FROM agent_runs r LEFT JOIN agent_run_plans p USING (owner, run_id)
            WHERE r.owner = ?1 AND r.runner IS NOT NULL AND p.run_id IS NULL)", [owner], |r| r.get(0),
    ).map_err(db_error)
}

fn reservations(db: &Connection, owner: &[u8], spec: &TaskSpec) -> Result<std::result::Result<HashMap<NodeId, Usage>, &'static str>> {
    if legacy_active(db, owner)? { return Ok(Err("a manual assignment has unknown effects")); }
    let mut usage = HashMap::<_, Usage>::new();
    let mut stmt = db.prepare(
        "SELECT a.runner, a.missing_bytes, p.spec FROM agent_run_attempts a JOIN agent_run_plans p USING (owner, run_id)
         WHERE a.owner = ?1 AND (a.phase IN (1, 2) OR a.uncertain)",
    ).map_err(db_error)?;
    let mut rows = stmt.query([owner]).map_err(db_error)?;
    while let Some(row) = rows.next().map_err(db_error)? {
        let active = decode_spec(row.get_ref(2).map_err(db_error)?.as_blob().map_err(|e| Error::new(Errc::Io, e.to_string()))?)?;
        if effects_overlap(&active.effects, &spec.effects) { return Ok(Err("effects overlap an active or uncertain attempt")); }
        let runner: [u8; 32] = row.get(0).map_err(db_error)?;
        let missing: [u8; 8] = row.get(1).map_err(db_error)?;
        let use_ = usage.entry(key(&runner)?).or_default();
        use_.slots += 1;
        use_.memory += u128::from(active.memory_bytes);
        use_.disk += u128::from(active.disk_bytes) + u128::from(u64::from_le_bytes(missing));
    }
    Ok(Ok(usage))
}

fn choose<'a>(spec: &TaskSpec, bids: &'a [(NodeId, Bid, u64)], now: i64, target: Option<&[u8]>, usage: &HashMap<NodeId, Usage>,
              enrolled: &impl Fn(NodeId) -> bool, fallback: &'a str) -> std::result::Result<(NodeId, &'a Bid), &'a str> {
    let empty = Usage::default();
    let mut best = None;
    let mut probe_reason = None;
    let mut reservation_reason = None;
    for (runner, bid, rtt) in bids {
        if target.is_some_and(|target| target != runner.as_bytes()) { continue; }
        if !bid.reason.is_empty() {
            blocker(&mut probe_reason, &bid.reason);
            continue;
        }
        let used = usage.get(runner).unwrap_or(&empty);
        let slots = u64::from(bid.slots).saturating_sub(used.slots);
        let reason = if bid.awake_until_ms <= now { "the runner is no longer awake" }
            else if slots == 0 { "no runner slot is available" }
            else if used.memory + u128::from(spec.memory_bytes) > u128::from(bid.memory_bytes) { "not enough runner memory" }
            else if used.disk + u128::from(spec.disk_bytes) + u128::from(bid.missing_bytes) > u128::from(bid.disk_bytes) { "not enough runner disk space" }
            else if !enrolled(*runner) { "the runner's enrollment is no longer active" }
            else {
                let rank = (bid.missing_bytes, Reverse(bid.awake_until_ms), Reverse(slots), *rtt, runner.as_bytes());
                if best.as_ref().is_none_or(|(best_rank, _, _)| rank < *best_rank) { best = Some((rank, *runner, bid)); }
                continue;
            };
        blocker(&mut reservation_reason, reason);
    }
    best.map(|(_, runner, bid)| (runner, bid)).ok_or_else(|| reservation_reason.or(probe_reason)
        .unwrap_or(if fallback.is_empty() { NO_RUNNER } else { fallback }))
}

fn blocker<'a>(reason: &mut Option<&'a str>, value: &'a str) {
    if reason.is_none_or(|saved| value < saved) { *reason = Some(value); }
}

pub(super) fn reject_planned_assignment(db: &Connection, owner: &[u8], run_id: &str) -> Result<()> {
    let planned: bool = db.query_row("SELECT EXISTS (SELECT 1 FROM agent_run_plans WHERE owner = ?1 AND run_id = ?2)",
        params![owner, run_id], |r| r.get(0)).map_err(db_error)?;
    if planned { return fail(Errc::Conflict, "this run has a managed task plan"); }
    Ok(())
}

pub(super) fn require_legacy_capacity(db: &Connection, owner: &[u8]) -> Result<()> {
    let managed: bool = db.query_row(
        "SELECT EXISTS (SELECT 1 FROM agent_run_attempts WHERE owner = ?1 AND (phase IN (1, 2) OR uncertain))
            OR EXISTS (SELECT 1 FROM agent_run_plans p JOIN agent_runs r USING (owner, run_id) WHERE p.owner = ?1 AND r.attempt_id IS NULL)",
        [owner], |r| r.get(0),
    ).map_err(db_error)?;
    if managed || legacy_active(db, owner)? { return fail(Errc::Conflict, "a manual assignment could overlap existing work"); }
    Ok(())
}

#[derive(PartialEq)]
pub(super) enum ReportRoute { Legacy, Running, Inactive }

pub(super) fn report_route(db: &Connection, owner: &[u8], runner: NodeId, run_id: &str, attempt: &str) -> Result<ReportRoute> {
    let route = db.query_row(
        "SELECT r.attempt_id = ?4 AND r.runner = ?3, a.phase, a.runner = ?3
         FROM agent_runs r LEFT JOIN agent_run_attempts a ON a.owner = r.owner AND a.run_id = r.run_id AND a.attempt_id = ?4
         WHERE r.owner = ?1 AND r.run_id = ?2",
        params![owner, run_id, runner.as_bytes().as_slice(), attempt],
        |r| Ok((r.get::<_, Option<bool>>(0)?.unwrap_or(false), r.get::<_, Option<i32>>(1)?, r.get::<_, Option<bool>>(2)?.unwrap_or(false))),
    ).optional().map_err(db_error)?;
    match route {
        Some((true, None, _)) => Ok(ReportRoute::Legacy),
        Some((true, Some(RUNNING), true)) => Ok(ReportRoute::Running),
        Some((_, Some(_), true)) => Ok(ReportRoute::Inactive),
        _ => fail(Errc::PermissionDenied, "report does not match this runner's assignment"),
    }
}

pub(super) fn note_report(db: &Connection, owner: &[u8], run_id: &str, attempt: &str, event: &AgentReport) -> Result<()> {
    let pin = event.checkpoint.as_ref().map(|c| c.commit.as_slice());
    let step = if pin.is_some() { None } else { event.body.as_ref().map(|body| match body {
        ReportBody::Progress(text) | ReportBody::Result(text) => text.as_str(),
        ReportBody::DecisionRequested(decision) => decision.action.as_str(),
    }) };
    // The journal keeps the full report; status needs only a bounded preview.
    let step = step.map(|text| {
        let mut len = text.len().min(512);
        while !text.is_char_boundary(len) { len -= 1; }
        &text[..len]
    });
    db.execute(
        "UPDATE agent_run_attempts SET last_step = COALESCE(?4, last_step), checkpoint = COALESCE(?5, checkpoint), confirmed_ms = ?6
         WHERE owner = ?1 AND run_id = ?2 AND attempt_id = ?3",
        params![owner, run_id, attempt, step, pin, now_ms()],
    ).map_err(db_error)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{AgentDecision, AgentReply, AgentRequest};
    use std::path::Path;
    use std::sync::Barrier;
    use std::thread;

    fn peer(seed: u8) -> NodeId { iroh::SecretKey::from_bytes(&[seed; 32]).public() }

    fn store() -> AgentStore { AgentStore::open(Path::new(":memory:"), peer(1)).unwrap() }

    fn submit(store: &AgentStore, id: &str, text: String) -> String {
        let AgentReply::Receipt(receipt) = store.apply(peer(2), AgentRequest::Submit { submission_id: id.into(), text }).unwrap() else {
            panic!("expected submission receipt");
        };
        receipt.run_id
    }

    fn spec(effects: &[&str]) -> TaskSpec {
        TaskSpec { adapter: "index".into(), model: "local".into(), memory_bytes: 10, disk_bytes: 40,
            effects: effects.iter().map(|s| (*s).into()).collect(), ..TaskSpec::default() }
    }

    fn plan(store: &AgentStore, id: &str, effects: &[&str]) -> String {
        let run = submit(store, id, format!("work {id}"));
        store.plan(&run, spec(effects)).unwrap();
        run
    }

    fn bid() -> Bid { Bid { slots: 1, awake_until_ms: i64::MAX, memory_bytes: 1000, disk_bytes: 1000, ..Bid::default() } }

    fn place(store: &AgentStore, run: &str, runner: NodeId, bid: Bid) -> RunState {
        store.place(run, None, &[(runner, bid, 1)], "no reachable runner", |_| true).unwrap()
    }

    fn checkpoint(run: &RunAttempt, commit: [u8; 32]) -> AgentRequest {
        AgentRequest::Checkpoint { run_id: run.run_id.clone(), attempt_id: run.attempt_id.clone(), commit }
    }

    fn attempt(state: &RunState) -> RunAttempt { RunAttempt { run_id: state.run_id.clone(), attempt_id: state.attempt_id.clone() } }

    fn progress(run: &RunAttempt) -> AgentRequest {
        AgentRequest::Report { run_id: run.run_id.clone(), attempt_id: run.attempt_id.clone(),
            event_id: "progress".into(), body: ReportBody::Progress("indexed".into()) }
    }

    #[test]
    fn maestro_runner_ranks_live_candidates_by_all_tiebreakers() {
        let task = spec(&["index/docs"]);
        let [a, b] = if peer(3).as_bytes() < peer(4).as_bytes() { [peer(3), peer(4)] } else { [peer(4), peer(3)] };
        let pick = |bids: &[(NodeId, Bid, u64)], usage: &HashMap<NodeId, Usage>| {
            choose(&task, bids, 100, None, usage, &|_| true, "blocked").unwrap().0
        };
        let empty = HashMap::new();
        assert_eq!(pick(&[(b, bid(), 1), (a, bid(), 1)], &empty), a);
        assert_eq!(pick(&[(a, bid(), 10), (b, bid(), 1)], &empty), b);
        assert_eq!(pick(&[(a, bid(), 1), (b, Bid { slots: 2, ..bid() }, 10)], &empty), b);
        assert_eq!(pick(&[(a, Bid { awake_until_ms: 101, slots: 3, ..bid() }, 1), (b, bid(), 10)], &empty), b);
        assert_eq!(pick(&[(a, Bid { missing_bytes: 1, ..bid() }, 1), (b, Bid { awake_until_ms: 101, ..bid() }, 10)], &empty), b);
        let used = HashMap::from([(a, Usage { slots: 2, ..Usage::default() })]);
        assert_eq!(pick(&[(a, Bid { slots: 3, ..bid() }, 1), (b, Bid { slots: 2, ..bid() }, 10)], &used), b);
        let bids = [(a, bid(), 1), (b, Bid { awake_until_ms: 100, ..bid() }, 1)];
        assert!(choose(&task, &bids, 100, None, &empty, &|runner| runner == b, "blocked").is_err());
    }

    #[test]
    fn maestro_runner_reserves_one_slot_across_concurrent_connections() {
        let dir = tempfile::tempdir().unwrap();
        let db = dir.path().join("agent.sqlite");
        let (first, second) = (AgentStore::open(&db, peer(1)).unwrap(), AgentStore::open(&db, peer(1)).unwrap());
        let a = plan(&first, "a", &["index/a"]);
        let b = plan(&second, "b", &["index/b"]);
        let gate = Barrier::new(2);
        let race = |store: &AgentStore, run: &str| {
            gate.wait();
            place(store, run, peer(3), bid())
        };
        let (p, q) = thread::scope(|s| {
            let p = s.spawn(|| race(&first, &a));
            let q = s.spawn(|| race(&second, &b));
            (p.join().unwrap(), q.join().unwrap())
        });
        let (assigned, waiting) = match (p.phase, q.phase) {
            (ASSIGNED, WAITING) => (p, q),
            (WAITING, ASSIGNED) => (q, p),
            other => panic!("expected one reservation, got phases {other:?}"),
        };
        drop((first, second));
        let reopened = AgentStore::open(&db, peer(1)).unwrap();
        assert_eq!(reopened.waiting().unwrap(), [waiting.run_id.clone()]);
        assert!(waiting.reason.contains("slot"));
        assert_eq!(reopened.run_state(&waiting.run_id).unwrap(), waiting);
        let replay = reopened.place(&assigned.run_id, None, &[], "runner unreachable", |_| false).unwrap();
        assert_eq!(replay, assigned);
        let AgentReply::Delivery(delivery) = reopened.apply(peer(3), AgentRequest::Poll { after: 0 }).unwrap() else {
            panic!("expected one addressed assignment");
        };
        assert_eq!(delivery.attempt_id, assigned.attempt_id);
        assert_eq!(reopened.apply(peer(3), AgentRequest::Poll { after: delivery.cursor }).unwrap(), AgentReply::Empty);
    }

    #[test]
    fn maestro_runner_accounts_for_memory_and_transfer_disk_separately() {
        let store = store();
        let (a, b) = (plan(&store, "a", &["index/a"]), plan(&store, "b", &["index/b"]));
        let runner = peer(3);
        let original = place(&store, &a, runner, Bid { slots: 2, missing_bytes: 60, ..bid() });
        assert_eq!(original.phase, ASSIGNED);
        let memory = place(&store, &b, runner, Bid { slots: 2, memory_bytes: 19, ..bid() });
        assert_eq!(memory.phase, WAITING);
        assert!(memory.reason.contains("memory"));
        let disk = place(&store, &b, runner, Bid { slots: 2, disk_bytes: 144, missing_bytes: 5, ..bid() });
        assert_eq!(disk.phase, WAITING);
        assert!(disk.reason.contains("disk"));
        let fits = place(&store, &b, runner, Bid { slots: 2, memory_bytes: 20, disk_bytes: 145, missing_bytes: 5, ..bid() });
        assert_eq!(fits.phase, ASSIGNED);
    }

    #[test]
    fn maestro_runner_blocks_overlap_and_unknown_effects_despite_uncertain_stop() {
        let store = store();
        let (a, b, c) = (peer(3), peer(4), peer(5));
        let original = plan(&store, "original", &["index/project"]);
        let assigned = place(&store, &original, a, bid());
        let stopped = EndAttempt { run_id: original, attempt_id: assigned.attempt_id, uncertain: true, reason: "interrupted before begin".into(),
            ..EndAttempt::default() };
        store.end(a, &stopped).unwrap();
        store.end(a, &stopped).unwrap();
        let h = Handoff { run_id: stopped.run_id.clone(), previous: stopped.attempt_id.clone(), checkpoint: vec![3; 32],
            target: b.as_bytes().to_vec(), source: a.as_bytes().to_vec() };
        assert_eq!(store.handoff_replay(&h).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.apply(a, AgentRequest::Poll { after: 0 }).unwrap(), AgentReply::Empty);
        for (id, effects) in [("overlap", &["index/project/doc"][..]), ("unknown", &[][..])] {
            let run = plan(&store, id, effects);
            let waiting = place(&store, &run, b, bid());
            assert_eq!(waiting.phase, WAITING);
            assert!(waiting.reason.contains("effects"));
        }
        let safe = plan(&store, "sibling", &["index/project2"]);
        assert_eq!(place(&store, &safe, c, bid()).phase, ASSIGNED);
        let legacy = submit(&store, "legacy", "manual".into());
        assert_eq!(store.assign(&legacy, b).unwrap_err().code, Errc::Conflict);
    }

    #[test]
    fn maestro_runner_manual_route_cannot_bypass_managed_plans() {
        let store = store();
        let [a, b] = [peer(3), peer(4)];
        let legacy = submit(&store, "legacy", "manual".into());
        let attempt = store.assign(&legacy, a).unwrap();
        assert_eq!(store.plan(&legacy, spec(&["legacy"])).unwrap_err().code, Errc::Conflict);
        let managed = plan(&store, "managed", &["managed"]);
        store.plan(&managed, spec(&["managed"])).unwrap();
        assert_eq!(store.plan(&managed, spec(&["changed"])).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.spec(&managed).unwrap(), spec(&["managed"]));
        let waiting = place(&store, &managed, b, bid());
        assert_eq!(waiting.phase, WAITING);
        assert!(waiting.reason.contains("manual"));
        assert_eq!(store.assign(&managed, b).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.assign(&legacy, a).unwrap(), attempt);
        let other = submit(&store, "other", "manual".into());
        assert_eq!(store.assign(&other, b).unwrap_err().code, Errc::Conflict);

        let fresh = AgentStore::open(Path::new(":memory:"), peer(1)).unwrap();
        let pending = plan(&fresh, "pending", &["pending"]);
        assert_eq!(fresh.waiting().unwrap(), [pending]);
        let manual = submit(&fresh, "other", "manual".into());
        assert_eq!(fresh.assign(&manual, b).unwrap_err().code, Errc::Conflict);
    }

    #[test]
    fn maestro_runner_oversized_plan_does_not_poison_legacy_assignment() {
        let store = store();
        let run = submit(&store, "edge", "a".repeat(crate::wire::MAX_FRAME_SIZE - 128));
        assert_eq!(store.plan(&run, spec(&["edge"])).unwrap_err().code, Errc::Protocol);
        assert!(store.assign(&run, peer(3)).is_ok());
    }

    #[test]
    fn maestro_runner_handoff_fences_stale_deliveries_and_replays_exact_outcomes() {
        let store = store();
        let [a, b, c] = [peer(3), peer(4), peer(5)];
        let run_id = plan(&store, "chain", &["index/project"]);
        let first = attempt(&place(&store, &run_id, a, bid()));
        assert_eq!(store.apply(a, progress(&first)).unwrap_err().code, Errc::PermissionDenied);
        assert_eq!(store.begin(b, &first).unwrap_err().code, Errc::PermissionDenied);
        store.begin(a, &first).unwrap();
        store.begin(a, &first).unwrap();
        let decide = |id: &str| AgentRequest::Decide { run_id: run_id.clone(), decision_id: id.into(), allow: true };
        let request = |id: &str| AgentRequest::Report { run_id: run_id.clone(), attempt_id: first.attempt_id.clone(),
            event_id: id.into(), body: ReportBody::DecisionRequested(AgentDecision { decision_id: id.into(), action: "publish".into(),
                destination: "index".into(), inputs: "records".into(), expires_ms: i64::MAX }) };
        store.apply(a, request("recorded")).unwrap();
        let approved = store.apply(c, decide("recorded")).unwrap();
        store.apply(a, request("unanswered")).unwrap();
        store.apply(a, progress(&first)).unwrap();
        let stopped = EndAttempt { run_id: run_id.clone(), attempt_id: first.attempt_id.clone(), checkpoint: vec![1; 32],
            reason: "sleeping".into(), ..EndAttempt::default() };
        assert_eq!(store.end(a, &stopped).unwrap_err().code, Errc::Conflict);
        store.apply(a, checkpoint(&first, [1; 32])).unwrap();
        assert_eq!(store.run_state(&run_id).unwrap().last_step, "indexed");
        store.end(a, &stopped).unwrap();
        assert_eq!(store.apply(a, AgentRequest::Poll { after: 0 }).unwrap(), AgentReply::Empty);
        assert_eq!(store.apply(c, decide("unanswered")).unwrap_err().code, Errc::Conflict);

        let h = Handoff { run_id: run_id.clone(), previous: first.attempt_id.clone(), checkpoint: stopped.checkpoint.clone(),
            target: b.as_bytes().to_vec(), source: a.as_bytes().to_vec() };
        assert!(store.handoff_replay(&h).unwrap().is_none());
        assert_eq!(store.place(&run_id, Some(&h), &[], "offline", |_| true).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.run_state(&run_id).unwrap().phase, STOPPED);
        let second = store.place(&run_id, Some(&h), &[(b, bid(), 1)], "", |_| true).unwrap();
        assert_eq!(store.place(&run_id, Some(&h), &[], "offline", |_| false).unwrap(), second);
        let changed = Handoff { target: c.as_bytes().to_vec(), ..h.clone() };
        assert_eq!(store.handoff_replay(&changed).unwrap_err().code, Errc::Conflict);
        let second = attempt(&second);
        store.begin(b, &second).unwrap();
        let bad = EndAttempt { attempt_id: second.attempt_id.clone(), ..stopped.clone() };
        assert_eq!(store.end(b, &bad).unwrap_err().code, Errc::Conflict, "an inherited pin is not a report by the new attempt");
        store.apply(b, checkpoint(&second, [2; 32])).unwrap();
        let next_stop = EndAttempt { checkpoint: vec![2; 32], ..bad };
        store.end(b, &next_stop).unwrap();

        let h2 = Handoff { run_id: run_id.clone(), previous: second.attempt_id, checkpoint: next_stop.checkpoint,
            target: a.as_bytes().to_vec(), source: b.as_bytes().to_vec() };
        let third = store.place(&run_id, Some(&h2), &[(a, bid(), 1)], "", |_| true).unwrap();
        let historical = store.handoff_replay(&h).unwrap().unwrap();
        assert_eq!((historical.phase, historical.attempt_id), (STOPPED, h2.previous.clone()));
        let AgentReply::Delivery(delivery) = store.apply(a, AgentRequest::Poll { after: 0 }).unwrap() else { panic!("expected latest assignment"); };
        assert_eq!(delivery.attempt_id, third.attempt_id);
        let Some(DeliveryBody::Managed(managed)) = delivery.body else { panic!("expected a managed assignment"); };
        assert_eq!(managed.resume.unwrap().checkpoint, h2.checkpoint);
        assert_eq!(store.apply(a, AgentRequest::Poll { after: delivery.cursor }).unwrap(), AgentReply::Empty);
        assert_eq!(store.apply(c, decide("recorded")).unwrap(), approved);
        assert_eq!(store.apply(c, decide("unanswered")).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.begin(a, &first).unwrap_err().code, Errc::PermissionDenied);
        store.begin(a, &attempt(&third)).unwrap();
        assert_eq!(store.apply(a, progress(&first)).unwrap_err().code, Errc::PermissionDenied);
        assert_eq!(store.apply(a, progress(&attempt(&third))).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.apply(a, checkpoint(&first, [1; 32])).unwrap(), AgentReply::Recorded);
        assert_eq!(store.apply(b, checkpoint(&first, [1; 32])).unwrap_err().code, Errc::PermissionDenied);
        store.end(a, &stopped).unwrap();
        assert_eq!(store.end(a, &EndAttempt { reason: "changed".into(), ..stopped }).unwrap_err().code, Errc::Conflict);
        let current = store.run_state(&run_id).unwrap();
        assert!(current.checkpoint.is_empty());
        assert_eq!((current.phase, current.attempt_id), (RUNNING, third.attempt_id));
    }
    #[test]
    fn maestro_runner_default_plan_persists_and_only_applies_to_new_submissions() {
        let dir = tempfile::tempdir().unwrap();
        let db = dir.path().join("agent.sqlite");
        let first = AgentStore::open(&db, peer(1)).unwrap();
        let other = AgentStore::open(&db, peer(5)).unwrap();
        let old = submit(&first, "before default", "old work".into());
        first.set_default_plan(Some(&spec(&[]))).unwrap();
        drop(first);
        let first = AgentStore::open(&db, peer(1)).unwrap();
        assert_eq!(submit(&first, "before default", "old work".into()), old);
        let state = first.run_state(&old).unwrap();
        assert_eq!(state.phase, WAITING);
        assert_eq!(state.reason, "awaiting authority task requirements");
        assert_eq!(first.run_state("missing").unwrap_err().code, Errc::NotFound);
        assert_eq!(first.spec(&old).unwrap_err().code, Errc::NotFound);
        let ready = submit(&first, "new", "new work".into());
        assert_eq!(first.spec(&ready).unwrap(), spec(&[]));
        assert_eq!(first.waiting().unwrap(), [ready.clone()]);
        let unmanaged = submit(&other, "new", "new work".into());
        assert_eq!(other.spec(&unmanaged).unwrap_err().code, Errc::NotFound);
        first.set_default_plan(None).unwrap();
        assert_eq!(submit(&first, "new", "new work".into()), ready);
        assert_eq!(first.spec(&ready).unwrap(), spec(&[]));
        let next = submit(&first, "disabled", "manual work".into());
        assert_eq!(first.spec(&next).unwrap_err().code, Errc::NotFound);
    }

    #[test]
    fn maestro_pinned_manual_plan_fences_reads_and_quotes_by_current_assignment() {
        let store = store();
        let (agent, client, runner, other) = (peer(1), peer(2), peer(3), peer(4));
        let id = "a".repeat(32);
        let scope = crate::protocols::attachments::scope(agent, client, &id).unwrap();
        let hash = [9; 32];
        let pin = InputPin { run_id: scope.run_id.clone(), commit: hash.to_vec(), source: agent.as_bytes().to_vec() };
        let AgentReply::Receipt(receipt) = store.submit(client, id, "attached work", Some(pin.clone())).unwrap() else {
            panic!("expected receipt");
        };
        let run = &receipt.run_id;
        assert!(!store.may_quote_input(run, &scope, hash).unwrap(), "unplanned jobs are not placement candidates");
        assert!(!store.may_read_input(runner, &scope).unwrap());
        assert_eq!(store.assign(run, runner).unwrap_err().code, Errc::Conflict, "legacy assignments cannot drop the pin");

        let requirements = spec(&[]);
        let mut matching = requirements.clone();
        matching.inputs.push(pin);
        let mut divergent = matching.clone();
        divergent.inputs[0].source = other.as_bytes().to_vec();
        assert_eq!(store.plan(run, divergent).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.plan(run, requirements).unwrap(), matching);
        store.plan(run, matching.clone()).unwrap(); // Supplying the identical pin does not duplicate it.
        assert_eq!(store.spec(run).unwrap(), matching);
        assert!(store.may_quote_input(run, &scope, hash).unwrap());
        assert!(!store.may_quote_input("other run", &scope, hash).unwrap());
        assert!(!store.may_quote_input(run, &scope, [8; 32]).unwrap());

        let first = place(&store, run, runner, bid());
        assert!(!store.may_quote_input(run, &scope, hash).unwrap());
        assert!(store.may_read_input(runner, &scope).unwrap());
        assert!(!store.may_read_input(other, &scope).unwrap());
        let foreign = HistoryRun { agent: other, run_id: scope.run_id.clone() };
        assert!(!store.may_read_input(runner, &foreign).unwrap());
        store.begin(runner, &attempt(&first)).unwrap();
        assert!(store.may_read_input(runner, &scope).unwrap());

        let commit = [3; 32];
        store.apply(runner, checkpoint(&attempt(&first), commit)).unwrap();
        store.end(runner, &EndAttempt { run_id: run.clone(), attempt_id: first.attempt_id.clone(),
            checkpoint: commit.to_vec(), reason: "stopped".into(), completed: false, uncertain: false }).unwrap();
        assert!(!store.may_read_input(runner, &scope).unwrap());
        assert!(store.may_quote_input(run, &scope, hash).unwrap(), "a confirmed stop can be handed off");
        let handoff = Handoff { run_id: run.clone(), previous: first.attempt_id, target: other.as_bytes().to_vec(),
            source: runner.as_bytes().to_vec(), checkpoint: commit.to_vec() };
        store.place(run, Some(&handoff), &[(other, bid(), 1)], "no runner", |_| true).unwrap();
        assert!(!store.may_read_input(runner, &scope).unwrap());
        assert!(store.may_read_input(other, &scope).unwrap());
    }

    #[test]
    fn maestro_conflicting_default_rolls_back_pinned_acceptance() {
        let store = store();
        let (agent, client) = (peer(1), peer(2));
        let id = "b".repeat(32);
        let scope = crate::protocols::attachments::scope(agent, client, &id).unwrap();
        let pin = InputPin { run_id: scope.run_id, commit: vec![9; 32], source: agent.as_bytes().to_vec() };
        let mut requirements = spec(&[]);
        requirements.inputs.push(InputPin { commit: vec![3; 32], ..pin.clone() });
        store.set_default_plan(Some(&requirements)).unwrap();
        assert_eq!(store.submit(client, id.clone(), "first", Some(pin.clone())).unwrap_err().code, Errc::Conflict);

        requirements.inputs.clear();
        store.set_default_plan(Some(&requirements)).unwrap();
        let AgentReply::Receipt(receipt) = store.submit(client, id, "replacement after rejected request", Some(pin.clone())).unwrap() else {
            panic!("expected receipt");
        };
        requirements.inputs.push(pin);
        assert_eq!(store.spec(&receipt.run_id).unwrap(), requirements);
    }

    #[test]
    fn maestro_recovery_source_plans_keep_authenticated_owner_in_both_plan_modes() {
        let dir = tempfile::tempdir().unwrap();
        let db = dir.path().join("agent.sqlite");
        let (agent, file_owner, other) = (peer(1), peer(2), peer(3));
        let store = AgentStore::open(&db, agent).unwrap();
        let requirements = spec(&[]);
        let version = [5; 32];
        let submit_source = |store: &AgentStore, digit: &str| {
            let submission_id = digit.repeat(32);
            let pin = InputPin { run_id: crate::source::scope(file_owner, &submission_id).unwrap(),
                commit: version.to_vec(), source: file_owner.as_bytes().to_vec() };
            let AgentReply::Receipt(r) = store.apply(file_owner, AgentRequest::SubmitSource {
                submission_id, text: "derive metadata".into(), version,
            }).unwrap() else { panic!("expected source receipt"); };
            (r.run_id, pin)
        };
        store.set_default_plan(Some(&requirements)).unwrap();
        let (automatic, auto_pin) = submit_source(&store, "a");
        store.set_default_plan(None).unwrap();
        let (manual, manual_pin) = submit_source(&store, "b");
        assert_eq!(store.assign(&manual, other).unwrap_err().code, Errc::Conflict, "legacy assignment may not drop a source");
        let plain = submit(&store, "text-only", "no source".into());
        drop(store);

        let store = AgentStore::open(&db, agent).unwrap();
        assert_eq!(store.spec(&automatic).unwrap().inputs, [auto_pin]);
        let mut forged = requirements.clone();
        forged.inputs.push(InputPin { commit: vec![8; 32], ..manual_pin.clone() });
        assert_eq!(store.plan(&manual, forged).unwrap_err().code, Errc::Conflict);
        let mut graft = requirements.clone();
        graft.inputs.push(manual_pin.clone());
        assert_eq!(store.plan(&plain, graft).unwrap_err().code, Errc::Conflict, "local plans cannot borrow another submission's source");
        assert_eq!(store.plan(&manual, requirements).unwrap().inputs, [manual_pin.clone()]);
        drop(store);

        let store = AgentStore::open(&db, agent).unwrap();
        assert_eq!(store.spec(&manual).unwrap().inputs, [manual_pin]);
        let waiting = store.place(&manual, None, &[(other, bid(), 1)], "waiting for owner", |_| true).unwrap();
        assert_eq!(waiting.phase, WAITING);
        let assigned = store.place(&manual, None, &[(other, bid(), 1), (file_owner, bid(), 10)], "", |_| true).unwrap();
        assert_eq!(assigned.runner.as_slice(), file_owner.as_bytes());
        assert_eq!(store.apply(other, AgentRequest::Poll { after: 0 }).unwrap(), AgentReply::Empty);
        let handoff = Handoff { run_id: manual, previous: assigned.attempt_id, checkpoint: vec![9; 32],
            target: other.as_bytes().to_vec(), source: file_owner.as_bytes().to_vec() };
        assert_eq!(store.handoff_replay(&handoff).unwrap_err().code, Errc::PermissionDenied);
    }
}
