mod messages;
#[cfg(test)]
mod tests;

pub use messages::{AgentDecision, AgentDelivery, AgentDisposition, AgentReceipt, AgentReply, AgentReport, AgentRequest, AgentSubmission, CheckpointRef, DeliveryBody, ReportBody};
use messages::{Answer, Command, Decide, DecisionState, Direction, Op, Outcome, Packet, RIGHTS, RunnerCommand};

use super::attachments;
use crate::node::{CALL_TIMEOUT, Node};
use crate::runner::{Handoff, RunnerOp, TaskSpec};
use crate::transport::{Connection, Stream};
use crate::wire::{self, Ack, Body, Frame};
use crate::{NodeId, protocol};
use omgui_trust::{Action, Request, VerifiedGrant};
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::time::now_ms;
use prost::Message;

fn fits(bytes: usize) -> Result<()> {
    if bytes > wire::MAX_FRAME_SIZE { Err(protocol("personal-agent message exceeds the frame limit")) } else { Ok(()) }
}

// All tags in this envelope occupy one byte. Count nested message lengths without copying the payload.
fn field(n: usize) -> usize { 1 + prost::length_delimiter_len(n) + n }
fn fits_reply(payload: usize) -> Result<()> { fits(field(32) + field(field(payload))) }
const CURSOR_BYTES: usize = 10; // tag plus the largest positive SQLite ROWID varint
const ID_CHARS: usize = 32; // random_hex(16)

pub(crate) fn check_delivery_size(unnumbered: &AgentDelivery) -> Result<()> { fits_reply(unnumbered.encoded_len() + CURSOR_BYTES) }

pub(crate) fn check_managed_size(run_id_len: usize, attempt_len: usize, text_len: usize, spec: &TaskSpec) -> Result<()> {
    check_managed_payload(run_id_len, attempt_len, text_len, spec.encoded_len())
}

fn check_managed_payload(run_id_len: usize, attempt_len: usize, text_len: usize, spec_len: usize) -> Result<()> {
    // Leave room for the predecessor's generated ID, its exact checkpoint, and the source key.
    let resume = field(ID_CHARS) + 2 * field(32);
    let assignment = field(text_len) + field(spec_len) + field(resume);
    fits_reply(CURSOR_BYTES + field(run_id_len) + field(attempt_len) + field(assignment))
}

pub(crate) fn validate_submission(id: &str, text: &str, pinned: bool) -> Result<()> {
    validate_submission_payload(id, text, pinned.then_some(attachments::SCOPE_BYTES))
}

pub(crate) fn validate_source_submission(id: &str, text: &str) -> Result<()> {
    validate_submission_payload(id, text, Some(crate::source::SCOPE_BYTES))
}

fn validate_submission_payload(id: &str, text: &str, input_scope: Option<usize>) -> Result<()> {
    if id.is_empty() || text.is_empty() { return Err(protocol("incomplete personal-agent submission")); }
    if input_scope.is_some() && !attachments::valid_submission_id(id) { return Err(protocol("invalid input submission ID")); }
    let submission = field(id.len()) + field(text.len()) + input_scope.map_or(0, |_| field(32));
    fits(field(32) + field(field(submission)))?;
    fits_reply(field(id.len()) + field(ID_CHARS))?;
    if let Some(scope_len) = input_scope {
        // A later plan needs at least its required adapter and model plus the accepted input.
        let pin = field(scope_len) + 2 * field(32);
        return check_managed_payload(ID_CHARS, ID_CHARS, text.len(), 2 * field(1) + field(pin));
    }
    fits_reply(CURSOR_BYTES + 2 * field(ID_CHARS) + field(text.len()))
}

impl ReportBody {
    fn valid(&self) -> bool {
        match self {
            Self::Progress(text) | Self::Result(text) => !text.is_empty(),
            Self::DecisionRequested(d) => !d.decision_id.is_empty() && !d.action.is_empty() && !d.destination.is_empty() && d.expires_ms > 0,
        }
    }
}

