mod file;

use crate::runner::{hash, key};
use crate::{HistoryHash, HistoryRun, InputPin, Node, NodeId};
use omgui_trust::PublicKey;
use omgui_util::error::{Errc, Error, Result, fail};
use rusqlite::Transaction;
use std::path::Path;

pub(crate) const PREFIX: &str = "source-v1-";
pub(crate) const SCOPE_BYTES: usize = PREFIX.len() + 64 + 1 + 32;
pub(crate) const BUSY: &str = "source owner is already verifying a local file";
pub(crate) const NOT_AUTHORIZED: &str = "source file is not authorized for this personal agent";
pub(crate) const REVOKED: &str = "source authorization was revoked";
pub(crate) const CHANGED: &str = "source file changed or is no longer a safe regular file";

pub(crate) fn definitive_decline(reason: &str) -> Option<&'static str> {
    match reason {
        CHANGED => Some(CHANGED),
        REVOKED => Some(REVOKED),
        NOT_AUTHORIZED => Some(NOT_AUTHORIZED),
        _ => None,
    }
}

/// Derived metadata from a verified, explicitly authorized local source. Line count counts LF bytes.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct SourceSummary {
    pub bytes: u64,
    pub lines: u64,
    pub sha256: HistoryHash,
}

pub(crate) fn is_source(run_id: &str) -> bool { run_id.starts_with(PREFIX) }

fn validate_id(id: &str) -> Result<()> {
    if crate::protocols::attachments::valid_submission_id(id) { return Ok(()); }
    fail(Errc::InvalidArgument, "invalid source submission ID")
}

pub(crate) fn scope(owner: NodeId, id: &str) -> Result<String> {
    validate_id(id)?;
    Ok(format!("{PREFIX}{}-{id}", PublicKey::from(owner)))
}

/// Check that the canonical scope names exactly the same owner as the typed pin.
pub(crate) fn owner_and_id(pin: &InputPin) -> Result<(NodeId, &str)> {
    let owner = key(&pin.source)?;
    if pin.run_id.len() != SCOPE_BYTES { return fail(Errc::InvalidArgument, "invalid source scope"); }
    let (encoded, id) = pin.run_id.strip_prefix(PREFIX).and_then(|s| s.split_once('-'))
        .ok_or_else(|| Error::new(Errc::InvalidArgument, "invalid source scope"))?;
    validate_id(id)?;
    let hex = b"0123456789abcdef";
    if !encoded.as_bytes().chunks_exact(2).zip(owner.as_bytes()).all(|(pair, &b)| {
        pair == [hex[(b >> 4) as usize], hex[(b & 15) as usize]]
    }) {
        return fail(Errc::InvalidArgument, "source scope does not name its owner");
    }
    Ok((owner, id))
}

impl Node {
    /// Authorize the exact version of a local file for this agent and submission. No path or file
    /// bytes leave this node. A changed file requires a new submission ID. This performs blocking I/O.
    pub fn pin_source(&self, agent: NodeId, id: &str, path: &Path) -> Result<InputPin> {
        self.pin_source_with(agent, id, path, |_, _| Ok(())).map(|(pin, ())| pin)
    }

