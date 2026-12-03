use std::path::PathBuf;
use std::time::Duration;

use omgui_p2p::{AgentDecision, AgentDisposition, AgentReply, AgentRequest, AgentSubmission, Checkpoint, DeliveryBody, EntryKind, HistoryEntry, HistoryHash, HistoryRun, Node, NodeId, ReportBody, RunnerExit, RunnerWork};
use omgui_util::error::{Errc, Error, Result};
use omgui_util::time::now_ms;
use prost::Message;
use ring::digest::{SHA256, digest};
use serde_json::{Value, json};
use tokio::sync::oneshot;
use tokio::task::JoinHandle;
use tokio::time::sleep;

use super::commands::{ADAPTER, text};

pub const ARTIFACT: &str = "approved-summary.txt";
pub const DECISION: &str = "publish-approved-summary";
const PROGRESS: &str = "verified-input";
const TICK: Duration = Duration::from_millis(75);

#[derive(Default)]
pub struct Conversation {
    job: Option<ConversationJob>,
}

impl Conversation {
    pub async fn handle(&mut self, node: &Node, cmd: Value) -> Result<Value> {
        let arg = |i: usize| text(&cmd[i]);
        let agent = Node::parse_key(arg(1))?;
        let value = match arg(0) {
            "client-active" => json!(node.active_client_agent()?.map(|key| key.to_string())),
            "client-select" => { node.set_active_client_agent(Some(agent))?; Value::Null }
            "client-selected" => json!(node.active_client_submission(agent)?),
            "client-track" => { node.set_active_client_submission(agent, Some(arg(2)))?; Value::Null }
            "client-queue" => {
                let s = AgentSubmission::new(arg(2));
                let id = s.submission_id.clone();
                node.queue_client_submission(agent, s, vec![PathBuf::from(arg(3))]).await?;
                json!(id)
            }
            "client-outbox" => json!(node.client_submissions(agent)?.into_iter().map(|s| {
                json!({"id": s.submission_id, "run": s.run_id, "text": s.text, "input": s.input})
            }).collect::<Vec<_>>()),
            "client-deliver" => json!(node.deliver_client_submission(agent, arg(2)).await?.encode_to_vec()),
            "client-replay" => {
                let s = node.client_submissions(agent)?.into_iter().find(|s| s.submission_id == arg(2)).unwrap();
                let request = AgentRequest::SubmitPinned { submission_id: s.submission_id, text: s.text, commit: s.input.unwrap() };
                let (first, second) = tokio::try_join!(node.agent_call(agent, request.clone()), node.agent_call(agent, request))?;
                assert_eq!(first, second, "concurrent pinned replays returned different receipts");
                let AgentReply::Receipt(receipt) = first else { panic!("expected pinned receipt"); };
                json!(receipt.encode_to_vec())
            }
            "client-read" => {
                let request = AgentRequest::Read { run_id: arg(2).into(), after: cmd[3].as_u64().unwrap() };
                match node.agent_call(agent, request).await? {
                    AgentReply::Delivery(delivery) => json!(delivery.encode_to_vec()),
                    AgentReply::Empty => Value::Null,
                    other => panic!("unexpected read reply: {other:?}"),
                }
            }
            "client-connect" => {
                let AgentReply::Connected(rights) = node.agent_call(agent, AgentRequest::Connect).await? else { panic!("expected agent rights"); };
                json!(rights.iter().map(|a| a.as_str()).collect::<Vec<_>>())
            }
            "client-decision" | "client-decide" => {
                let (run_id, decision_id) = (arg(2).into(), arg(3).into());
                let request = if arg(0) == "client-decide" {
                    AgentRequest::Decide { run_id, decision_id, allow: cmd[4].as_bool().unwrap() }
                } else {
                    AgentRequest::DecisionState { run_id, decision_id }
                };
                match node.agent_call(agent, request).await? {
                    AgentReply::Decided(disposition) => json!(disposition.allow),
                    AgentReply::Empty => Value::Null,
                    other => panic!("unexpected decision reply: {other:?}"),
                }
            }
            "client-results" => {
                let state = node.agent_run_state(agent, arg(2)).await?;
                let results = node.client_results(agent, &state).await?;
                json!(results.into_iter().map(|r| json!({"name": r.name, "size": r.size, "saved": r.saved})).collect::<Vec<_>>())
            }
            "client-save" => {
                let state = node.agent_run_state(agent, arg(2)).await?;
                json!(node.save_client_result(agent, &state, arg(3), PathBuf::from(arg(4))).await?)
            }
            "runner-start" => {
                assert!(self.job.is_none(), "an artifact callback is already active");
                let (job, ready) = ConversationJob::start(node.clone(), agent).await?;
                self.job = Some(job);
                ready
            }
            "runner-request-decision" => self.job.as_mut().expect("start the artifact callback first").request().await,
            "runner-finish" => self.job.take().expect("start the artifact callback first").finish(node).await?,
            other => panic!("unknown conversation fixture command {other}"),
        };
        Ok(value)
    }
}

