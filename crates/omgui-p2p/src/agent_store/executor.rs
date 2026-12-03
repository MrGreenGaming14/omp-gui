use super::{AgentStore, db_error};
use crate::runner::model::{effects_overlap, key};
use crate::{AgentDelivery, DeliveryBody, EndAttempt, HistoryHash, HistoryRun, ManagedAssignment, NodeId, ResumePoint, RunnerProfile, TaskSpec};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use prost::Message;
use rusqlite::types::ValueRef;
use rusqlite::{Connection, OptionalExtension, Row, TransactionBehavior, params};

const ASSIGNED: i64 = 0;
const STARTING: i64 = 1;
const RUNNING: i64 = 2;
const STOPPED: i64 = 3;
const COMPLETED: i64 = 4;
const UNCERTAIN: i64 = 5;

pub(super) fn init(db: &Connection) -> Result<()> {
    db.execute_batch(
        "CREATE TABLE IF NOT EXISTS runner_local_attempts (
             owner BLOB NOT NULL, agent BLOB NOT NULL, run_id TEXT NOT NULL, attempt_id TEXT NOT NULL,
             text TEXT NOT NULL, spec BLOB NOT NULL, resume BLOB,
             phase INTEGER NOT NULL CHECK (phase BETWEEN 0 AND 5),
             pin BLOB, reason TEXT NOT NULL DEFAULT '', delivered INTEGER NOT NULL DEFAULT 0,
             PRIMARY KEY (owner, agent, run_id, attempt_id)
         ) WITHOUT ROWID;
         CREATE INDEX IF NOT EXISTS runner_local_active
             ON runner_local_attempts (owner, phase) WHERE phase IN (1, 2, 5);
         CREATE INDEX IF NOT EXISTS runner_local_outbox
             ON runner_local_attempts (owner, agent) WHERE phase >= 3 AND delivered = 0;",
    ).map_err(db_error)
}

