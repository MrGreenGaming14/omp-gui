use super::model::hash;
use super::prepare_inputs;
use crate::{AgentReply, AgentRequest, Checkpoint, EndAttempt, EntryKind, HistoryHash, HistoryRun, Node, NodeId, RunAttempt, RunnerOp, RunnerProfile, TaskSpec};
use futures::{StreamExt, stream};
use omgui_trust::{Action, PublicKey, Request};
use omgui_util::LockExt;
use omgui_util::error::{Context, Errc, Error, Result, fail};
use omgui_util::time::now_ms;
use std::collections::HashMap;
use std::fs::{File, OpenOptions, TryLockError};
use std::sync::{Mutex, MutexGuard, TryLockError as TryMutexError};

#[derive(Default)]
pub(crate) struct RunnerService {
    state: Mutex<RunnerState>,
    source_io: Mutex<()>,
}

impl RunnerService {
    pub(crate) fn try_source_read(&self) -> Result<MutexGuard<'_, ()>> {
        match self.source_io.try_lock() {
            Ok(guard) => Ok(guard),
            Err(TryMutexError::Poisoned(err)) => Ok(err.into_inner()),
            Err(TryMutexError::WouldBlock) => fail(Errc::Busy, crate::source::BUSY),
        }
    }
}

#[derive(Default)]
struct RunnerState {
    profiles: HashMap<NodeId, RunnerProfile>,
    // A desktop summary click temporarily offers one exact task, not general worker capacity.
    summary: Option<(NodeId, TaskSpec)>,
    // Retain ownership across endpoint stop, opt-out, and the full lifetime of a callback.
    lock: Option<File>,
}

impl RunnerState {
    fn permits(&self, agent: NodeId, spec: &TaskSpec) -> bool {
        self.summary.as_ref().is_none_or(|(owner, only)| *owner != agent || only == spec)
    }
}

pub(crate) struct SummaryOffer<'a> { node: &'a Node, agent: NodeId }

impl Drop for SummaryOffer<'_> {
    fn drop(&mut self) {
        let mut state = self.node.0.runners.state.locked();
        state.profiles.remove(&self.agent);
        state.summary = None;
        drop(state);
        self.node.changed();
    }
}

#[derive(Debug)]
pub struct RunnerWork {
    pub run: HistoryRun,
    pub attempt_id: String,
    pub text: String,
    pub spec: TaskSpec,
    pub checkpoint: Option<Checkpoint>,
}

#[derive(Debug)]
pub enum RunnerExit {
    Stopped { checkpoint: HistoryHash, reason: String },
    Completed { checkpoint: HistoryHash },
}

impl Node {
    /// Opt this device into managed runner work from one authority. This never executes an assignment.
    pub fn configure_runner(&self, agent: NodeId, profile: Option<RunnerProfile>) -> Result<()> {
        let mut state = self.0.runners.state.locked();
        match profile {
            Some(profile) => {
                profile.validate()?;
                if state.summary.as_ref().is_some_and(|(a, _)| *a == agent) {
                    return fail(Errc::Busy, "this runner is reserved for a file summary");
                }
                self.lock_runner(&mut state)?;
                state.profiles.insert(agent, profile);
            }
            None => { state.profiles.remove(&agent); }
        }
        drop(state);
        self.changed();
        Ok(())
    }

    fn lock_runner(&self, state: &mut RunnerState) -> Result<()> {
        if state.lock.is_some() { return Ok(()); }
        let path = self.config().data_dir.join(format!("runner-{}.lock", PublicKey::from(self.key())));
        let file = OpenOptions::new().create(true).truncate(false).write(true).open(&path).with_context(|| path.display())?;
        match file.try_lock() {
            Ok(()) => (),
            Err(TryLockError::WouldBlock) => return fail(Errc::Locked, "another process or node owns this runner"),
            Err(TryLockError::Error(e)) => return Err(e).with_context(|| path.display()),
        }
        self.0.agent.recover_local()?;
        state.lock = Some(file);
        Ok(())
    }

    pub(crate) fn permits_summary_offer(&self, agent: NodeId, spec: &TaskSpec) -> bool {
        self.0.runners.state.locked().permits(agent, spec)
    }

