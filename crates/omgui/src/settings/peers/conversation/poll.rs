use futures::stream::{self, StreamExt};
use omgui_p2p::{AgentDecision, AgentDelivery, AgentReply, AgentRequest, DeliveryBody, Node, NodeId, ReportBody, RunPhase, RunState};
use omgui_trust::Action;
use std::collections::HashMap;
use std::time::{Duration, Instant};

use super::{Answer, ClientResult, Conversation, FRESH_FOR};

const PAGE: usize = 8;

#[derive(Clone, Debug)]
pub(super) enum DecisionState {
    Pending,
    Recorded(bool),
    Inactive,
    Unknown(String),
}

#[derive(Default)]
pub(super) struct Watch {
    cursor: u64,
    drained: bool,
    scan: usize,
    pub(super) state: Option<RunState>,
    checked: Option<Instant>,
    pub(super) problem: Option<String>,
    pub(super) events: Vec<AgentDelivery>,
    pub(super) decisions: HashMap<String, DecisionState>,
    pub(super) answering: Option<String>,
    pub(super) answer_epoch: u64,
    pub(super) results: Option<Vec<ClientResult>>,
    pub(super) filenames: HashMap<String, String>,
    pub(super) listing: bool,
    pub(super) results_error: Option<String>,
    pub(super) saving: Option<String>,
    pub(super) save_error: Option<String>,
}

impl Watch {
    pub(super) fn filename<'a>(&'a self, name: &'a str) -> &'a str {
        self.filenames.get(name).map(String::as_str).unwrap_or_else(|| name.rsplit('/').next().unwrap_or(name))
    }

    pub(super) fn current(&self) -> bool {
        self.problem.is_none() && self.state.as_ref().is_some_and(|state| {
            state.phase() == RunPhase::Completed || self.checked.is_some_and(|at| at.elapsed() < FRESH_FOR)
        })
    }

    pub(super) fn can_list_results(&self) -> bool {
        self.current() && self.state.as_ref().is_some_and(|state| state.phase() == RunPhase::Completed)
            && self.results.is_none() && self.results_error.is_none() && !self.listing
    }

    pub(super) fn decision(&self, id: &str) -> Option<(&str, &AgentDecision)> {
        self.events.iter().find_map(|event| {
            decision(event).filter(|decision| decision.decision_id == id).map(|decision| (event.attempt_id.as_str(), decision))
        })
    }

    pub(super) fn apply_decision(&mut self, id: String, status: DecisionState, recent: bool) {
        if matches!(self.decisions.get(&id), Some(DecisionState::Recorded(_))) { return; }
        // A recorded first answer is immutable. An older empty/error reply cannot reopen it
        // or prove a subsequent answer whose delivery was uncertain did not take effect.
        if recent || matches!(status, DecisionState::Recorded(_)) { self.decisions.insert(id, status); }
    }

    pub(super) fn request(&mut self, run: String) -> Request {
        let unresolved = self.events.iter().filter_map(decision).filter(|d| {
            self.answering.as_deref() != Some(&d.decision_id)
                && !matches!(self.decisions.get(&d.decision_id), Some(DecisionState::Recorded(_) | DecisionState::Inactive))
        });
        let ids: Vec<_> = unresolved.map(|d| d.decision_id.as_str()).collect();
        let completed = self.state.as_ref().is_some_and(|state| state.phase() == RunPhase::Completed);
        let settled = completed && self.drained && ids.is_empty() && self.answering.is_none() && self.current();
        let checks = if ids.is_empty() {
            Vec::new()
        } else {
            self.scan %= ids.len();
            let checks = ids.iter().cycle().skip(self.scan).take(PAGE.min(ids.len())).map(|id| (*id).to_owned()).collect();
            self.scan += PAGE;
            checks
        };
        Request { run, after: self.cursor, answer_epoch: self.answer_epoch, settled, checks }
    }
}

pub(super) fn decision(event: &AgentDelivery) -> Option<&AgentDecision> {
    match event.body.as_ref()? {
        DeliveryBody::Report(report) => match report.body.as_ref()? {
            ReportBody::DecisionRequested(decision) => Some(decision),
            _ => None,
        },
        _ => None,
    }
}

pub(super) struct Request {
    run: String,
    after: u64,
    answer_epoch: u64,
    settled: bool,
    checks: Vec<String>,
}

