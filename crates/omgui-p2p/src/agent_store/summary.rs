use super::{AgentStore, db_error, read_delivery};
use crate::{AgentDelivery, NodeId, source};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result};
use rusqlite::{OptionalExtension, params};

impl AgentStore {
    pub(crate) fn selected_source(&self, agent: NodeId, id: &str) -> Result<(String, crate::HistoryHash)> {
        self.db.locked().query_row(
            "SELECT run_id,version FROM agent_source_outbox WHERE owner=?1 AND agent=?2 AND submission_id=?3 AND run_id IS NOT NULL",
            params![self.owner(), agent.as_bytes(), id], |r| Ok((r.get(0)?, r.get(1)?)),
        ).optional().map_err(db_error)?.ok_or_else(|| Error::new(Errc::PermissionDenied, "select an accepted owner-only request on this device"))
    }

    /// Only the original authenticated submitting owner can request the built-in plan, and
    /// only for a previously accepted source reference (never text or a portable attachment).
    pub(crate) fn summary_run(&self, peer: NodeId, id: &str) -> Result<String> {
        let scope = source::scope(peer, id)?;
        self.db.locked().query_row(
            "SELECT r.run_id FROM agent_runs r JOIN agent_run_inputs i USING (owner,run_id)
             WHERE r.owner=?1 AND r.client=?2 AND r.submission_id=?3 AND i.scope=?4",
            params![self.owner(), peer.as_bytes(), id, scope], |r| r.get(0),
        ).optional().map_err(db_error)?.ok_or_else(|| Error::new(Errc::PermissionDenied, "no accepted owner-only source for this requester"))
    }

    /// Return the actual addressed delivery that owns this exact live reservation, not a
    /// synthesized assignment based on a status message or a checkout of the files.
    pub(crate) fn summary_delivery(&self, peer: NodeId, run: &str, attempt: &str) -> Result<AgentDelivery> {
        self.db.locked().query_row(
            "SELECT d.delivery,d.cursor FROM agent_runs r JOIN agent_run_attempts a USING (owner,run_id,attempt_id)
             JOIN agent_deliveries d ON d.cursor=a.assignment_cursor AND d.owner=r.owner AND d.run_id=r.run_id
             WHERE r.owner=?1 AND r.client=?2 AND r.runner=?2 AND a.runner=?2 AND d.runner=?2
             AND r.run_id=?3 AND a.attempt_id=?4 AND a.phase=?5",
            params![self.owner(), peer.as_bytes(), run, attempt, crate::RunPhase::Assigned as i32], read_delivery,
        ).optional().map_err(db_error)?.ok_or_else(|| Error::new(Errc::Conflict, "the source assignment changed; refresh its status"))
    }
}