    pub(crate) fn offer_summary(&self, agent: NodeId, spec: TaskSpec) -> Result<Option<SummaryOffer<'_>>> {
        let mut state = self.0.runners.state.locked();
        if state.summary.is_some() { return fail(Errc::Busy, "another file summary is already in progress"); }
        if let Some(profile) = state.profiles.get(&agent) {
            if let Some(reason) = profile.blocker(&spec, now_ms()) { return fail(Errc::Busy, reason); }
            return Ok(None); // Do not replace an explicitly configured worker or tear it down.
        }
        self.lock_runner(&mut state)?;
        state.profiles.insert(agent, RunnerProfile {
            adapters: vec![spec.adapter.clone()], models: vec![spec.model.clone()], slots: 1,
            memory_bytes: spec.memory_bytes, disk_bytes: spec.disk_bytes, awake_until_ms: i64::MAX, ..Default::default()
        });
        state.summary = Some((agent, spec));
        drop(state);
        self.changed();
        Ok(Some(SummaryOffer { node: self, agent }))
    }

    pub(crate) fn runner_profile(&self, agent: NodeId) -> Option<RunnerProfile> {
        self.0.runners.state.locked().profiles.get(&agent).cloned()
    }

    pub(crate) fn offered_capacity(&self, agent: NodeId, profile: &RunnerProfile) -> Result<(u32, u64, u64)> {
        self.0.agent.local_capacity(agent, profile)
    }

    /// Execute an authenticated, addressed attempt at most once. The callback must join its work
    /// before returning. A return of `true` means the callback ran, not that its exit has synced.
    pub async fn run_assigned<F, Fut>(&self, run: &HistoryRun, attempt: &str, work: F) -> Result<bool>
    where
        F: FnOnce(RunnerWork) -> Fut,
        Fut: Future<Output = Result<RunnerExit>>,
    {
        let Some(assignment) = self.0.agent.local_assignment(run, attempt)? else { return Ok(false); };
        let spec = assignment.spec.expect("validated saved assignment spec");
        spec.validate()?;
        let source = if spec.source_owner()?.is_some() { Some(&spec.inputs[0]) } else { None };
        let begin = RunAttempt { run_id: run.run_id.clone(), attempt_id: attempt.to_owned() };
        begin.validate()?;
        {
            let state = self.0.runners.state.locked();
            self.ready_runner(&state, run.agent, &spec)?;
        }
        let checkpoint = prepare_inputs(self, run.agent, &run.run_id, &spec, assignment.resume.as_ref()).await?;
        if let Some(pin) = source { self.verify_assigned_source(run.agent, &run.run_id, attempt, pin).await?; }
        let (mut fence, reserved_limits) = {
            let state = self.0.runners.state.locked();
            let profile = self.ready_runner(&state, run.agent, &spec)?;
            if !self.0.agent.reserve_local(run, attempt, profile, &spec)? { return Ok(false); }
            (AttemptFence { node: self, run, attempt, phase: FencePhase::Starting }, limits_of(profile))
        };
        self.runner_record(run.agent, AgentRequest::Runner(RunnerOp::Begin(begin))).await?;
        if let Some(pin) = source { self.verify_source_input(run.agent, pin).await?; }
        {
            let state = self.0.runners.state.locked();
            let profile = self.ready_runner(&state, run.agent, &spec)?;
            let current = limits_of(profile);
            if current.0 < reserved_limits.0 || current.1 < reserved_limits.1 || current.2 < reserved_limits.2 {
                return fail(Errc::Busy, "runner capacity changed during start; retry the assignment");
            }
            self.0.agent.start_local(run, attempt)?;
            fence.phase = FencePhase::Running;
        }
        let adapter = spec.adapter.clone();
        let result = match work(RunnerWork { run: run.clone(), attempt_id: attempt.to_owned(), text: assignment.text, spec, checkpoint }).await {
            Ok(exit) => match fence.finish(exit, &adapter) {
                Ok(()) => Ok(true),
                Err(error) => {
                    fence.interrupt("Runner returned an invalid terminal checkpoint or outcome")?;
                    Err(error)
                }
            },
            Err(error) => {
                fence.interrupt("Runner work failed before a verified terminal outcome")?;
                Err(error)
            }
        };
        self.changed();
        if let Err(error) = self.sync_runner_attempt(run, attempt).await {
            tracing::debug!(agent = %run.agent, run_id = %run.run_id, %attempt, %error, "runner outcome remains queued");
        }
        result
    }

    /// Re-send any saved terminal outcome for this attempt. No callback is started by syncing.
    pub async fn sync_runner_attempt(&self, run: &HistoryRun, attempt: &str) -> Result<()> {
        let Some(end) = self.0.agent.local_end(run, attempt)? else { return Ok(()); };
        if !end.checkpoint.is_empty() {
            let commit = hash(&end.checkpoint)?;
            self.runner_record(run.agent, AgentRequest::Checkpoint {
                run_id: end.run_id.clone(), attempt_id: end.attempt_id.clone(), commit,
            }).await?;
        }
        self.runner_record(run.agent, AgentRequest::Runner(RunnerOp::End(end))).await?;
        self.0.agent.local_end_delivered(run, attempt)?;
        self.changed();
        Ok(())
    }

    pub(crate) async fn sync_runner_stops(&self) {
        let pending = match self.0.agent.pending_local_ends() {
            Ok(pending) => pending,
            Err(error) => { tracing::warn!(%error, "could not load pending runner outcomes"); return; }
        };
        stream::iter(pending).for_each_concurrent(4, |(run, attempt)| async move {
            if let Err(error) = self.sync_runner_attempt(&run, &attempt).await {
                tracing::debug!(agent = %run.agent, run_id = %run.run_id, %attempt, %error, "runner outcome remains queued");
            }
        }).await;
    }

    pub(crate) fn commit_runner_history(&self, run: &HistoryRun, attempt: &str, commit: impl FnOnce() -> Result<HistoryHash>) -> Result<HistoryHash> {
        let state = self.0.runners.state.locked();
        match self.0.agent.managed_running(run, attempt)? {
            Some(true) if state.lock.is_some() => {
                let hash = commit()?;
                self.0.agent.note_pin(run, attempt, hash)?;
                Ok(hash)
            }
            Some(_) => fail(Errc::PermissionDenied, "this node does not own the running managed attempt"),
            None => {
                drop(state);
                self.0.agent.require_assignment(run, attempt)?;
                commit()
            }
        }
    }

    pub(crate) fn require_runner_enrollment(&self, agent: NodeId) -> Result<()> {
        let state = self.0.runners.state.locked();
        if !state.profiles.contains_key(&agent) {
            return fail(Errc::PermissionDenied, "not configured as a runner for this authority");
        }
        self.require_run_grant(agent, now_ms())
    }

    fn require_run_grant(&self, agent: NodeId, now: i64) -> Result<()> {
        if !self.grant_store().permits_local(&self.0.grants.identity, &PublicKey::from(agent), &Request::personal_agent(Action::Run), now)? {
            return fail(Errc::PermissionDenied, "the local run enrollment has expired or was revoked");
        }
        Ok(())
    }

    fn ready_runner<'a>(&self, state: &'a RunnerState, agent: NodeId, spec: &TaskSpec) -> Result<&'a RunnerProfile> {
        if !state.permits(agent, spec) { return fail(Errc::PermissionDenied, "this source runner opted in to a different request"); }
        let profile = state.profiles.get(&agent).ok_or_else(|| Error::new(Errc::PermissionDenied, "not configured as a runner for this authority"))?;
        let now = now_ms();
        if let Some(reason) = profile.blocker(spec, now) { return fail(Errc::Busy, reason); }
        self.require_run_grant(agent, now)?;
        Ok(profile)
    }

    async fn runner_record(&self, agent: NodeId, request: AgentRequest) -> Result<()> {
        if matches!(self.agent_call(agent, request).await?, AgentReply::Recorded) { Ok(()) }
        else { fail(Errc::Protocol, "expected a recorded runner operation") }
    }
}