impl AgentRequest {
    pub(crate) fn validate(&self) -> Result<()> {
        let valid = match self {
            Self::Connect | Self::Poll { .. } => true,
            Self::Submit { submission_id, text } => return validate_submission(submission_id, text, false),
            Self::SubmitPinned { submission_id, text, .. } => return validate_submission(submission_id, text, true),
            Self::SubmitSource { submission_id, text, .. } => return validate_source_submission(submission_id, text),
            Self::Read { run_id, .. } => !run_id.is_empty(),
            Self::Report { run_id, attempt_id, event_id, body } => !run_id.is_empty() && !attempt_id.is_empty() && !event_id.is_empty() && body.valid(),
            Self::Checkpoint { run_id, attempt_id, .. } => !run_id.is_empty() && !attempt_id.is_empty(),
            Self::Decide { run_id, decision_id, .. } | Self::DecisionState { run_id, decision_id } => !run_id.is_empty() && !decision_id.is_empty(),
            Self::Runner(op) => return op.validate().map_err(|error| protocol(error.msg)),
        };
        if valid { Ok(()) } else { Err(protocol("incomplete personal-agent operation")) }
    }
}

impl Op {
    fn accepts(&self, reply: &AgentReply, handoff: Option<&Handoff>) -> bool {
        if let Self::Runner(RunnerCommand { op: Some(RunnerOp::Handoff(h)) }) = self {
            return handoff == Some(h) && matches!(reply, AgentReply::State(s)
                if s.validate().is_ok() && s.run_id == h.run_id && s.runner == h.target && s.attempt_id != h.previous);
        }
        if handoff.is_some() { return false; }
        match (self, reply) {
            (Self::Connect(()), AgentReply::Connected(_)) | (Self::Report(_) | Self::Checkpoint(_), AgentReply::Recorded) => true,
            (Self::Runner(RunnerCommand { op: Some(RunnerOp::Ping(()) | RunnerOp::Begin(_) | RunnerOp::End(_) | RunnerOp::DeclineSource(_)) }), AgentReply::Recorded) => true,
            (Self::Runner(RunnerCommand { op: Some(RunnerOp::Probe(_) | RunnerOp::ProbeSource(_)) }), AgentReply::Bid(bid)) => bid.validate().is_ok(),
            (Self::Runner(RunnerCommand { op: Some(RunnerOp::Status(run)) }), AgentReply::State(s)) => s.run_id == *run && s.validate().is_ok(),
            (Self::Runner(RunnerCommand { op: Some(RunnerOp::SummarizeSource(id)) }), reply) => crate::source_summary::accepts(id, reply),
            (Self::Submit(s), AgentReply::Receipt(r)) => s.submission_id == r.submission_id && !r.run_id.is_empty(),
            (Self::SubmitPinned(s), AgentReply::Receipt(r)) => s.submission_id == r.submission_id && !r.run_id.is_empty(),
            (Self::SubmitSource(s), AgentReply::Receipt(r)) => s.submission_id == r.submission_id && !r.run_id.is_empty(),
            (Self::Decide(Decide { decision_id, .. }) | Self::DecisionState(DecisionState { decision_id, .. }), AgentReply::Decided(saved)) => *decision_id == saved.decision_id,
            (Self::Poll(_) | Self::Read(_) | Self::DecisionState(_), AgentReply::Empty) => true,
            (_, AgentReply::Delivery(d)) if !d.run_id.is_empty() && !d.attempt_id.is_empty() => match (self, &d.body) {
                (Self::Poll(after), Some(DeliveryBody::Assignment(text))) => d.cursor > *after && !text.is_empty(),
                (Self::Poll(after), Some(DeliveryBody::Managed(assignment))) => d.cursor > *after && assignment.validate_delivery(&d.run_id, &d.attempt_id).is_ok(),
                (Self::Poll(after), Some(DeliveryBody::Decision(saved))) => d.cursor > *after && !saved.decision_id.is_empty(),
                (Self::Read(r), Some(DeliveryBody::Report(event))) => d.run_id == r.run_id && d.cursor > r.after && !event.event_id.is_empty() && event.body.as_ref().is_some_and(ReportBody::valid) && event.checkpoint.as_ref().is_none_or(|c| c.location().is_ok()),
                _ => false,
            },
            _ => false,
        }
    }
}

