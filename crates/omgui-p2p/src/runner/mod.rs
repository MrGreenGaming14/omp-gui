mod executor;
mod inputs;
pub(crate) mod model;

pub use executor::{RunnerExit, RunnerWork};
pub(crate) use executor::RunnerService;
pub(crate) use inputs::prepare_inputs;
pub use model::*;

use crate::source;
use crate::{AgentDelivery, AgentReply, AgentRequest, DeliveryBody, Node, NodeId, protocol};
use futures::{StreamExt, stream};
use omgui_trust::{Action, GrantId, Request, Resource, VerifiedGrant};
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::time::now_ms;
use std::collections::BTreeMap;
use std::time::{Duration, Instant};

// Leave room for the enclosing five-second client exchange, even when a runner is offline.
const PROBE_TIMEOUT: Duration = Duration::from_millis(1500);
const SOURCE_OFFLINE: &str = "source owner is offline or incompatible";
const SOURCE_NOT_ENROLLED: &str = "source owner is not enrolled as a runner";
const SOURCE_OPT_OUT: &str = "source owner runner enrollment or opt-in is missing";
type Enrollments = BTreeMap<NodeId, Vec<(GrantId, Option<i64>)>>;

pub(crate) fn enrolled(node: &Node, grants: &[(GrantId, Option<i64>)]) -> bool {
    let now = now_ms();
    grants.iter().any(|(id, end)| end.is_none_or(|until| until > now) && !node.grant_store().is_revoked(id))
}

impl Node {
    pub(crate) fn runner_enrollments(&self) -> Result<Enrollments> {
        let now = now_ms();
        let mut runners = Enrollments::new();
        for g in self.grant_store().issued()? {
            if g.parent.is_none() && g.revoked_ms.is_none() && g.until_ms.is_none_or(|t| t > now)
                && g.scopes.iter().flatten().any(|s| s.resource == Resource::PersonalAgent && s.actions.contains(&Action::Run)) {
                let runner = NodeId::try_from(g.holder).map_err(|_| Error::new(Errc::Corrupt, "invalid enrolled runner key"))?;
                runners.entry(runner).or_default().push((g.id, g.until_ms));
            }
        }
        Ok(runners)
    }

    /// Automatically schedule new submissions with an authority-chosen adapter policy. Unknown effects stay exclusive.
    /// Without a default, accepted requests wait for an explicit local plan.
    pub fn set_default_runner_spec(&self, spec: Option<&TaskSpec>) -> Result<()> {
        if let Some(spec) = spec {
            spec.validate()?;
            if spec.source_owner()?.is_some() { return fail(Errc::InvalidArgument, "default requirements cannot specify a source-only file"); }
            if !spec.effects.is_empty() { return fail(Errc::InvalidArgument, "unclassified submissions need an exclusive effect reservation"); }
        }
        self.0.agent.set_default_plan(spec)
    }

    /// Plan a previously accepted run on its authority. Effects come from the trusted planner, not the submitting peer.
    pub async fn schedule_run(&self, run_id: &str, spec: TaskSpec) -> Result<RunState> {
        executable_run_id(run_id)?;
        let spec = self.0.agent.plan(run_id, spec)?;
        place(self, run_id, &spec, None, || true).await
    }

    pub async fn agent_run_state(&self, agent: NodeId, run_id: &str) -> Result<RunState> {
        self.runner_state_call(agent, RunnerOp::Status(run_id.to_owned())).await
    }

    /// Authorize one named successor of a confirmed stop at this exact checkpoint. Never called on a timeout.
    pub async fn handoff_run(&self, agent: NodeId, handoff: Handoff) -> Result<RunState> {
        self.runner_state_call(agent, RunnerOp::Handoff(handoff)).await
    }

    async fn runner_state_call(&self, agent: NodeId, op: RunnerOp) -> Result<RunState> {
        match self.agent_call(agent, AgentRequest::Runner(op)).await? {
            AgentReply::State(state) => Ok(state), _ => Err(protocol("expected the addressed run state")),
        }
    }