fn limits_of(profile: &RunnerProfile) -> (u32, u64, u64) { (profile.slots, profile.memory_bytes, profile.disk_bytes) }

enum FencePhase { Starting, Running, Saved }

struct AttemptFence<'a> {
    node: &'a Node,
    run: &'a HistoryRun,
    attempt: &'a str,
    phase: FencePhase,
}

impl AttemptFence<'_> {
    fn finish(&mut self, exit: RunnerExit, adapter: &str) -> Result<()> {
        let (pin, completed, reason) = match exit {
            RunnerExit::Stopped { checkpoint, reason } => (checkpoint, false, reason),
            RunnerExit::Completed { checkpoint } => (checkpoint, true, String::new()),
        };
        let end = EndAttempt { run_id: self.run.run_id.clone(), attempt_id: self.attempt.into(), checkpoint: pin.to_vec(), reason, completed, uncertain: false };
        end.validate()?;
        let _state = self.node.0.runners.state.locked();
        let verified = self.node.restore_history(self.run, pin)?;
        if verified.attempt_id != self.attempt || verified.adapter_version != adapter {
            return fail(Errc::Conflict, "terminal checkpoint does not match the running attempt and adapter");
        }
        if completed && !verified.entries.iter().any(|entry| entry.kind == EntryKind::Result) {
            return fail(Errc::Conflict, "completed runner work must save a result");
        }
        self.node.0.agent.finish_local(self.run, self.attempt, pin, completed, &end.reason)?;
        self.phase = FencePhase::Saved;
        Ok(())
    }

    fn interrupt(&mut self, reason: &str) -> Result<()> {
        let _state = self.node.0.runners.state.locked();
        self.node.0.agent.interrupt_local(self.run, self.attempt, reason)?;
        self.phase = FencePhase::Saved;
        Ok(())
    }
}

impl Drop for AttemptFence<'_> {
    fn drop(&mut self) {
        let result = match self.phase {
            // No callback was invoked; a fresh retry may use the authority's idempotent Begin.
            FencePhase::Starting => self.node.0.agent.abandon_local_start(self.run, self.attempt),
            FencePhase::Running => self.interrupt("Runner work was interrupted before a verified terminal outcome"),
            FencePhase::Saved => return,
        };
        if let Err(error) = result {
            tracing::error!(run_id = %self.run.run_id, attempt = %self.attempt, %error, "could not save dropped runner fence");
        }
    }
}
