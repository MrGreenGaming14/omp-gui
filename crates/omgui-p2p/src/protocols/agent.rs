mod messages;
#[cfg(test)]
mod tests;

pub use messages::{AgentDecision, AgentDelivery, AgentDisposition, AgentReceipt, AgentReply, AgentReport, AgentRequest, AgentSubmission, CheckpointRef, DeliveryBody, ReportBody};
use messages::{Command, Direction, Op, Packet, RIGHTS};

use crate::node::{CALL_TIMEOUT, Node};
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

impl ReportBody {
    fn valid(&self) -> bool {
        match self {
            Self::Progress(text) | Self::Result(text) => !text.is_empty(),
            Self::DecisionRequested(d) => !d.decision_id.is_empty() && !d.action.is_empty() && !d.destination.is_empty() && d.expires_ms > 0,
        }
    }
}

impl AgentRequest {
    fn validate(&self) -> Result<()> {
        let valid = match self {
            Self::Connect | Self::Poll { .. } => true,
            Self::Submit { submission_id, text } => {
                // A committed submission must fit both its receipt and its future assignment.
                fits_reply(field(submission_id.len()) + field(ID_CHARS))?;
                fits_reply(CURSOR_BYTES + 2 * field(ID_CHARS) + field(text.len()))?;
                !submission_id.is_empty() && !text.is_empty()
            }
            Self::Read { run_id, .. } => !run_id.is_empty(),
            Self::Report { run_id, attempt_id, event_id, body } => !run_id.is_empty() && !attempt_id.is_empty() && !event_id.is_empty() && body.valid(),
            Self::Checkpoint { run_id, attempt_id, .. } => !run_id.is_empty() && !attempt_id.is_empty(),
            Self::Decide { run_id, decision_id, .. } => !run_id.is_empty() && !decision_id.is_empty(),
        };
        if valid { Ok(()) } else { Err(protocol("incomplete personal-agent operation")) }
    }
}

impl Op {
    fn accepts(&self, reply: &AgentReply) -> bool {
        match (self, reply) {
            (Self::Connect(()), AgentReply::Connected(_)) | (Self::Report(_) | Self::Checkpoint(_), AgentReply::Recorded) => true,
            (Self::Submit(s), AgentReply::Receipt(r)) => s.submission_id == r.submission_id && !r.run_id.is_empty(),
            (Self::Decide(d), AgentReply::Decided(saved)) => d.decision_id == saved.decision_id,
            (Self::Poll(_) | Self::Read(_), AgentReply::Empty) => true,
            (_, AgentReply::Delivery(d)) if !d.run_id.is_empty() && !d.attempt_id.is_empty() => match (self, &d.body) {
                (Self::Poll(after), Some(DeliveryBody::Assignment(text))) => d.cursor > *after && !text.is_empty(),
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
    if let Some(Direction::Request(Command { op: Some(Op::Submit(s)) })) = &packet.body {
        node.0.agent.queue(agent, &s.submission_id, &s.text)?;
    }
    Ok(packet)
}

pub(crate) async fn call(node: &Node, agent: NodeId, request: AgentRequest) -> Result<AgentReply> {
    let packet = prepare(node, agent, request)?;
    let reply = bounded(async {
        let (_pinned, mut stream) = open(node, agent).await?;
        wire::send(&mut stream.send, &packet).await?;
        receive(&mut stream).await
    }).await?;
    finish(node, agent, &packet, reply)
}

fn finish(node: &Node, agent: NodeId, packet: &Packet, incoming: Packet) -> Result<AgentReply> {
    let reply = incoming.into_reply(node.key())?;
    if !matches!(&packet.body, Some(Direction::Request(Command { op: Some(op) })) if op.accepts(&reply)) {
        return Err(protocol("personal-agent reply does not match the request"));
    }
    if let AgentReply::Receipt(r) = &reply { node.0.agent.accepted(agent, &r.submission_id, &r.run_id)?; }
    if let AgentReply::Delivery(d) = &reply && matches!(d.body, Some(DeliveryBody::Assignment(_))) {
        node.0.agent.remember_assignment(agent, &d.run_id, &d.attempt_id)?;
    }
    Ok(reply)
}

fn dispatch(node: &Node, peer: NodeId, proven: &[VerifiedGrant], packet: Packet) -> Result<AgentReply> {
    let request = packet.into_request(node.key())?;
    request.validate()?;
    let allows = |action| node.0.grants.access.allows_presented(proven, &Request::personal_agent(action), now_ms());
    let required = match &request {
        AgentRequest::Connect => {
            let rights: Vec<_> = RIGHTS.into_iter().filter(|&a| allows(a)).collect();
            return if rights.is_empty() { fail(Errc::PermissionDenied, "no personal-agent enrollment") } else { Ok(AgentReply::Connected(rights)) };
        }
        AgentRequest::Submit { .. } => Action::Submit,
        AgentRequest::Read { .. } => Action::Read,
        AgentRequest::Poll { .. } | AgentRequest::Report { .. } | AgentRequest::Checkpoint { .. } => Action::Run,
        AgentRequest::Decide { .. } => Action::Approve,
    };
    if !allows(required) { return fail(Errc::PermissionDenied, "missing personal-agent right"); }
    node.0.agent.apply(peer, request)
}

pub(crate) async fn serve(node: Node, conn: Connection, mut stream: Stream) -> Result<()> {
    let peer = conn.remote();
    bounded(async {
        if !matches!(wire::expect::<Frame>(&mut stream.recv).await?.body, Some(Body::Ack(_))) { return Err(protocol("expected the personal-agent opening frame")); }
        let proven = node.0.grants.challenge(peer, &mut stream).await?;
        let result = receive(&mut stream).await.and_then(|packet| dispatch(&node, peer, &proven, packet));
        wire::send(&mut stream.send, &Packet::reply(peer, result)).await
    }).await
}
