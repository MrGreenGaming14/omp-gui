use crate::{AgentReply, AgentRequest, Checkpoint, DeliveryBody, EntryKind, HistoryEntry, HistoryRun, InputPin, Node, NodeId, RunPhase, RunnerExit, RunnerOp, TaskSpec, protocol, source};
use omgui_trust::{Action, PublicKey, Request};
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::time::now_ms;
use std::fmt::Write;

const ADAPTER: &str = "source-summary/1";
const FILENAME: &str = "source-summary.txt";

fn plan(id: &str) -> TaskSpec {
    TaskSpec { adapter: ADAPTER.into(), model: "local-metadata".into(), effects: vec![format!("source-summary/{id}")],
        memory_bytes: 256 * 1024, disk_bytes: 16 * 1024, ..Default::default() }
}

/// Trusted local plan, never a spec supplied by a remote client. Existing authority plans
/// keep their adapter; a source owner cannot replace one, schedule someone else's run or hand it off.
pub(crate) async fn assignment(node: &Node, peer: NodeId, id: &str, allowed: impl Fn() -> bool) -> Result<AgentReply> {
    let run = node.0.agent.summary_run(peer, id)?;
    if !allowed() { return fail(Errc::PermissionDenied, "source summary needs Submit and Run grants"); }
    let spec = node.0.agent.plan(&run, plan(id))?;
    let state = crate::runner::place(node, &run, &spec, None, &allowed).await?;
    let reply = if state.phase() == RunPhase::Assigned && state.runner.as_slice() == peer.as_bytes() {
        AgentReply::Delivery(node.0.agent.summary_delivery(peer, &run, &state.attempt_id)?)
    } else { AgentReply::State(state) };
    if !allowed() { return fail(Errc::PermissionDenied, "source summary authorization ended"); }
    Ok(reply)
}

pub(crate) fn accepts(id: &str, reply: &AgentReply) -> bool {
    match reply {
        AgentReply::Delivery(d) if d.cursor > 0 => matches!(&d.body, Some(DeliveryBody::Managed(a)) if a.resume.is_none()
            && a.validate_delivery(&d.run_id, &d.attempt_id).is_ok() && a.spec.as_ref().is_some_and(|s|
                matches!(s.inputs.as_slice(), [pin] if source::owner_and_id(pin).is_ok_and(|(_, selected)| selected == id)))),
        AgentReply::State(s) => s.phase() != RunPhase::Assigned && s.validate().is_ok(),
        _ => false,
    }
}

fn selected(node: &Node, agent: NodeId, id: &str) -> Result<(String, InputPin)> {
    let scope = source::scope(node.key(), id)?;
    let (run, hash) = node.0.agent.selected_source(agent, id)?;
    Ok((run, InputPin { run_id: scope, commit: hash.to_vec(), source: node.key().as_bytes().to_vec() }))
}

// Before persisting ANY local assignment, verify the response against the immutable local
// receipt. An authenticated but misrouted response still must not authorize another job.
pub(crate) fn verify_reply(node: &Node, agent: NodeId, id: &str, reply: &AgentReply) -> Result<()> {
    let (run, pin) = selected(node, agent, id)?;
    match reply {
        AgentReply::Delivery(d) if d.run_id == run => {
            let mut expected = plan(id);
            expected.inputs.push(pin);
            if matches!(&d.body, Some(DeliveryBody::Managed(a)) if a.spec.as_ref() == Some(&expected) && a.resume.is_none()) { return Ok(()); }
        }
        AgentReply::State(s) if s.run_id == run && (s.phase() == RunPhase::Waiting || s.runner.as_slice() == node.key().as_bytes()) => return Ok(()),
        _ => (),
    }
    Err(protocol("source summary response does not match this device's accepted request"))
}

impl Node {
    /// Explicit desktop opt-in, scoped to one accepted input for the lifetime of this call.
    /// There is no shell, provider, arbitrary prompt execution, or raw file export in this adapter.
    pub async fn run_source_summary(&self, agent: NodeId, id: &str) -> Result<String> {
        let (run_id, pin) = selected(self, agent, id)?;
        let root = PublicKey::from(agent);
        for right in [Action::Submit, Action::Run] {
            if !self.grant_store().permits_local(&self.0.grants.identity, &root, &Request::personal_agent(right), now_ms())? {
                return fail(Errc::PermissionDenied, "this device needs Submit requests and Act as runner from the personal agent");
            }
        }
        let mut spec = plan(id);
        spec.inputs.push(pin);
        let _offer = self.offer_summary(agent, spec)?;
        let run = HistoryRun { agent, run_id };
        let reply = self.agent_call(agent, AgentRequest::Runner(RunnerOp::SummarizeSource(id.into()))).await?;
        let d = match reply {
            AgentReply::Delivery(d) => d,
            AgentReply::State(s) => return Ok(match s.phase() {
                RunPhase::Waiting => format!("Waiting: {}", s.reason),
                RunPhase::Completed => "Source summary already completed.".into(),
                RunPhase::Running => "Source summary is already running.".into(),
                RunPhase::Stopped => format!("Source summary stopped: {}", s.reason),
                RunPhase::Assigned => return Err(protocol("expected the source assignment")),
            }),
            _ => return Err(protocol("expected a source summary assignment or status")),
        };
        let worked = self.run_assigned(&run, &d.attempt_id, |work| async move {
            let node = self.clone();
            tokio::task::spawn_blocking(move || {
                let [pin] = work.spec.inputs.as_slice() else { return Err(protocol("expected one owner-only input")); };
                let summary = node.inspect_assigned_source(&work.run, &work.attempt_id, pin)?;
                let mut text = format!("bytes: {}\nlines: {}\nsha256: ", summary.bytes, summary.lines);
                text.reserve(65);
                for byte in summary.sha256 { write!(text, "{byte:02x}").expect("writing to String"); }
                text.push('\n');
                let snapshot = Checkpoint { attempt_id: work.attempt_id, adapter_version: ADAPTER.into(), next_step: "done".into(),
                    completed_actions: vec!["summarize".into()], pending_decisions: Vec::new(),
                    entries: vec![HistoryEntry { kind: EntryKind::Result, name: FILENAME.into(), data: text.into_bytes() }] };
                Ok(RunnerExit::Completed { checkpoint: node.commit_history(&work.run, None, &snapshot)? })
            }).await.map_err(|_| Error::new(Errc::Io, "the local source summary worker stopped"))?
        }).await?;
        // A lost terminal reply is retried from the durable outbox, never by rerunning the work.
        self.sync_runner_attempt(&run, &d.attempt_id).await?;
        Ok(if worked { "Source summary saved; the original file stayed on this device." } else { "No new summary attempt started; refresh the run status." }.into())
    }
}