    pub(crate) fn pin_source_with<R>(&self, agent: NodeId, id: &str, path: &Path,
        finish: impl FnOnce(&Transaction<'_>, HistoryHash) -> Result<R>,
    ) -> Result<(InputPin, R)> {
        let owner = self.key();
        let run_id = scope(owner, id)?;
        let _read = self.0.runners.try_source_read()?;
        let path = std::path::absolute(path).map_err(|_| Error::new(Errc::InvalidArgument, "invalid local source path"))?;
        let (summary, stamp) = file::read(&path, None, false)?;
        let value = self.0.agent.save_source_selection(agent, id, &file::encode_path(&path), summary.sha256, &stamp, finish)?;
        Ok((InputPin { run_id, source: owner.as_bytes().to_vec(), commit: summary.sha256.to_vec() }, value))
    }

    /// Revoke source access for this submission on this device, across restarts. This cannot recall
    /// summaries already disclosed, and the same ID cannot authorize a new selection.
    pub fn revoke_source(&self, agent: NodeId, id: &str) -> Result<()> {
        validate_id(id)?;
        self.0.agent.revoke_source_selection(agent, id)?;
        self.changed();
        Ok(())
    }

    /// Return whether this device has revoked its source selection for the given submission.
    pub fn source_is_revoked(&self, agent: NodeId, submission_id: &str) -> Result<bool> {
        validate_id(submission_id)?;
        self.0.agent.source_selection_revoked(agent, submission_id)
    }

    /// Compute metadata for the exact source pin of this running managed attempt. Call from its
    /// `run_assigned` callback. The file is checked anew; no source bytes or paths are returned.
    /// This performs blocking I/O.
    pub fn inspect_assigned_source(&self, run: &HistoryRun, attempt: &str, pin: &InputPin) -> Result<SourceSummary> {
        self.0.agent.require_running_source(run, attempt, pin)?;
        self.require_source_receipt(run.agent, &run.run_id, pin)?;
        let summary = self.inspect_source(run.agent, pin, true)?;
        self.0.agent.require_running_source(run, attempt, pin)?;
        Ok(summary)
    }

    pub(crate) fn require_source_receipt(&self, agent: NodeId, run: &str, pin: &InputPin) -> Result<()> {
        let (_, id) = owner_and_id(pin)?;
        if !self.0.agent.source_receipt_matches(agent, id, run)? {
            return fail(Errc::PermissionDenied, "source assignment does not match an accepted local submission");
        }
        Ok(())
    }

    fn inspect_source(&self, agent: NodeId, pin: &InputPin, summarize: bool) -> Result<SourceSummary> {
        let (owner, id) = owner_and_id(pin)?;
        if owner != self.key() { return fail(Errc::PermissionDenied, "source work requires its file owner"); }
        self.require_runner_enrollment(agent)?;
        let digest = hash(&pin.commit)?;
        let _read = self.0.runners.try_source_read()?;
        let (path, stamp) = self.0.agent.source_selection(agent, id, digest)?;
        let (summary, _) = file::read(&file::decode_path(&path)?, Some(stamp), summarize)?;
        if summary.sha256 != digest { return fail(Errc::Conflict, CHANGED); }
        // Do not hold the database mutex during file I/O. Recheck live grants and local consent
        // before returning, including a revocation concurrent with the read.
        self.require_runner_enrollment(agent)?;
        self.0.agent.require_source_selection(agent, id, digest)?;
        Ok(summary)
    }

    pub(crate) async fn verify_source_input(&self, agent: NodeId, pin: &InputPin) -> Result<()> {
        let node = self.clone();
        let pin = pin.clone();
        tokio::task::spawn_blocking(move || node.inspect_source(agent, &pin, false).map(|_| ())).await
            .map_err(|_| Error::new(Errc::Io, "could not verify local source"))?
    }

    pub(crate) async fn verify_assigned_source(&self, agent: NodeId, run: &str, attempt: &str, pin: &InputPin) -> Result<()> {
        self.require_source_receipt(agent, run, pin)?;
        let result = self.verify_source_input(agent, pin).await;
        if let Err(e) = &result {
            if let Some(reason) = definitive_decline(&e.msg) {
                use crate::runner::SourceDecline;
                use crate::{AgentRequest, RunnerOp};
                let decline = SourceDecline { run_id: run.into(), attempt_id: attempt.into(), pin: Some(pin.clone()), reason: reason.into() };
                // Poll intake itself runs in agent_call; box this separate authenticated exchange.
                if let Err(error) = Box::pin(self.agent_call(agent, AgentRequest::Runner(RunnerOp::DeclineSource(decline)))).await {
                    tracing::debug!(%agent, run, attempt, %error, "source decline was not recorded by the authority");
                }
            }
        }
        result
    }
}