    pub(crate) async fn receive_managed_assignment(&self, agent: NodeId, delivery: &AgentDelivery) -> Result<()> {
        let Some(DeliveryBody::Managed(work)) = &delivery.body else { return Err(protocol("expected an addressed managed assignment")); };
        work.validate_delivery(&delivery.run_id, &delivery.attempt_id)?;
        let spec = work.spec.as_ref().expect("validated managed assignment spec");
        if let Some(owner) = spec.source_owner()? {
            if owner != self.key() { return fail(Errc::PermissionDenied, "source work requires its file owner"); }
            let pin = &spec.inputs[0];
            self.verify_assigned_source(agent, &delivery.run_id, &delivery.attempt_id, pin).await?;
        }
        self.0.agent.receive_managed(agent, delivery)
    }
}

async fn probe(node: &Node, peer: NodeId, op: RunnerOp) -> Result<AgentReply> {
    tokio::time::timeout(PROBE_TIMEOUT, node.agent_call(peer, AgentRequest::Runner(op))).await
        .map_err(|_| Error::new(Errc::Timeout, "runner did not answer the reachability check"))?
}

fn declined(reason: impl Into<String>) -> Bid { Bid { reason: reason.into(), ..Bid::default() } }

pub(crate) async fn place(node: &Node, run_id: &str, spec: &TaskSpec, handoff: Option<&Handoff>, allowed: impl Fn() -> bool) -> Result<RunState> {
    let owner = spec.source_owner()?;
    let target = handoff.map(|h| key(&h.target)).transpose()?;
    if let (Some(owner), Some(target)) = (owner, target) {
        if owner != target { return fail(Errc::PermissionDenied, "source-only work cannot move to another runner"); }
    }
    if let Some(h) = handoff {
        if let Some(saved) = node.0.agent.handoff_replay(h)? {
            return if allowed() { Ok(saved) } else { fail(Errc::PermissionDenied, "handoff authorization ended") };
        }
    } else {
        let state = node.0.agent.run_state(run_id)?;
        if state.phase() != RunPhase::Waiting { return Ok(state); }
    }
    let grants = node.runner_enrollments()?;
    let resume = handoff.map(|h| ResumePoint { attempt_id: h.previous.clone(), checkpoint: h.checkpoint.clone(), source: h.source.clone() });
    let peers = grants.keys().copied().filter(|p| owner.or(target).is_none_or(|k| k == *p));
    let grants_ref = &grants;
    let bids = stream::iter(peers).map(|peer| {
        let check = Probe { run_id: run_id.to_owned(), spec: Some(spec.clone()), resume: resume.clone() };
        let request = if owner.is_some() { RunnerOp::ProbeSource(check) } else { RunnerOp::Probe(check) };
        async move {
            let started = Instant::now();
            if !enrolled(node, &grants_ref[&peer]) {
                return (peer, declined(if owner.is_some() { SOURCE_NOT_ENROLLED } else { "runner enrollment ended" }), 0);
            }
            let bid = match probe(node, peer, request).await {
                Ok(AgentReply::Bid(b)) => b,
                Err(e) if e.code == Errc::PermissionDenied => declined(if owner.is_some() { SOURCE_OPT_OUT } else { "runner enrollment or opt-in is missing" }),
                _ => declined(if owner.is_some() { SOURCE_OFFLINE } else { "runner unreachable or incompatible" }),
            };
            (peer, bid, started.elapsed().as_millis() as u64)
        }
    }).buffered(8).collect::<Vec<_>>().await;
    if !allowed() { return fail(Errc::PermissionDenied, "handoff authorization expired or was revoked"); }
    let fallback = if owner.is_some() { SOURCE_NOT_ENROLLED } else { "no enrolled runner available" };
    let reason = bids.iter().find(|(_, b, _)| !b.reason.is_empty()).map_or(fallback, |(_, b, _)| b.reason.as_str());
    // The grant records were sampled before network I/O; check expiry and live revocation under the reservation transaction.
    node.0.agent.place(run_id, handoff, &bids, reason,
        |peer| allowed() && owner.is_none_or(|owner| peer == owner) && grants.get(&peer).is_some_and(|g| enrolled(node, g)))
}