#[derive(Clone, Debug)]
pub struct Sample {
    rights: Answer<Vec<Action>>,
    rights_checked: Instant,
    run: Option<String>,
    update: Option<RunUpdate>,
}

#[derive(Clone, Debug)]
struct RunUpdate {
    checked: Instant,
    state: Answer<RunState>,
    events: Vec<AgentDelivery>,
    read: Answer<bool>,
    answer_epoch: u64,
    decisions: Vec<(String, DecisionState)>,
}

pub(super) async fn refresh(node: Node, peer: NodeId, request: Option<Request>) -> Sample {
    let rights = match node.agent_call(peer, AgentRequest::Connect).await {
        Ok(AgentReply::Connected(rights)) => Ok(rights),
        Ok(_) => Err("The peer did not confirm your personal-agent rights".to_owned()),
        Err(error) => Err(error.to_string()),
    };
    let rights_checked = Instant::now();
    let read = rights.as_ref().is_ok_and(|rights| rights.contains(&Action::Read));
    let (run, update) = match request {
        Some(mut request) if read && !request.settled => {
            let update = refresh_run(&node, peer, &mut request).await;
            (Some(request.run), Some(update))
        }
        Some(request) => (Some(request.run), None),
        None => (None, None),
    };
    Sample { rights, rights_checked, run, update }
}

async fn refresh_run(node: &Node, peer: NodeId, request: &mut Request) -> RunUpdate {
    let run = &request.run;
    let sample = async {
        let state = node.agent_run_state(peer, run).await;
        (state, Instant::now())
    };
    let ((state, checked), (events, read)) = tokio::join!(sample, read_events(node, peer, run, request.after));
    let state = match state {
        Ok(state) if state.run_id == *run => Ok(state),
        Ok(_) => Err("The personal agent returned a different run".to_owned()),
        Err(error) => Err(error.to_string()),
    };
    let completed = state.as_ref().is_ok_and(|state| state.phase() == RunPhase::Completed);
    request.checks.extend(events.iter().filter_map(decision).map(|d| d.decision_id.clone()));
    let decisions = stream::iter(std::mem::take(&mut request.checks)).map(|id| async move {
        let call = AgentRequest::DecisionState { run_id: run.clone(), decision_id: id.clone() };
        let status = match node.agent_call(peer, call).await {
            Ok(AgentReply::Decided(saved)) if saved.decision_id == id => DecisionState::Recorded(saved.allow),
            Ok(AgentReply::Empty) if completed => DecisionState::Inactive,
            Ok(AgentReply::Empty) => DecisionState::Pending,
            Ok(_) => DecisionState::Unknown("The personal agent did not confirm this decision".to_owned()),
            Err(error) => DecisionState::Unknown(error.to_string()),
        };
        (id, status)
    }).buffered(PAGE).collect().await;
    RunUpdate { checked, state, events, read, answer_epoch: request.answer_epoch, decisions }
}

async fn read_events(node: &Node, peer: NodeId, run: &str, mut after: u64) -> (Vec<AgentDelivery>, Answer<bool>) {
    let mut events = Vec::new();
    for _ in 0..PAGE {
        let call = AgentRequest::Read { run_id: run.to_owned(), after };
        match node.agent_call(peer, call).await {
            Ok(AgentReply::Delivery(event)) if event.run_id == run && event.cursor > after && matches!(event.body, Some(DeliveryBody::Report(_))) => {
                after = event.cursor;
                events.push(event);
            }
            Ok(AgentReply::Empty) => return (events, Ok(true)),
            Ok(_) => return (events, Err("The personal agent returned an unexpected run update".to_owned())),
            Err(error) => return (events, Err(error.to_string())),
        }
    }
    (events, Ok(false))
}

