mod files;
mod results;

#[cfg(test)]
mod tests;
use crate::protocols::{agent, attachments};
use crate::{AgentReceipt, AgentReply, AgentRequest, AgentSubmission, HistoryHash, Node, NodeId, protocol};
use omgui_util::error::{Errc, Error, Result, fail};
use std::path::PathBuf;

pub use results::ClientResult;

#[derive(Clone, Debug)]
pub struct ClientSubmission {
    pub submission_id: String,
    pub text: String,
    pub run_id: Option<String>,
    pub input: Option<HistoryHash>,
    /// The input is an exact owner-only source digest, not a portable history commit.
    pub source_only: bool,
}

impl Node {
    /// Includes accepted requests and the unsent local queue, in durable submission order.
    pub fn client_submissions(&self, agent: NodeId) -> Result<Vec<ClientSubmission>> { self.0.agent.submissions(agent) }

    /// Snapshot local attachments and record the immutable request without contacting the mesh.
    pub async fn queue_client_submission(&self, agent: NodeId, s: AgentSubmission, paths: Vec<PathBuf>) -> Result<()> {
        agent::validate_submission(&s.submission_id, &s.text, !paths.is_empty())?;
        if paths.len() > attachments::MAX_FILES {
            return fail(Errc::InvalidArgument, format!("select at most {} input files", attachments::MAX_FILES));
        }
        let node = self.clone();
        tokio::task::spawn_blocking(move || {
            let pin = if paths.is_empty() {
                None
            } else {
                if let Some(saved) = node.0.agent.submission(agent, &s.submission_id)?
                    && (saved.text != s.text || saved.input.is_none() || saved.source_only) {
                    return fail(Errc::Conflict, "submission ID already has different request content");
                }
                attachments::scope(agent, node.key(), &s.submission_id)?;
                let entries = paths.into_iter().map(files::snapshot_entry).collect::<Result<_>>()?;
                Some(attachments::snapshot(&node, agent, &s.submission_id, entries)?)
            };
            node.0.agent.queue_pinned(agent, &s.submission_id, &s.text, pin)
        }).await?
    }

    /// Record permission and the exact version of one file without uploading or staging its bytes.
    pub async fn queue_source_submission(&self, agent: NodeId, s: AgentSubmission, path: PathBuf) -> Result<()> {
        agent::validate_source_submission(&s.submission_id, &s.text)?;
        let node = self.clone();
        tokio::task::spawn_blocking(move || {
            node.pin_source_with(agent, &s.submission_id, &path, |tx, version| {
                node.0.agent.queue_source(tx, agent, &s.submission_id, &s.text, version)
            }).map(|_| ())
        }).await?
    }

    /// Deliver exactly the locally recorded request. A failed transfer leaves it available for retry.
    pub async fn deliver_client_submission(&self, agent: NodeId, id: &str) -> Result<AgentReceipt> {
        let saved = self.0.agent.submission(agent, id)?
            .ok_or_else(|| Error::new(Errc::NotFound, "there is no local submission with that ID"))?;
        if let Some(run_id) = saved.run_id {
            return Ok(AgentReceipt { submission_id: saved.submission_id, run_id });
        }
        let request = match (saved.source_only, saved.input) {
            (true, Some(version)) => AgentRequest::SubmitSource { submission_id: saved.submission_id, text: saved.text, version },
            (true, None) => return fail(Errc::Corrupt, "the queued source reference has no version"),
            (false, Some(commit)) => {
                attachments::upload(self, agent, id, commit).await?;
                AgentRequest::SubmitPinned { submission_id: saved.submission_id, text: saved.text, commit }
            }
            (false, None) => AgentRequest::Submit { submission_id: saved.submission_id, text: saved.text },
        };
        // agent_call checks the addressed receipt and persists its run ID before returning.
        match self.agent_call(agent, request).await? {
            AgentReply::Receipt(receipt) if receipt.submission_id == id && !receipt.run_id.is_empty() => Ok(receipt),
            _ => Err(protocol("the agent did not acknowledge the queued submission")),
        }
    }

    pub fn active_client_agent(&self) -> Result<Option<NodeId>> { self.0.agent.active_client_agent() }

    pub fn set_active_client_agent(&self, agent: Option<NodeId>) -> Result<()> { self.0.agent.set_active_client_agent(agent) }

    pub fn active_client_submission(&self, agent: NodeId) -> Result<Option<String>> { self.0.agent.active_client_submission(agent) }

    pub fn set_active_client_submission(&self, agent: NodeId, id: Option<&str>) -> Result<()> {
        self.0.agent.set_active_client_submission(agent, id)
    }
}