async fn bid(node: &Node, agent: NodeId, p: Probe) -> Result<Bid> {
    let profile = node.runner_profile(agent).ok_or_else(|| Error::new(Errc::PermissionDenied, "this node is not offering work to that agent"))?;
    let spec = p.spec.as_ref().ok_or_else(|| protocol("missing runner requirements"))?;
    if !node.permits_summary_offer(agent, spec) { return Ok(declined("runner is reserved for another owner-only request")); }
    if let Some(owner) = spec.source_owner()? {
        if owner != node.key() { return fail(Errc::PermissionDenied, "source work requires its file owner"); }
        if let Err(e) = node.verify_source_input(agent, &spec.inputs[0]).await {
            let reason = match e.msg.as_str() {
                source::CHANGED => source::CHANGED,
                source::REVOKED => source::REVOKED,
                source::NOT_AUTHORIZED => source::NOT_AUTHORIZED,
                source::BUSY => source::BUSY,
                _ if e.code == Errc::PermissionDenied => SOURCE_OPT_OUT,
                _ => "could not verify the owner-only input",
            };
            return Ok(declined(reason));
        }
    }
    if let Some(reason) = profile.blocker(spec, now_ms()) { return Ok(declined(reason)); }
    let (slots, memory_bytes, disk_bytes) = node.offered_capacity(agent, &profile)?;
    if slots == 0 { return Ok(declined("no free runner slot")); }
    if memory_bytes < spec.memory_bytes { return Ok(declined("insufficient free memory")); }
    let missing_bytes = match inputs::cost(node, agent, &p.run_id, spec, p.resume.as_ref()).await {
        Ok(n) => n,
        Err(e) => { tracing::debug!(%agent, error = %e, "pinned runner input is unavailable"); return Ok(declined("cannot verify the pinned inputs or checkpoint")); }
    };
    if spec.disk_bytes.checked_add(missing_bytes).is_none_or(|n| disk_bytes < n) { return Ok(declined("insufficient disk for the task and its inputs")); }
    Ok(Bid { missing_bytes, awake_until_ms: profile.awake_until_ms, slots, memory_bytes, disk_bytes, reason: String::new() })
}

async fn runner_availability(node: &Node, state: &RunState) -> Result<(bool, String)> {
    let runner = key(&state.runner)?;
    if state.phase() == RunPhase::Assigned {
        let spec = match node.0.agent.spec(&state.run_id) {
            Ok(spec) => Some(spec),
            Err(e) if e.code == Errc::NotFound => None, // Legacy assignment.
            Err(e) => return Err(e),
        };
        if let Some(spec) = spec {
            if let Some(owner) = spec.source_owner()? {
                if runner != owner { return Ok((false, "assignment is not addressed to the source owner".into())); }
                if !node.runner_enrollments()?.get(&owner).is_some_and(|g| enrolled(node, g)) {
                    return Ok((false, SOURCE_NOT_ENROLLED.into()));
                }
                let op = RunnerOp::ProbeSource(Probe { run_id: state.run_id.clone(), spec: Some(spec), resume: None });
                return Ok(match probe(node, owner, op).await {
                    Ok(AgentReply::Bid(bid)) => (true, bid.reason),
                    Err(e) if e.code == Errc::PermissionDenied => (false, SOURCE_OPT_OUT.into()),
                    _ => (false, SOURCE_OFFLINE.into()),
                });
            }
        }
    }
    Ok((matches!(probe(node, runner, RunnerOp::Ping(())).await, Ok(AgentReply::Recorded)), String::new()))
}