impl AgentStore {
    pub(crate) fn receive_managed(&self, agent: NodeId, d: &AgentDelivery) -> Result<()> {
        let Some(DeliveryBody::Managed(work)) = &d.body else {
            return fail(Errc::Protocol, "expected an addressed managed assignment");
        };
        work.validate()?;
        let spec = work.spec.as_ref().expect("validated assignment spec").encode_to_vec();
        let resume = work.resume.as_ref().map(Message::encode_to_vec);
        let agent = agent.as_bytes().as_slice();
        let db = self.db.locked();
        let inserted = db.execute(
            "INSERT INTO runner_local_attempts (owner, agent, run_id, attempt_id, text, spec, resume, phase)
             VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) ON CONFLICT DO NOTHING",
            params![self.owner(), agent, d.run_id, d.attempt_id, work.text, spec, resume, ASSIGNED],
        ).map_err(db_error)?;
        if inserted == 0 {
            let same: bool = db.query_row(
                "SELECT text = ?5 AND spec = ?6 AND resume IS ?7 FROM runner_local_attempts
                 WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4",
                params![self.owner(), agent, d.run_id, d.attempt_id, work.text, spec, resume], |row| row.get(0),
            ).map_err(db_error)?;
            if !same { return fail(Errc::Conflict, "managed assignment changed on redelivery"); }
        }
        Ok(())
    }

    /// None means this exact assignment already has a start or stop fence, not that it was never received.
    pub(crate) fn local_assignment(&self, run: &HistoryRun, attempt: &str) -> Result<Option<ManagedAssignment>> {
        let db = self.db.locked();
        let mut stmt = db.prepare_cached(
            "SELECT phase, text, spec, resume FROM runner_local_attempts
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4",
        ).map_err(db_error)?;
        let mut rows = stmt.query(params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt]).map_err(db_error)?;
        let row = rows.next().map_err(db_error)?.ok_or_else(not_assigned)?;
        if row.get::<_, i64>(0).map_err(db_error)? != ASSIGNED { return Ok(None); }
        let resume = match row.get_ref(3).map_err(db_error)? {
            ValueRef::Null => None,
            _ => Some(decode::<ResumePoint>(row, 3)?),
        };
        Ok(Some(ManagedAssignment { text: row.get(1).map_err(db_error)?, spec: Some(decode(row, 2)?), resume }))
    }

    pub(crate) fn require_running_source(&self, run: &HistoryRun, attempt: &str, pin: &crate::InputPin) -> Result<()> {
        let db = self.db.locked();
        let mut stmt = db.prepare_cached(
            "SELECT spec FROM runner_local_attempts
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4 AND phase = ?5",
        ).map_err(db_error)?;
        let mut rows = stmt.query(params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt, RUNNING]).map_err(db_error)?;
        let row = rows.next().map_err(db_error)?.ok_or_else(not_assigned)?;
        let spec: TaskSpec = decode(row, 0)?;
        spec.validate()?;
        if spec.source_owner()?.is_none() || spec.inputs.first() != Some(pin) {
            return fail(Errc::PermissionDenied, "running attempt does not authorize this source pin");
        }
        Ok(())
    }

    pub(crate) fn local_capacity(&self, agent: NodeId, profile: &RunnerProfile) -> Result<(u32, u64, u64)> {
        let db = self.db.locked();
        capacity(&db, self.owner(), Some(agent.as_bytes().as_slice()), profile, None)
    }

    pub(crate) fn reserve_local(&self, run: &HistoryRun, attempt: &str, profile: &RunnerProfile, spec: &TaskSpec) -> Result<bool> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let phase = local_phase(&tx, self.owner(), run, attempt)?.ok_or_else(not_assigned)?;
        if phase != ASSIGNED { return Ok(false); }
        let (slots, memory, disk) = capacity(&tx, self.owner(), None, profile, Some(&spec.effects))?;
        if slots == 0 || spec.memory_bytes > memory || spec.disk_bytes > disk {
            return fail(Errc::Busy, "runner has no available slot, memory, or disk for this assignment");
        }
        tx.execute(
            "UPDATE runner_local_attempts SET phase = ?5 WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt, STARTING],
        ).map_err(db_error)?;
        tx.commit().map_err(db_error)?;
        Ok(true)
    }

    pub(crate) fn abandon_local_start(&self, run: &HistoryRun, attempt: &str) -> Result<()> {
        self.db.locked().execute(
            "UPDATE runner_local_attempts SET phase = ?5
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4 AND phase = ?6",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt, ASSIGNED, STARTING],
        ).map_err(db_error)?;
        Ok(())
    }

    pub(crate) fn start_local(&self, run: &HistoryRun, attempt: &str) -> Result<()> {
        let changed = self.db.locked().execute(
            "UPDATE runner_local_attempts SET phase = ?5
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4 AND phase = ?6",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt, RUNNING, STARTING],
        ).map_err(db_error)?;
        if changed != 1 { return fail(Errc::Conflict, "local runner start no longer holds its reservation"); }
        Ok(())
    }

    pub(crate) fn managed_running(&self, run: &HistoryRun, attempt: &str) -> Result<Option<bool>> {
        Ok(local_phase(&self.db.locked(), self.owner(), run, attempt)?.map(|phase| phase == RUNNING))
    }

    pub(crate) fn note_pin(&self, run: &HistoryRun, attempt: &str, hash: HistoryHash) -> Result<()> {
        self.db.locked().execute(
            "UPDATE runner_local_attempts SET pin = ?5
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4 AND phase = ?6",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt, hash.as_slice(), RUNNING],
        ).map_err(db_error)?;
        Ok(())
    }

    pub(crate) fn finish_local(&self, run: &HistoryRun, attempt: &str, pin: HistoryHash, completed: bool, reason: &str) -> Result<()> {
        let phase = if completed { COMPLETED } else { STOPPED };
        let changed = self.db.locked().execute(
            "UPDATE runner_local_attempts SET phase = ?5, reason = ?6
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4 AND phase = ?7 AND pin = ?8",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt, phase, reason, RUNNING, pin.as_slice()],
        ).map_err(db_error)?;
        if changed != 1 { return fail(Errc::Conflict, "runner exit must name the latest locally authored checkpoint for this attempt"); }
        Ok(())
    }

    pub(crate) fn interrupt_local(&self, run: &HistoryRun, attempt: &str, reason: &str) -> Result<()> {
        self.db.locked().execute(
            "UPDATE runner_local_attempts SET phase = ?5, reason = ?6
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4 AND phase = ?7",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt, UNCERTAIN, reason, RUNNING],
        ).map_err(db_error)?;
        Ok(())
    }

    // The caller must have acquired exclusive process ownership before recovery.
    pub(crate) fn recover_local(&self) -> Result<()> {
        self.db.locked().execute(
            "UPDATE runner_local_attempts SET phase = ?2, reason = 'Runner restarted with unfinished work'
             WHERE owner = ?1 AND phase IN (?3, ?4)",
            params![self.owner(), UNCERTAIN, STARTING, RUNNING],
        ).map_err(db_error)?;
        Ok(())
    }

    pub(crate) fn local_end(&self, run: &HistoryRun, attempt: &str) -> Result<Option<EndAttempt>> {
        let db = self.db.locked();
        let mut stmt = db.prepare_cached(
            "SELECT phase, pin, reason, delivered FROM runner_local_attempts
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4",
        ).map_err(db_error)?;
        let mut rows = stmt.query(params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt]).map_err(db_error)?;
        let row = rows.next().map_err(db_error)?.ok_or_else(not_assigned)?;
        let phase: i64 = row.get(0).map_err(db_error)?;
        if phase < STOPPED { return fail(Errc::Conflict, "runner attempt has no terminal outcome to sync"); }
        if row.get::<_, bool>(3).map_err(db_error)? { return Ok(None); }
        Ok(Some(EndAttempt {
            run_id: run.run_id.clone(), attempt_id: attempt.to_owned(),
            checkpoint: row.get::<_, Option<Vec<u8>>>(1).map_err(db_error)?.unwrap_or_default(),
            reason: row.get(2).map_err(db_error)?, completed: phase == COMPLETED, uncertain: phase == UNCERTAIN,
        }))
    }

    pub(crate) fn local_end_delivered(&self, run: &HistoryRun, attempt: &str) -> Result<()> {
        self.db.locked().execute(
            "UPDATE runner_local_attempts SET delivered = 1
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4 AND phase >= 3 AND delivered = 0",
            params![self.owner(), run.agent.as_bytes().as_slice(), run.run_id, attempt],
        ).map_err(db_error)?;
        Ok(())
    }

    pub(crate) fn pending_local_ends(&self) -> Result<Vec<(HistoryRun, String)>> {
        let db = self.db.locked();
        let mut stmt = db.prepare_cached(
            "SELECT agent, run_id, attempt_id FROM runner_local_attempts WHERE owner = ?1 AND phase >= 3 AND delivered = 0",
        ).map_err(db_error)?;
        let mut rows = stmt.query([self.owner()]).map_err(db_error)?;
        let mut pending = Vec::new();
        while let Some(row) = rows.next().map_err(db_error)? {
            let agent = blob(row, 0)?;
            pending.push((HistoryRun { agent: key(agent)?, run_id: row.get(1).map_err(db_error)? }, row.get(2).map_err(db_error)?));
        }
        Ok(pending)
    }
}

