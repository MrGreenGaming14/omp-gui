use crate::{NodeId, protocol, wire};
use crate::runner::{Bid, Handoff, ManagedAssignment, RunState, RunnerOp};
use omgui_trust::Action;
use omgui_util::error::{Errc, Result, fail};
use prost::{Message, Oneof};

pub(super) const RIGHTS: [Action; 5] = [Action::Read, Action::Submit, Action::Approve, Action::Run, Action::Handoff];

#[derive(Clone, Debug, PartialEq)]
pub enum AgentRequest {
    Connect,
    Submit { submission_id: String, text: String },
    SubmitPinned { submission_id: String, text: String, commit: crate::HistoryHash },
    /// Submit an owner-only file reference, not a portable attachment.
    SubmitSource { submission_id: String, text: String, version: crate::HistoryHash },
    Read { run_id: String, after: u64 },
    Poll { after: u64 },
    Report { run_id: String, attempt_id: String, event_id: String, body: ReportBody },
    Checkpoint { run_id: String, attempt_id: String, commit: crate::HistoryHash },
    Decide { run_id: String, decision_id: String, allow: bool },
    DecisionState { run_id: String, decision_id: String },
    Runner(RunnerOp),
}

#[derive(Clone, Debug, PartialEq)]
pub enum AgentReply {
    Connected(Vec<Action>),
    Receipt(AgentReceipt),
    Empty,
    Delivery(AgentDelivery),
    Recorded,
    Decided(AgentDisposition),
    Bid(Bid),
    State(RunState),
}