struct ConversationJob {
    run: HistoryRun,
    gate: Option<oneshot::Sender<()>>,
    reported: Option<oneshot::Receiver<AgentDecision>>,
    worker: JoinHandle<Result<bool>>,
}

impl ConversationJob {
    async fn start(node: Node, agent: NodeId) -> Result<(Self, Value)> {
        let (run, attempt, cursor) = loop {
            match node.agent_call(agent, AgentRequest::Poll { after: 0 }).await? {
                AgentReply::Delivery(d) if matches!(d.body, Some(DeliveryBody::Managed(_))) => {
                    break (HistoryRun { agent, run_id: d.run_id }, d.attempt_id, d.cursor);
                }
                AgentReply::Empty => sleep(TICK).await,
                other => panic!("expected addressed managed assignment or empty poll, got {other:?}"),
            }
        };
        let (report, reported) = oneshot::channel();
        let (gate, wait) = oneshot::channel();
        let (ready, started) = oneshot::channel();
        let work_run = run.clone();
        let worker = tokio::spawn(async move {
            node.run_assigned(&work_run, &attempt, |work| execute(&node, work, cursor, ready, wait, report)).await
        });
        match started.await {
            Ok(ready) => Ok((Self { run, gate: Some(gate), reported: Some(reported), worker }, ready)),
            Err(_) => {
                let started = worker.await.unwrap()?;
                panic!("managed callback did not read its input (started={started})");
            }
        }
    }

    async fn request(&mut self) -> Value {
        self.gate.take().expect("decision already requested").send(()).unwrap();
        let request = self.reported.take().unwrap().await.expect("callback did not report its decision request");
        json!({"id": request.decision_id, "action": request.action, "destination": request.destination, "inputs": request.inputs})
    }

    async fn finish(self, node: &Node) -> Result<Value> {
        assert!(self.worker.await.unwrap()?);
        let pin = node.history_tip(&self.run)?.expect("callback did not save its terminal checkpoint");
        let snapshot = node.restore_history(&self.run, pin)?;
        let result = snapshot.entries.iter().find(|e| e.kind == EntryKind::Result);
        Ok(json!({"run_id": self.run.run_id, "attempt_id": snapshot.attempt_id, "checkpoint": pin,
            "artifact": result.map(|e| json!({"name": e.name, "size": e.data.len(), "sha256": sha256(&e.data)}))}))
    }
}