fn local_phase(db: &Connection, owner: &[u8], run: &HistoryRun, attempt: &str) -> Result<Option<i64>> {
    db.query_row(
        "SELECT phase FROM runner_local_attempts WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND attempt_id = ?4",
        params![owner, run.agent.as_bytes().as_slice(), run.run_id, attempt], |row| row.get(0),
    ).optional().map_err(db_error)
}

fn capacity(db: &Connection, owner: &[u8], except: Option<&[u8]>, profile: &RunnerProfile, effects: Option<&[String]>) -> Result<(u32, u64, u64)> {
    let mut stmt = db.prepare_cached(
        "SELECT spec, phase FROM runner_local_attempts WHERE owner = ?1 AND phase IN (1, 2, 5)
         AND (?2 IS NULL OR agent <> ?2) AND (?3 OR phase <> 5)",
    ).map_err(db_error)?;
    let mut rows = stmt.query(params![owner, except, effects.is_some()]).map_err(db_error)?;
    let (mut slots, mut memory, mut disk) = (profile.slots, profile.memory_bytes, profile.disk_bytes);
    while let Some(row) = rows.next().map_err(db_error)? {
        let active: TaskSpec = decode(row, 0)?;
        if effects.is_some_and(|effects| effects_overlap(effects, &active.effects)) {
            return fail(Errc::Conflict, "task effects overlap another active or uncertain local attempt");
        }
        // Uncertain work is no longer running, but may still have unresolved effects.
        if row.get::<_, i64>(1).map_err(db_error)? != UNCERTAIN {
            slots = slots.saturating_sub(1);
            memory = memory.saturating_sub(active.memory_bytes);
            disk = disk.saturating_sub(active.disk_bytes);
        }
    }
    Ok((slots, memory, disk))
}

