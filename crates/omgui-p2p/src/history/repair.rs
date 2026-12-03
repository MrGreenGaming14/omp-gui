use super::{HistoryHash, HistoryRun, HistorySync, ReplicaInstall};
use crate::protocols::{attachments, history::{repair, writer}};
use crate::{Node, NodeId};
use omgui_util::error::{Errc, Error, Result, fail};
use std::collections::HashSet;

impl Node {
    /// Recover one exact published pin from the named replicas, in order. Does not
    /// select a new branch head or change any execution or assignment state.
    pub async fn repair_history(&self, run: &HistoryRun, pin: HistoryHash, candidates: &[NodeId]) -> Result<HistorySync> {
        run.validate()?;
        if crate::source::is_source(&run.run_id) {
            return fail(Errc::PermissionDenied, "source-only references are not portable history");
        }
        let tree = run.run_id.starts_with(omgui_trust::FILE_TREE_PREFIX);
        if tree { writer::local_read(self, run)?; }
        let input = attachments::is_input(&run.run_id);
        let mut seen = HashSet::new();
        let mut trusted = None;
        let mut first_error = None;
        for &peer in candidates {
            if peer == self.key() || !seen.insert(peer) { continue; }
            let result = if tree || (input && peer != run.agent) {
                let trusted = match trusted {
                    Some(trusted) => trusted,
                    None => {
                        let (node, run) = (self.clone(), run.clone());
                        let known = tokio::task::spawn_blocking(move || node.0.history.has_trusted_pin(&run, pin)).await??;
                        trusted = Some(known);
                        known
                    }
                };
                if trusted {
                    repair::from_replica(self, peer, run, pin, ReplicaInstall::TrustedPin).await
                } else {
                    fail(Errc::PermissionDenied, "repair from this storage requires a previously trusted pin")
                }
            } else {
                repair::from_replica(self, peer, run, pin, ReplicaInstall::Exact).await
            };
            match result {
                Ok(sync) => {
                    self.changed();
                    return Ok(sync);
                }
                Err(error) => {
                    if first_error.is_none() {
                        first_error = Some(Error::new(error.code, format!("pinned history unavailable from {peer}: {error}")));
                    }
                }
            }
        }
        Err(first_error.unwrap_or_else(|| Error::new(Errc::NotFound, "no remote replica was named for this pin")))
    }
}