async fn execute(node: &Node, work: RunnerWork, cursor: u64, ready: oneshot::Sender<Value>, gate: oneshot::Receiver<()>, reported: oneshot::Sender<AgentDecision>) -> Result<RunnerExit> {
    assert_eq!(work.spec.adapter, ADAPTER);
    assert!(work.checkpoint.is_none(), "expected a fresh managed assignment");
    let [input] = work.spec.inputs.as_slice() else { panic!("assignment did not carry exactly one accepted input pin"); };
    assert_eq!(input.source.as_slice(), work.run.agent.as_bytes(), "pin must be sourced from the accepting authority");
    let pin: HistoryHash = input.commit.as_slice().try_into().unwrap();
    let scope = HistoryRun { agent: work.run.agent, run_id: input.run_id.clone() };
    let mut snapshot = node.restore_history(&scope, pin)?;
    assert_eq!(snapshot.entries.len(), 1, "fixture expects one pinned attachment");
    let HistoryEntry { kind, name, data: mut output } = snapshot.entries.pop().unwrap();
    assert_eq!(kind, EntryKind::Input);
    let input_hash = sha256(&output);
    output.make_ascii_uppercase();
    let summary = format!("Verified pinned input {name} (SHA-256 {input_hash})");
    report(node, &work, PROGRESS, ReportBody::Progress(summary)).await?;
    ready.send(json!({"run_id": work.run.run_id, "attempt_id": work.attempt_id, "input_name": name,
        "input_scope": scope.run_id, "input_pin": pin, "input_sha256": input_hash, "output_sha256": sha256(&output)})).unwrap();

    // Transport and work stay alive, but no decision exists until the operator has shut the client down.
    gate.await.map_err(|_| Error::new(Errc::Closed, "the offline decision trigger was dropped"))?;
    let request = AgentDecision {
        decision_id: DECISION.into(), action: "Publish result".into(), destination: ARTIFACT.into(),
        inputs: format!("{name} SHA-256 {input_hash}; result SHA-256 {}", sha256(&output)),
        expires_ms: now_ms() + 10 * 60_000,
    };
    report(node, &work, DECISION, ReportBody::DecisionRequested(request.clone())).await?;
    let expires = request.expires_ms;
    reported.send(request).unwrap();
    let allow = approval(node, &work, cursor, expires).await?;
    let checkpoint = Checkpoint {
        attempt_id: work.attempt_id, adapter_version: work.spec.adapter,
        next_step: if allow { "done" } else { "denied" }.into(),
        completed_actions: if allow { vec![DECISION.into()] } else { vec![] },
        pending_decisions: vec![],
        entries: if allow { vec![HistoryEntry { kind: EntryKind::Result, name: ARTIFACT.into(), data: output }] } else { vec![] },
    };
    let checkpoint = node.commit_history(&work.run, None, &checkpoint)?;
    Ok(if allow { RunnerExit::Completed { checkpoint } }
        else { RunnerExit::Stopped { checkpoint, reason: "Publishing the result was denied".into() } })
}

async fn report(node: &Node, work: &RunnerWork, event: &str, body: ReportBody) -> Result<()> {
    let request = AgentRequest::Report { run_id: work.run.run_id.clone(), attempt_id: work.attempt_id.clone(), event_id: event.into(), body };
    assert_eq!(node.agent_call(work.run.agent, request).await?, AgentReply::Recorded);
    Ok(())
}

async fn approval(node: &Node, work: &RunnerWork, mut after: u64, expires: i64) -> Result<bool> {
    loop {
        match node.agent_call(work.run.agent, AgentRequest::Poll { after }).await? {
            AgentReply::Delivery(d) => {
                after = d.cursor;
                if let Some(DeliveryBody::Decision(AgentDisposition { decision_id, allow })) = d.body {
                    assert_eq!((d.run_id, d.attempt_id, decision_id.as_str()), (work.run.run_id.clone(), work.attempt_id.clone(), DECISION));
                    return Ok(allow);
                }
            }
            AgentReply::Empty => {
                if now_ms() >= expires { return Err(Error::new(Errc::Timeout, "approval did not arrive before expiry")); }
                sleep(TICK).await;
            }
            other => panic!("unexpected decision poll: {other:?}"),
        }
    }
}

pub fn sha256(bytes: &[u8]) -> String {
    let hash: HistoryHash = digest(&SHA256, bytes).as_ref().try_into().unwrap();
    super::hex(&hash)
}
