pub(crate) mod model;
mod repair;
mod store;
pub(crate) mod tree;

pub use model::{Checkpoint, EntryKind, HistoryEntry, HistoryHash, HistoryRun};
pub(crate) use model::{Manifest, Part};
pub(crate) use store::{HistoryStore, RepairParts, ReplicaInstall};
pub use tree::{FileTreeView, MAX_TREE_FILE_BYTES, TreeFile};

use crate::protocols::history;
use crate::{AgentRequest, Node, NodeId};
use futures::{StreamExt, stream};
use omgui_trust::{Action, PublicKey, Request};
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::time::now_ms;

#[derive(Debug, PartialEq, Eq)]
pub struct HistorySync {
    pub commit: HistoryHash,
    pub fetched_commits: usize,
    pub fetched_chunks: usize,
}

/// A point-in-time report. Neither an unreachable peer nor a partial transfer is a confirmed copy.
#[derive(Default, Debug)]
pub struct ReplicaSet {
    pub complete: Vec<NodeId>,
    pub incomplete: Vec<NodeId>,
    pub unconfirmed: Vec<(NodeId, Error)>,
}

// These references are not portable execution snapshots, even if a caller knows their hash.
fn require_checkpoint_namespace(run: &HistoryRun) -> Result<()> {
    if crate::source::is_source(&run.run_id) { return fail(Errc::PermissionDenied, "source-only bytes stay on their owner"); }
    if run.run_id.starts_with(omgui_trust::FILE_TREE_PREFIX) {
        return fail(Errc::PermissionDenied, "use the file workspace, not execution history");
    }
    Ok(())
}

impl Node {
    /// Save a complete portable checkpoint locally, including while the agent is offline.
    pub fn commit_history(&self, run: &HistoryRun, parent: Option<HistoryHash>, checkpoint: &Checkpoint) -> Result<HistoryHash> {
        require_checkpoint_namespace(run)?;
        if crate::protocols::attachments::is_input(&run.run_id) {
            return fail(Errc::PermissionDenied, "a submitted input is immutable; save runner work to the assigned run");
        }
        if !self.grant_store().permits_local(&self.0.grants.identity, &PublicKey::from(run.agent), &Request::personal_agent(Action::Run), now_ms())? {
            return fail(Errc::PermissionDenied, "the local run enrollment has expired or was revoked");
        }
        let hash = self.commit_runner_history(run, &checkpoint.attempt_id, || self.0.history.commit(run, parent, checkpoint))?;
        self.changed();
        Ok(hash)
    }

    pub fn history_tip(&self, run: &HistoryRun) -> Result<Option<HistoryHash>> {
        require_checkpoint_namespace(run)?;
        self.0.history.tip(run)
    }

    /// Verify and restore data; this does not take an assignment, invoke an adapter, or execute a step.
    pub fn restore_history(&self, run: &HistoryRun, hash: HistoryHash) -> Result<Checkpoint> {
        require_checkpoint_namespace(run)?;
        self.0.history.restore(run, hash)
    }

    /// Announce a saved hash via the agent. The authority sets the producer from the authenticated stream.
    pub async fn publish_checkpoint(&self, run: &HistoryRun, hash: HistoryHash) -> Result<()> {
        require_checkpoint_namespace(run)?;
        let manifest = Manifest::parse(run, &self.0.history.offer(run, Part::Commit, hash)?)?;
        let attempt = manifest.attempt_id();
        self.0.agent.require_assignment(run, attempt)?;
        self.agent_call(run.agent, AgentRequest::Checkpoint { run_id: run.run_id.clone(), attempt_id: attempt.into(), commit: hash }).await?;
        Ok(())
    }

    /// Pull the exact pinned commit, or the peer's current tip if no pin was specified.
    pub async fn replicate_history(&self, peer: NodeId, run: &HistoryRun, pin: Option<HistoryHash>) -> Result<HistorySync> {
        require_checkpoint_namespace(run)?;
        if crate::protocols::attachments::is_input(&run.run_id) && (self.key() == run.agent || peer != run.agent || pin.is_none()) {
            return fail(Errc::PermissionDenied, "submission inputs must be uploaded by their author or fetched at an exact pin from the authority");
        }
        let saved = history::replicate(self, peer, run, pin).await?;
        self.changed();
        Ok(saved)
    }

    /// Verify the named commit on this node and each distinct candidate, without transferring it.
    pub async fn history_replicas(&self, run: &HistoryRun, hash: HistoryHash, candidates: &[NodeId]) -> ReplicaSet {
        let mut peers = Vec::with_capacity(candidates.len() + 1);
        peers.extend_from_slice(candidates);
        peers.push(self.key());
        peers.sort_unstable();
        peers.dedup();
        let access = if run.run_id.starts_with(omgui_trust::FILE_TREE_PREFIX) {
            history::writer::local_read(self, run)
        } else { require_checkpoint_namespace(run) };
        if let Err(error) = access {
            return ReplicaSet { unconfirmed: peers.into_iter().map(|peer| (peer, error.clone())).collect(), ..ReplicaSet::default() };
        }
        let mut responses = stream::iter(peers).map(|peer| async move {
            let status = if peer == self.key() {
                let (node, run) = (self.clone(), run.clone());
                tokio::task::spawn_blocking(move || node.0.history.complete(&run, hash)).await.unwrap_or_else(|e| Err(Error::new(Errc::Closed, e.to_string())))
            } else { history::complete(self, peer, run, hash).await };
            (peer, status)
        }).buffered(4);
        let mut set = ReplicaSet::default();
        while let Some((peer, status)) = responses.next().await {
            match status { Ok(true) => set.complete.push(peer), Ok(false) => set.incomplete.push(peer), Err(e) => set.unconfirmed.push((peer, e)) }
        }
        set
    }
}