impl Conversation {
    pub(super) fn apply_poll(&mut self, sample: Sample, showing: bool) -> bool {
        self.polling = false;
        let changed_run = showing && self.active_run() != sample.run.as_deref();
        let could_submit = self.rights.as_ref().is_some_and(|rights| rights.contains(&Action::Submit));
        let connection_failed = sample.rights.is_err();
        match sample.rights {
            Ok(rights) => { self.rights = Some(rights); self.rights_checked = Some(sample.rights_checked); self.connection_error = None; }
            Err(error) => { self.rights = None; self.rights_checked = None; self.connection_error = Some(error); }
        }
        if !could_submit && self.has(Action::Submit) { self.failed_delivery.clear(); }
        let mut delay = Duration::from_secs(4);
        let mut failed = connection_failed;
        let mut more = false;
        if let (Some(run), Some(update)) = (sample.run, sample.update)
            && let Some(watch) = self.watches.get_mut(&run)
        {
            match watch.apply_run(update) {
                Ok(catch_up) => more = catch_up,
                Err(()) => failed = true,
            }
            delay = match watch.state.as_ref().map(RunState::phase) {
                Some(RunPhase::Completed) if !more => Duration::from_secs(15),
                Some(RunPhase::Stopped) => Duration::from_secs(8),
                _ => Duration::from_secs(2),
            };
        } else if showing && self.active_run().is_some() && self.has(Action::Read) && !changed_run {
            // The completed journal is immutable; subsequent checks need only live rights.
            delay = Duration::from_secs(15);
        }
        if failed {
            self.failures = (self.failures + 1).min(4);
            delay = Duration::from_secs((2_u64 << self.failures).min(30));
        } else {
            self.failures = 0;
        }
        self.next_poll = Instant::now() + delay;
        (showing && more && !failed) || changed_run
    }
}

impl Watch {
    fn apply_run(&mut self, update: RunUpdate) -> Result<bool, ()> {
        if let Some(last) = update.events.last() { self.cursor = last.cursor; }
        self.events.extend(update.events);
        let terminal_before = self.state.as_ref().is_some_and(|state| state.phase() == RunPhase::Completed);
        self.problem = match update.state {
            Ok(state) => { self.state = Some(state); self.checked = Some(update.checked); None }
            Err(error) => Some(format!("Couldn't check run status: {error}")),
        };
        match update.read {
            // Status and the journal page are read in parallel. The first terminal
            // status can race an earlier Empty, before the last report committed.
            Ok(drained) => self.drained = drained && (terminal_before || !self.state.as_ref().is_some_and(|s| s.phase() == RunPhase::Completed)),
            Err(error) => {
                self.drained = false;
                if self.problem.is_none() { self.problem = Some(format!("Couldn't read run updates: {error}")); }
            }
        }
        let recent = self.answer_epoch == update.answer_epoch;
        for (id, status) in update.decisions { self.apply_decision(id, status, recent); }
        if self.problem.is_some() { return Err(()); }
        Ok(!self.drained || (!recent && self.answering.is_none()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn maestro_uncertain_answer_is_not_reopened_by_a_stale_read() {
        let mut watch = Watch::default();
        let id = "approve-1".to_owned();
        watch.apply_decision(id.clone(), DecisionState::Unknown("reply lost".into()), true);
        watch.apply_decision(id.clone(), DecisionState::Pending, false);
        assert!(matches!(&watch.decisions[&id], DecisionState::Unknown(detail) if detail == "reply lost"));
        watch.apply_decision(id.clone(), DecisionState::Recorded(false), false);
        watch.apply_decision(id.clone(), DecisionState::Pending, true);
        assert!(matches!(watch.decisions[&id], DecisionState::Recorded(false)));
    }

    #[test]
    fn maestro_completed_watch_waits_for_the_tail_and_recorded_decisions() {
        let mut watch = Watch::default();
        let terminal = RunState { run_id: "run".into(), phase: RunPhase::Completed as i32, ..RunState::default() };
        let sample = RunUpdate {
            checked: Instant::now(), state: Ok(terminal), events: Vec::new(), read: Ok(true),
            answer_epoch: 0, decisions: Vec::new(),
        };
        // This Empty can be older than the terminal status read on the parallel stream.
        assert_eq!(watch.apply_run(sample.clone()), Ok(true));
        assert!(!watch.request("run".into()).settled);
        let decision = AgentDecision { decision_id: "d".into(), ..Default::default() };
        let report = omgui_p2p::AgentReport { body: Some(ReportBody::DecisionRequested(decision)), ..Default::default() };
        let event = AgentDelivery { cursor: 7, body: Some(DeliveryBody::Report(report)), ..Default::default() };
        assert_eq!(watch.apply_run(RunUpdate { events: vec![event], ..sample }), Ok(false));
        let request = watch.request("run".into());
        assert_eq!(request.after, 7);
        assert!(!request.settled, "terminal before reading a lost decision reply");
        watch.apply_decision("d".into(), DecisionState::Recorded(true), true);
        assert!(watch.request("run".into()).settled);
    }
}