async fn bounded<T>(work: impl Future<Output = Result<T>>) -> Result<T> {
    tokio::time::timeout(CALL_TIMEOUT, work).await.map_err(|_| Error::new(Errc::Timeout, "the personal-agent exchange timed out"))?
}

async fn receive(stream: &mut Stream) -> Result<Packet> {
    wire::recv(&mut stream.recv).await?.ok_or_else(|| protocol("personal-agent stream ended before the message"))
}

async fn open(node: &Node, agent: NodeId) -> Result<(Connection, Stream)> {
    super::open(node, agent, wire::AGENT, &Frame::from(Body::Ack(Ack::default()))).await
}

fn prepare(node: &Node, agent: NodeId, request: AgentRequest) -> Result<Packet> {
    request.validate()?;
    let packet = Packet::request(agent, request);
    fits(packet.encoded_len())?;
    match &packet.body {
        Some(Direction::Request(Command { op: Some(Op::Submit(s)) })) => node.0.agent.queue(agent, &s.submission_id, &s.text)?,
        Some(Direction::Request(Command { op: Some(Op::SubmitPinned(s)) })) => {
            let pin = s.commit.as_slice().try_into().map_err(|_| protocol("invalid input checkpoint digest"))?;
            node.0.agent.queue_pinned(agent, &s.submission_id, &s.text, Some(pin))?;
        }
        Some(Direction::Request(Command { op: Some(Op::SubmitSource(s)) })) => {
            let version = s.version.as_slice().try_into().map_err(|_| protocol("invalid source version digest"))?;
            node.0.agent.require_source_submission(agent, &s.submission_id, &s.text, version)?;
        }
        _ => {}
    }
    Ok(packet)
}

pub(crate) async fn call(node: &Node, agent: NodeId, request: AgentRequest) -> Result<AgentReply> {
    bounded(async {
        let packet = prepare(node, agent, request)?;
        let (_pinned, mut stream) = open(node, agent).await?;
        wire::send(&mut stream.send, &packet).await?;
        let reply = receive(&mut stream).await?;
        finish(node, agent, &packet, reply).await
    }).await
}

async fn finish(node: &Node, agent: NodeId, packet: &Packet, mut incoming: Packet) -> Result<AgentReply> {
    let handoff = match &mut incoming.body {
        Some(Direction::Reply(answer)) => answer.handoff.take(),
        _ => None,
    };
    let reply = incoming.into_reply(node.key())?;
    let Some(Direction::Request(Command { op: Some(op) })) = &packet.body else {
        return Err(protocol("personal-agent reply has no matching request"));
    };
    if !op.accepts(&reply, handoff.as_ref()) { return Err(protocol("personal-agent reply does not match the request")); }
    if let Op::Runner(RunnerCommand { op: Some(RunnerOp::SummarizeSource(id)) }) = op {
        crate::source_summary::verify_reply(node, agent, id, &reply)?;
    }
    if let AgentReply::Receipt(r) = &reply {
        let source_only = matches!(op, Op::SubmitSource(_));
        node.0.agent.accepted(agent, &r.submission_id, &r.run_id, source_only)?;
    }
    if let AgentReply::Delivery(d) = &reply {
        match d.body {
            Some(DeliveryBody::Managed(_)) => node.receive_managed_assignment(agent, d).await?,
            Some(DeliveryBody::Assignment(_)) => node.0.agent.remember_assignment(agent, &d.run_id, &d.attempt_id)?,
            _ => {}
        }
    }
    Ok(reply)
}