pub(crate) async fn dispatch(node: &Node, peer: NodeId, proven: &[VerifiedGrant], op: RunnerOp) -> Result<AgentReply> {
    let allows = |action| node.0.grants.access.allows_presented(proven, &Request::personal_agent(action), now_ms());
    let check = |action| if allows(action) { Ok(()) } else { fail(Errc::PermissionDenied, "missing personal-agent right") };
    // These read-only messages go the other way: the dialer is the authority that enrolled *us*.
    match op {
        RunnerOp::Probe(p) | RunnerOp::ProbeSource(p) => {
            node.require_runner_enrollment(peer)?;
            let offer = bid(node, peer, p).await?;
            node.require_runner_enrollment(peer)?;
            Ok(AgentReply::Bid(offer))
        }
        RunnerOp::Ping(()) => { node.require_runner_enrollment(peer)?; Ok(AgentReply::Recorded) }
        RunnerOp::Status(run_id) => {
            check(Action::Read)?;
            let mut state = node.0.agent.run_state(&run_id)?;
            if matches!(state.phase(), RunPhase::Assigned | RunPhase::Running) {
                let (reachable, reason) = runner_availability(node, &state).await?;
                let current = node.0.agent.run_state(&run_id)?;
                let same = current.attempt_id == state.attempt_id && matches!(current.phase(), RunPhase::Assigned | RunPhase::Running);
                state = current;
                if same {
                    state.reachable = Some(reachable);
                    if state.phase() == RunPhase::Assigned && !reason.is_empty() { state.reason = reason; }
                    if source::definitive_decline(&state.reason).is_some() { node.0.placement_wake.notify_one(); }
                }
            }
            check(Action::Read)?;
            Ok(AgentReply::State(state))
        }
        RunnerOp::Handoff(h) => {
            check(Action::Handoff)?;
            let spec = node.0.agent.spec(&h.run_id)?;
            Ok(AgentReply::State(place(node, &h.run_id, &spec, Some(&h), || allows(Action::Handoff)).await?))
        }
        RunnerOp::Begin(a) => { check(Action::Run)?; node.0.agent.begin(peer, &a)?; Ok(AgentReply::Recorded) }
        RunnerOp::End(a) => {
            check(Action::Run)?;
            node.0.agent.end(peer, &a)?;
            node.0.placement_wake.notify_one();
            Ok(AgentReply::Recorded)
        }
        RunnerOp::SummarizeSource(id) => {
            check(Action::Submit)?;
            check(Action::Run)?;
            crate::source_summary::assignment(node, peer, &id, || allows(Action::Submit) && allows(Action::Run)).await
        }
        RunnerOp::DeclineSource(decline) => {
            check(Action::Run)?;
            let pin = decline.pin.as_ref().ok_or_else(|| protocol("missing declined source pin"))?;
            if !node.0.agent.retire_source_assignment(peer, &decline.run_id, &decline.attempt_id, pin, &decline.reason)? {
                return fail(Errc::PermissionDenied, "decline requires the current unstarted source assignment");
            }
            node.0.placement_wake.notify_one();
            Ok(AgentReply::Recorded)
        }
    }
}

pub(crate) async fn dispatcher(weak: std::sync::Weak<crate::node::Inner>, wake: std::sync::Arc<tokio::sync::Notify>) {
    loop {
        wake.notified().await;
        let Some(node) = weak.upgrade().map(Node) else { break };
        reconsider(&node).await;
    }
}

async fn retire_invalid_sources(node: &Node) {
    let runs = match node.0.agent.assigned_source_runs() {
        Ok(runs) => runs,
        Err(e) => { tracing::warn!(%e, "cannot list unstarted source assignments"); return; }
    };
    stream::iter(runs).for_each_concurrent(8, |run| async move {
        let result = async {
            let state = node.0.agent.run_state(&run)?;
            if state.phase() != RunPhase::Assigned { return Ok::<_, Error>(()); }
            let (_, reason) = runner_availability(node, &state).await?;
            let Some(reason) = source::definitive_decline(&reason) else { return Ok(()); };
            let spec = node.0.agent.spec(&run)?;
            let Some(pin) = spec.inputs.first() else { return Ok(()); };
            node.0.agent.retire_source_assignment(key(&state.runner)?, &run, &state.attempt_id, pin, reason)?;
            Ok(())
        }.await;
        if let Err(e) = result { tracing::debug!(%run, %e, "could not reconsider the unstarted source assignment"); }
    }).await;
}

async fn reconsider(node: &Node) {
    node.sync_runner_stops().await;
    retire_invalid_sources(node).await;
    let waiting = match node.0.agent.waiting() { Ok(r) => r, Err(e) => { tracing::warn!(%e, "cannot list waiting runs"); return; } };
    for run in waiting {
        let result = async { let spec = node.0.agent.spec(&run)?; place(node, &run, &spec, None, || true).await }.await;
        if let Err(e) = result { tracing::debug!(%run, %e, "could not reconsider waiting run"); }
    }
}
