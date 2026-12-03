use super::*;
use omgui_p2p::{AgentReply as Reply, AgentRequest as Req, AgentSubmission, DeliveryBody, HistoryRun, RunAttempt, RunPhase, RunState, RunnerOp, RunnerProfile, TaskSpec};
use omgui_util::error::Error;
use std::path::Path;

async fn retry_busy<T, Fut: Future<Output = Result<T>>>(mut run: impl FnMut() -> Fut) -> Result<T> {
    tokio::time::timeout(Duration::from_secs(2), async {
        loop {
            match run().await {
                Err(error) if error.code == Errc::Busy => tokio::time::sleep(Duration::from_millis(10)).await,
                result => return result,
            }
        }
    }).await.expect("timed out while the source verifier was occupied")
}

async fn plan(host: &Node, run: &HistoryRun, spec: &TaskSpec) -> RunState {
    retry_busy(|| async {
        let state = host.schedule_run(&run.run_id, spec.clone()).await?;
        if state.reason.contains("already verifying") { return Err(Error::new(Errc::Busy, state.reason)); }
        Ok(state)
    }).await.unwrap()
}

async fn poll(owner: &Node, host: &Node) -> Reply {
    retry_busy(|| owner.agent_call(host.key(), Req::Poll { after: 0 })).await.unwrap()
}

async fn source_request(owner: &Node, host: &Node, path: &Path) -> (HistoryRun, String) {
    let request = AgentSubmission::new("summarize the selected local version");
    let id = request.submission_id.clone();
    retry_busy(|| owner.queue_source_submission(host.key(), request.clone(), path.to_path_buf())).await.unwrap();
    let receipt = owner.deliver_client_submission(host.key(), &id).await.unwrap();
    (HistoryRun { agent: host.key(), run_id: receipt.run_id }, id)
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_recovery_source_decline_releases_only_the_exact_unstarted_assignment() {
    let (authority, file_owner) = pair("agent", "source owner").await;
    let (host, owner) = (&authority.node, &file_owner.node);
    for action in [Action::Submit, Action::Read, Action::Run] {
        grant(host, owner, Resource::PersonalAgent, action).await;
    }
    let spec = TaskSpec { adapter: "local-summary".into(), model: "fixed".into(), ..Default::default() };
    owner.configure_runner(host.key(), Some(RunnerProfile {
        adapters: vec![spec.adapter.clone()], models: vec![spec.model.clone()], slots: 1,
        awake_until_ms: now_ms() + 60_000, ..Default::default()
    })).unwrap();
    let path = file_owner._dir.path().canonicalize().unwrap().join("selected.txt");
    std::fs::write(&path, b"old file\n").unwrap();
    let (old, _) = source_request(owner, host, &path).await;
    let first = plan(host, &old, &spec).await;
    assert_eq!(first.phase(), RunPhase::Assigned, "{first:?}");
    let Reply::Delivery(delivery) = poll(owner, host).await else { panic!("no owner assignment") };
    assert_eq!(delivery.attempt_id, first.attempt_id);

    std::fs::rename(&path, path.with_extension("old")).unwrap();
    std::fs::write(&path, b"new file\n").unwrap();
    let stale = retry_busy(|| owner.run_assigned(&old, &first.attempt_id, |_| async { panic!("old source callback must not run") })).await.unwrap_err();
    assert_eq!(stale.code, Errc::Conflict);
    let waiting = owner.agent_run_state(host.key(), &old.run_id).await.unwrap();
    assert_eq!(waiting.phase(), RunPhase::Waiting, "{waiting:?}");
    assert!(waiting.attempt_id.is_empty() && waiting.reason.contains("source file changed"), "{waiting:?}");

    let late = Req::Runner(RunnerOp::Begin(RunAttempt { run_id: old.run_id, attempt_id: first.attempt_id }));
    assert_eq!(owner.agent_call(host.key(), late).await.unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(poll(owner, host).await, Reply::Empty);

    let (fresh, fresh_id) = source_request(owner, host, &path).await;
    let next = plan(host, &fresh, &spec).await;
    assert_eq!(next.phase(), RunPhase::Assigned, "the old unstarted exclusive work must not fence the new pin: {next:?}");
    let Reply::Delivery(delivery) = poll(owner, host).await else { panic!("no fresh owner assignment") };
    assert_eq!(delivery.run_id, fresh.run_id);
    let Some(DeliveryBody::Managed(work)) = delivery.body else { panic!("unexpected owner delivery") };
    let pin = work.spec.unwrap().inputs.remove(0);

    let begin = Req::Runner(RunnerOp::Begin(RunAttempt { run_id: fresh.run_id.clone(), attempt_id: next.attempt_id.clone() }));
    assert_eq!(owner.agent_call(host.key(), begin).await.unwrap(), Reply::Recorded);
    owner.revoke_source(host.key(), &fresh_id).unwrap();
    let mut op = RunnerOp::DeclineSource(Default::default());
    let RunnerOp::DeclineSource(decline) = &mut op else { unreachable!() };
    decline.run_id = fresh.run_id.clone();
    decline.attempt_id = next.attempt_id.clone();
    decline.pin = Some(pin);
    decline.reason = "source authorization was revoked".into();
    assert_eq!(owner.agent_call(host.key(), Req::Runner(op)).await.unwrap_err().code, Errc::PermissionDenied);
    let still_running = owner.agent_run_state(host.key(), &fresh.run_id).await.unwrap();
    assert_eq!((still_running.phase(), still_running.attempt_id), (RunPhase::Running, next.attempt_id));
}