fn blob<'a>(row: &'a Row<'_>, index: usize) -> Result<&'a [u8]> {
    match row.get_ref(index).map_err(db_error)? {
        ValueRef::Blob(bytes) => Ok(bytes),
        _ => fail(Errc::Corrupt, "invalid local runner record"),
    }
}

fn decode<T: Message + Default>(row: &Row<'_>, index: usize) -> Result<T> {
    T::decode(blob(row, index)?).map_err(|_| Error::new(Errc::Corrupt, "invalid local runner record"))
}

fn not_assigned() -> Error { Error::new(Errc::PermissionDenied, "this node did not receive this managed attempt") }

#[cfg(test)]
mod tests {
    use super::*;
    use omgui_trust::NodeIdentity;

    fn node(seed: u8) -> NodeId {
        NodeId::try_from(NodeIdentity::from_secret_bytes(&[seed; 32]).public_key()).unwrap()
    }

    fn delivery(effect: &str) -> (AgentDelivery, TaskSpec) {
        let spec = TaskSpec {
            adapter: "native".into(), model: "local".into(), memory_bytes: 2, disk_bytes: 3,
            effects: vec![effect.into()], ..TaskSpec::default()
        };
        (AgentDelivery {
            cursor: 1, run_id: "run".into(), attempt_id: "attempt".into(),
            body: Some(DeliveryBody::Managed(ManagedAssignment { text: "do work".into(), spec: Some(spec.clone()), resume: None })),
        }, spec)
    }

    #[test]
    fn maestro_runner_orphan_retains_effect_fence_across_authorities() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("agent.sqlite");
        let owner = node(1);
        let (a, b, c) = (node(2), node(3), node(4));
        let run_a = HistoryRun { agent: a, run_id: "run".into() };
        let run_b = HistoryRun { agent: b, run_id: "run".into() };
        let run_c = HistoryRun { agent: c, run_id: "run".into() };
        let profile = RunnerProfile { slots: 2, memory_bytes: 4, disk_bytes: 6, ..RunnerProfile::default() };
        let (first, spec_a) = delivery("workspace/index");
        let (overlap, spec_b) = delivery("workspace/index/doc");
        let (disjoint, spec_c) = delivery("workspace/other");
        let db = AgentStore::open(&path, owner).unwrap();
        db.receive_managed(a, &first).unwrap();
        assert!(db.reserve_local(&run_a, "attempt", &profile, &spec_a).unwrap());
        assert_eq!(db.local_capacity(b, &profile).unwrap(), (1, 2, 3));
        drop(db);

        // A lost Begin may have been accepted, but local redelivery must not restart the attempt
        // or let a different authority reuse its potentially unresolved effects.
        let db = AgentStore::open(&path, owner).unwrap();
        db.recover_local().unwrap();
        let end = db.local_end(&run_a, "attempt").unwrap().unwrap();
        assert!(end.uncertain && !end.completed && end.checkpoint.is_empty());
        db.receive_managed(a, &first).unwrap();
        assert!(db.local_assignment(&run_a, "attempt").unwrap().is_none());
        db.receive_managed(b, &overlap).unwrap();
        assert_eq!(db.reserve_local(&run_b, "attempt", &profile, &spec_b).unwrap_err().code, Errc::Conflict);
        db.receive_managed(c, &disjoint).unwrap();
        assert!(db.reserve_local(&run_c, "attempt", &profile, &spec_c).unwrap());
        db.local_end_delivered(&run_a, "attempt").unwrap();
        assert!(db.pending_local_ends().unwrap().is_empty());
        assert_eq!(db.reserve_local(&run_b, "attempt", &profile, &spec_b).unwrap_err().code, Errc::Conflict);
    }
}