async fn dispatch(node: &Node, peer: NodeId, proven: &[VerifiedGrant], request: AgentRequest) -> Result<AgentReply> {
    request.validate()?;
    let allows = |action| node.0.grants.access.allows_presented(proven, &Request::personal_agent(action), now_ms());
    let required = match &request {
        AgentRequest::Connect => {
            let rights: Vec<_> = RIGHTS.into_iter().filter(|&a| allows(a)).collect();
            return if rights.is_empty() { fail(Errc::PermissionDenied, "no personal-agent enrollment") } else { Ok(AgentReply::Connected(rights)) };
        }
        AgentRequest::Submit { .. } | AgentRequest::SubmitPinned { .. } | AgentRequest::SubmitSource { .. } => Action::Submit,
        AgentRequest::Read { .. } | AgentRequest::DecisionState { .. } => Action::Read,
        AgentRequest::Poll { .. } | AgentRequest::Report { .. } | AgentRequest::Checkpoint { .. } => Action::Run,
        AgentRequest::Decide { .. } => Action::Approve,
        AgentRequest::Runner(_) => return Err(protocol("runner operations use addressed dispatch")),
    };
    if !allows(required) { return fail(Errc::PermissionDenied, "missing personal-agent right"); }
    let reply = if let AgentRequest::SubmitPinned { submission_id, text, commit } = request {
        let scope = attachments::scope(node.key(), peer, &submission_id)?;
        if let Some(receipt) = node.0.agent.pinned_receipt(peer, &submission_id, &text, &scope.run_id, commit)? {
            AgentReply::Receipt(receipt)
        } else {
            let verify = node.clone();
            let (submission_id, pin) = tokio::task::spawn_blocking(move || -> Result<_> {
                let pin = attachments::verified(&verify, peer, &submission_id, commit)?;
                Ok((submission_id, pin))
            }).await.map_err(|_| Error::new(Errc::Io, "could not verify the input checkpoint"))??;
            if !allows(required) { return fail(Errc::PermissionDenied, "missing personal-agent right"); }
            node.0.agent.submit(peer, submission_id, &text, Some(pin))?
        }
    } else {
        node.0.agent.apply(peer, request)?
    };
    if matches!(&reply, AgentReply::Receipt(_)) { node.0.placement_wake.notify_one(); }
    Ok(reply)
}

pub(crate) async fn serve(node: Node, conn: Connection, mut stream: Stream) -> Result<()> {
    let peer = conn.remote();
    bounded(async {
        if !matches!(wire::expect::<Frame>(&mut stream.recv).await?.body, Some(Body::Ack(_))) { return Err(protocol("expected the personal-agent opening frame")); }
        let proven = node.0.grants.challenge(peer, &mut stream).await?;
        let mut binding = None;
        let result = match receive(&mut stream).await.and_then(|packet| packet.into_request(node.key())) {
            Ok(AgentRequest::Runner(op)) => match op.validate() {
                Ok(()) => {
                    if let RunnerOp::Handoff(h) = &op { binding = Some(h.clone()); }
                    crate::runner::dispatch(&node, peer, &proven, op).await
                }
                Err(error) => Err(protocol(error.msg)),
            },
            Ok(request) => dispatch(&node, peer, &proven, request).await,
            Err(error) => Err(error),
        };
        let mut reply = Packet::reply(peer, result);
        if let Some(Direction::Reply(Answer { outcome: Some(Outcome::State(_)), handoff })) = &mut reply.body {
            *handoff = binding;
        }
        wire::send(&mut stream.send, &reply).await
    }).await
}

#[cfg(test)]
mod runner_tests {
    use super::*;
    use crate::runner::{ManagedAssignment, ResumePoint, RunPhase, RunState};

    fn test_key(seed: u8) -> NodeId {
        NodeId::try_from(omgui_trust::NodeIdentity::from_secret_bytes(&[seed; 32]).public_key()).unwrap()
    }