wire::messages! {
    AgentSubmission { #[prost(string, tag="1")] submission_id: String, #[prost(string, tag="2")] text: String }
    AgentReceipt { #[prost(string, tag="1")] submission_id: String, #[prost(string, tag="2")] run_id: String }
    AgentDecision {
        #[prost(string, tag="1")] decision_id: String, #[prost(string, tag="2")] action: String,
        #[prost(string, tag="3")] destination: String, #[prost(string, tag="4")] inputs: String,
        #[prost(int64, tag="5")] expires_ms: i64,
    }
    AgentDisposition { #[prost(string, tag="1")] decision_id: String, #[prost(bool, tag="2")] allow: bool }
    CheckpointRef { #[prost(bytes="vec", tag="1")] producer: Vec<u8>, #[prost(bytes="vec", tag="2")] commit: Vec<u8> }
    AgentReport {
        #[prost(string, tag="1")] event_id: String, #[prost(oneof="ReportBody", tags="2,3,4")] body: Option<ReportBody>,
        #[prost(message, optional, tag="5")] checkpoint: Option<CheckpointRef>,
    }
    AgentDelivery {
        #[prost(uint64, tag="1")] cursor: u64, #[prost(string, tag="2")] run_id: String, #[prost(string, tag="3")] attempt_id: String,
        #[prost(oneof="DeliveryBody", tags="4,5,6,7")] body: Option<DeliveryBody>,
    }
}

#[derive(Clone, PartialEq, Oneof)]
pub enum ReportBody {
    #[prost(string, tag="2")] Progress(String),
    #[prost(message, tag="3")] DecisionRequested(AgentDecision),
    #[prost(string, tag="4")] Result(String),
}

#[derive(Clone, PartialEq, Oneof)]
pub enum DeliveryBody {
    #[prost(string, tag="4")] Assignment(String),
    #[prost(message, tag="5")] Report(AgentReport),
    #[prost(message, tag="6")] Decision(AgentDisposition),
    #[prost(message, tag="7")] Managed(ManagedAssignment),
}

fn source_assignment(delivery: &AgentDelivery) -> bool {
    matches!(&delivery.body, Some(DeliveryBody::Managed(a)) if a.spec.as_ref().is_some_and(|spec|
        spec.inputs.iter().any(|pin| crate::source::is_source(&pin.run_id))))
}

impl CheckpointRef {
    pub fn location(&self) -> Result<(NodeId, crate::HistoryHash)> {
        let producer = self.producer.as_slice().try_into().ok().and_then(|k| NodeId::from_bytes(k).ok()).ok_or_else(|| protocol("invalid checkpoint producer"))?;
        let hash = self.commit.as_slice().try_into().map_err(|_| protocol("invalid checkpoint digest"))?;
        Ok((producer, hash))
    }
}

impl AgentSubmission {
    /// Choose an ID once. After uncertain delivery, reuse the submission from the outbox.
    pub fn new(text: impl Into<String>) -> Self { Self { submission_id: omgui_util::text::random_hex(16), text: text.into() } }
}

impl From<AgentSubmission> for AgentRequest {
    fn from(s: AgentSubmission) -> Self { Self::Submit { submission_id: s.submission_id, text: s.text } }
}

// Request and reply have disjoint envelope tags. The sender is never a wire field.
wire::messages! {
    Packet { #[prost(bytes="vec", tag="1")] destination: Vec<u8>, #[prost(oneof="Direction", tags="2,3")] body: Option<Direction> }
    Command { #[prost(oneof="Op", tags="1,2,3,4,5,6,7,8,9,10,11")] op: Option<Op> }
    RunnerCommand { #[prost(oneof="RunnerOp", tags="1,2,3,4,5,6,7,8,9")] op: Option<RunnerOp> }
    Answer {
        #[prost(oneof="Outcome", tags="1,2,3,4,5,6,7,8,9,10,11,12,13,15")] outcome: Option<Outcome>,
        // The predecessor's pin is immutable even when the successor's own checkpoint changes.
        #[prost(message, optional, tag="14")] handoff: Option<Handoff>,
    }
    PinnedSubmission {
        #[prost(string, tag="1")] submission_id: String, #[prost(string, tag="2")] text: String,
        #[prost(bytes="vec", tag="3")] commit: Vec<u8>,
    }
    SourceSubmission {
        #[prost(string, tag="1")] submission_id: String, #[prost(string, tag="2")] text: String,
        #[prost(bytes="vec", tag="3")] version: Vec<u8>,
    }
    Read { #[prost(string, tag="1")] run_id: String, #[prost(uint64, tag="2")] after: u64 }
    Report {
        #[prost(string, tag="1")] run_id: String, #[prost(string, tag="2")] attempt_id: String,
        #[prost(message, optional, tag="3")] event: Option<AgentReport>,
    }
    SaveCheckpoint { #[prost(string, tag="1")] run_id: String, #[prost(string, tag="2")] attempt_id: String, #[prost(bytes="vec", tag="3")] commit: Vec<u8> }
    Decide { #[prost(string, tag="1")] run_id: String, #[prost(string, tag="2")] decision_id: String, #[prost(bool, optional, tag="3")] allow: Option<bool> }
    DecisionState { #[prost(string, tag="1")] run_id: String, #[prost(string, tag="2")] decision_id: String }
    Rights { #[prost(string, repeated, tag="1")] actions: Vec<String> }
}

#[derive(Clone, PartialEq, Oneof)]
pub enum Direction {
    #[prost(message, tag="2")] Request(Command),
    #[prost(message, tag="3")] Reply(Answer),
}

#[derive(Clone, PartialEq, Oneof)]
pub enum Op {
    #[prost(message, tag="1")] Connect(()),
    #[prost(message, tag="2")] Submit(AgentSubmission),
    #[prost(message, tag="3")] Read(Read),
    #[prost(uint64, tag="4")] Poll(u64),
    #[prost(message, tag="5")] Report(Report),
    #[prost(message, tag="6")] Decide(Decide),
    #[prost(message, tag="7")] Checkpoint(SaveCheckpoint),
    #[prost(message, tag="8")] Runner(RunnerCommand),
    #[prost(message, tag="9")] SubmitPinned(PinnedSubmission),
    #[prost(message, tag="10")] DecisionState(DecisionState),
    #[prost(message, tag="11")] SubmitSource(SourceSubmission),
}

#[derive(Clone, PartialEq, Oneof)]
pub enum Outcome {
    #[prost(message, tag="1")] Connected(Rights),
    #[prost(message, tag="2")] Receipt(AgentReceipt),
    #[prost(message, tag="3")] Empty(()),
    #[prost(message, tag="4")] Delivery(AgentDelivery),
    #[prost(message, tag="5")] Recorded(()),
    #[prost(message, tag="6")] Decided(AgentDisposition),
    #[prost(message, tag="7")] Denied(()),
    #[prost(message, tag="8")] Conflict(()),
    #[prost(message, tag="9")] Invalid(()),
    #[prost(message, tag="10")] Unavailable(()),
    #[prost(message, tag="11")] NotFound(()),
    #[prost(message, tag="12")] Bid(Bid),
    #[prost(message, tag="13")] State(RunState),
    // An older runner must not accept a source assignment, even if it previously bid for it.
    #[prost(message, tag="15")] SourceDelivery(AgentDelivery),
}

impl Packet {
    pub(super) fn request(to: NodeId, request: AgentRequest) -> Self {
        let op = match request {
            AgentRequest::Connect => Op::Connect(()),
            AgentRequest::Submit { submission_id, text } => Op::Submit(AgentSubmission { submission_id, text }),
            AgentRequest::SubmitPinned { submission_id, text, commit } => Op::SubmitPinned(PinnedSubmission { submission_id, text, commit: commit.to_vec() }),
            AgentRequest::SubmitSource { submission_id, text, version } => Op::SubmitSource(SourceSubmission { submission_id, text, version: version.to_vec() }),
            AgentRequest::Read { run_id, after } => Op::Read(Read { run_id, after }),
            AgentRequest::Poll { after } => Op::Poll(after),
            AgentRequest::Report { run_id, attempt_id, event_id, body } => Op::Report(Report { run_id, attempt_id, event: Some(AgentReport { event_id, body: Some(body), checkpoint: None }) }),
            AgentRequest::Checkpoint { run_id, attempt_id, commit } => Op::Checkpoint(SaveCheckpoint { run_id, attempt_id, commit: commit.to_vec() }),
            AgentRequest::Decide { run_id, decision_id, allow } => Op::Decide(Decide { run_id, decision_id, allow: Some(allow) }),
            AgentRequest::DecisionState { run_id, decision_id } => Op::DecisionState(DecisionState { run_id, decision_id }),
            AgentRequest::Runner(op) => Op::Runner(RunnerCommand { op: Some(op) }),
        };
        Self { destination: to.as_bytes().to_vec(), body: Some(Direction::Request(Command { op: Some(op) })) }
    }

    pub(super) fn reply(to: NodeId, result: Result<AgentReply>) -> Self {
        let outcome = match result {
            Ok(AgentReply::Connected(actions)) => Outcome::Connected(Rights { actions: actions.iter().map(|a| a.as_str().into()).collect() }),
            Ok(AgentReply::Receipt(r)) => Outcome::Receipt(r),
            Ok(AgentReply::Empty) => Outcome::Empty(()),
            Ok(AgentReply::Delivery(d)) if source_assignment(&d) => Outcome::SourceDelivery(d),
            Ok(AgentReply::Delivery(d)) => Outcome::Delivery(d),
            Ok(AgentReply::Recorded) => Outcome::Recorded(()),
            Ok(AgentReply::Decided(d)) => Outcome::Decided(d),
            Ok(AgentReply::Bid(bid)) => Outcome::Bid(bid),
            Ok(AgentReply::State(state)) => Outcome::State(state),
            Err(e) => match e.code {
                Errc::PermissionDenied => Outcome::Denied(()),
                Errc::Conflict => Outcome::Conflict(()),
                Errc::Protocol => Outcome::Invalid(()),
                Errc::NotFound => Outcome::NotFound(()),
                _ => { tracing::warn!(%e, "could not serve personal-agent operation"); Outcome::Unavailable(()) }
            },
        };
        Self { destination: to.as_bytes().to_vec(), body: Some(Direction::Reply(Answer { outcome: Some(outcome), handoff: None })) }
    }

    fn addressed(self, to: NodeId) -> Result<Direction> {
        if self.destination.as_slice() != to.as_bytes() { return Err(protocol("incorrect personal-agent recipient")); }
        self.body.ok_or_else(|| protocol("missing personal-agent message"))
    }

    pub(super) fn into_request(self, to: NodeId) -> Result<AgentRequest> {
        let Direction::Request(Command { op: Some(op) }) = self.addressed(to)? else { return Err(protocol("expected a personal-agent operation")); };
        Ok(match op {
            Op::Connect(()) => AgentRequest::Connect,
            Op::Submit(s) => s.into(),
            Op::SubmitPinned(PinnedSubmission { submission_id, text, commit }) => AgentRequest::SubmitPinned {
                submission_id, text, commit: commit.try_into().map_err(|_| protocol("invalid input checkpoint digest"))?,
            },
            Op::SubmitSource(SourceSubmission { submission_id, text, version }) => AgentRequest::SubmitSource {
                submission_id, text, version: version.try_into().map_err(|_| protocol("invalid source version digest"))?,
            },
            Op::Read(Read { run_id, after }) => AgentRequest::Read { run_id, after },
            Op::Poll(after) => AgentRequest::Poll { after },
            Op::Report(Report { run_id, attempt_id, event: Some(AgentReport { event_id, body: Some(body), checkpoint: None }) }) => AgentRequest::Report { run_id, attempt_id, event_id, body },
            Op::Checkpoint(SaveCheckpoint { run_id, attempt_id, commit }) => AgentRequest::Checkpoint {
                run_id, attempt_id, commit: commit.try_into().map_err(|_| protocol("invalid checkpoint digest"))?,
            },
            Op::Decide(Decide { run_id, decision_id, allow: Some(allow) }) => AgentRequest::Decide { run_id, decision_id, allow },
            Op::DecisionState(DecisionState { run_id, decision_id }) => AgentRequest::DecisionState { run_id, decision_id },
            Op::Runner(RunnerCommand { op: Some(op) }) => AgentRequest::Runner(op),
            _ => return Err(protocol("incomplete personal-agent operation")),
        })
    }

    pub(super) fn into_reply(self, to: NodeId) -> Result<AgentReply> {
        let Direction::Reply(Answer { outcome: Some(outcome), .. }) = self.addressed(to)? else { return Err(protocol("expected a personal-agent reply")); };
        Ok(match outcome {
            Outcome::Connected(rights) => {
                if rights.actions.is_empty() || rights.actions.len() > RIGHTS.len() { return Err(protocol("invalid personal-agent rights")); }
                let mut actions = Vec::with_capacity(rights.actions.len());
                for name in rights.actions {
                    let action = Action::parse(&name).filter(|a| RIGHTS.contains(a) && !actions.contains(a)).ok_or_else(|| protocol("invalid personal-agent right"))?;
                    actions.push(action);
                }
                AgentReply::Connected(actions)
            }
            Outcome::Receipt(r) => AgentReply::Receipt(r),
            Outcome::Empty(()) => AgentReply::Empty,
            Outcome::Delivery(d) if !source_assignment(&d) => AgentReply::Delivery(d),
            Outcome::SourceDelivery(d) if source_assignment(&d) => AgentReply::Delivery(d),
            Outcome::Delivery(_) | Outcome::SourceDelivery(_) => return Err(protocol("wrong delivery type for managed input")),
            Outcome::Recorded(()) => AgentReply::Recorded,
            Outcome::Decided(d) => AgentReply::Decided(d),
            Outcome::Bid(bid) => AgentReply::Bid(bid),
            Outcome::State(state) => AgentReply::State(state),
            Outcome::Denied(()) => return fail(Errc::PermissionDenied, "personal-agent access denied for this operation"),
            Outcome::Conflict(()) => return fail(Errc::Conflict, "operation conflicts with the saved personal-agent state"),
            Outcome::Invalid(()) => return Err(protocol("invalid personal-agent operation or recipient")),
            Outcome::Unavailable(()) => return fail(Errc::Io, "the personal agent could not complete this operation"),
            Outcome::NotFound(()) => return fail(Errc::NotFound, "no matching personal-agent record"),
        })
    }
}