    #[test]
    fn maestro_runner_handoff_reply_binds_the_predecessor_pin_not_the_successors_checkpoint() {
        let client = test_key(1);
        let target = test_key(2);
        let previous = Handoff {
            run_id: "run".into(), previous: "previous".into(), checkpoint: vec![1; 32],
            target: target.as_bytes().to_vec(), source: test_key(3).as_bytes().to_vec(),
        };
        let state = RunState {
            run_id: previous.run_id.clone(), runner: previous.target.clone(),
            phase: RunPhase::Completed as i32, attempt_id: "successor".into(), checkpoint: vec![2; 32],
            ..Default::default()
        };
        let Packet { body: Some(Direction::Request(Command { op: Some(op) })), .. } =
            Packet::request(target, AgentRequest::Runner(RunnerOp::Handoff(previous.clone())))
        else { panic!("expected a handoff command") };
        let mut answer = Packet::reply(client, Ok(AgentReply::State(state.clone())));
        let Some(Direction::Reply(reply)) = &mut answer.body else { panic!("expected a reply") };
        reply.handoff = Some(previous.clone());
        let Packet { body: Some(Direction::Reply(Answer { handoff, .. })), .. } =
            Packet::decode(answer.encode_to_vec().as_slice()).unwrap()
        else { panic!("expected a handoff answer") };
        assert!(answer.clone().into_reply(target).is_err());
        let saved = answer.into_reply(client).unwrap();
        assert!(op.accepts(&saved, handoff.as_ref()));
        assert!(!op.accepts(&saved, None));
        let wrong_pin = Handoff { checkpoint: vec![3; 32], ..previous };
        assert!(!op.accepts(&saved, Some(&wrong_pin)));
        let wrong_runner = AgentReply::State(RunState { runner: client.as_bytes().to_vec(), ..state });
        assert!(!op.accepts(&wrong_runner, handoff.as_ref()));
    }

    #[test]
    fn maestro_runner_managed_delivery_is_not_a_request_or_an_old_attempt() {
        let client = test_key(1);
        let delivery = |attempt: &str| AgentReply::Delivery(AgentDelivery {
            cursor: 2, run_id: "run".into(), attempt_id: attempt.into(),
            body: Some(DeliveryBody::Managed(ManagedAssignment {
                text: "continue work".into(),
                spec: Some(TaskSpec { adapter: "native".into(), model: "local".into(), ..Default::default() }),
                resume: Some(ResumePoint {
                    attempt_id: "previous".into(), checkpoint: vec![1; 32], source: client.as_bytes().to_vec(),
                }),
            })),
        });
        let reply = delivery("successor");
        assert!(Op::Poll(1).accepts(&reply, None));
        assert!(!Op::Poll(2).accepts(&reply, None));
        assert!(!Op::Poll(1).accepts(&delivery("previous"), None));
        let packet = Packet::reply(client, Ok(reply));
        assert!(Packet::decode(packet.encode_to_vec().as_slice()).unwrap().into_request(client).is_err());
    }

    #[test]
    fn maestro_runner_plan_size_reserves_room_for_handoff_delivery() {
        let recipient = test_key(1);
        let spec = TaskSpec { adapter: "native".into(), model: "local".into(), ..Default::default() };
        let encoded = |text_len| {
            Packet::reply(recipient, Ok(AgentReply::Delivery(AgentDelivery {
                cursor: i64::MAX as u64,
                run_id: "r".repeat(ID_CHARS),
                attempt_id: "a".repeat(ID_CHARS),
                body: Some(DeliveryBody::Managed(ManagedAssignment {
                    text: "x".repeat(text_len),
                    spec: Some(spec.clone()),
                    resume: Some(ResumePoint {
                        attempt_id: "p".repeat(ID_CHARS),
                        checkpoint: vec![1; 32],
                        source: recipient.as_bytes().to_vec(),
                    }),
                })),
            }))).encoded_len()
        };
        let mid = wire::MAX_FRAME_SIZE / 2;
        let max_text = mid + wire::MAX_FRAME_SIZE - encoded(mid);
        assert_eq!(encoded(max_text), wire::MAX_FRAME_SIZE);
        assert!(check_managed_size(ID_CHARS, ID_CHARS, max_text, &spec).is_ok());
        assert!(check_managed_size(ID_CHARS, ID_CHARS, max_text + 1, &spec).is_err());
    }
}
