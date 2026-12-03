use super::*;
use omgui_p2p::{AgentReply as Reply, AgentRequest as Req, AgentSubmission, Checkpoint, DeliveryBody, EntryKind, HistoryEntry, HistoryRun, InputPin, RunPhase, RunnerExit, RunnerProfile, TaskSpec};

async fn submit(client: &Node, agent: &Node, text: &str) -> HistoryRun {
    let Reply::Receipt(receipt) = client.agent_call(agent.key(), AgentSubmission::new(text).into()).await.unwrap() else { panic!("no receipt") };
    HistoryRun { agent: agent.key(), run_id: receipt.run_id }
}

async fn poll(runner: &Node, run: &HistoryRun, after: u64) -> (u64, String) {
    let Reply::Delivery(d) = runner.agent_call(run.agent, Req::Poll { after }).await.unwrap() else { panic!("missing current assignment") };
    assert_eq!(d.run_id, run.run_id);
    assert!(matches!(d.body, Some(DeliveryBody::Managed(_))));
    (d.cursor, d.attempt_id)
}

fn output(attempt: &str, bytes: Vec<u8>) -> Checkpoint {
    Checkpoint { attempt_id: attempt.into(), adapter_version: "extract/1".into(), next_step: "done".into(), completed_actions: vec!["extract".into()], pending_decisions: Vec::new(),
        entries: vec![HistoryEntry { kind: EntryKind::Result, name: "out.bin".into(), data: bytes }] }
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_runner_prefers_local_bytes_and_fetches_only_authorized_pins_before_start() {
    let (a, b) = pair("source runner", "other runner").await;
    let (agent, client) = pair("agent", "client").await;
    let (a, b, host, client) = (&a.node, &b.node, &agent.node, &client.node);
    for r in [a,b] { meet(host, r).await; grant(host, r, Resource::PersonalAgent, Action::Run).await; }
    grant(host, client, Resource::PersonalAgent, Action::Submit).await;
    let spec = TaskSpec { adapter: "extract/1".into(), model: "local".into(), effects: vec!["index/initial".into()], ..Default::default() };
    let profile = RunnerProfile { adapters: vec![spec.adapter.clone()], models: vec![spec.model.clone()], awake_until_ms: now_ms() + 60_000, slots: 2, memory_bytes: 1 << 20, disk_bytes: 1 << 24, ..Default::default() };
    a.configure_runner(host.key(), Some(profile.clone())).unwrap();
    let input = submit(client, host, "make fixture input").await;
    let state = host.schedule_run(&input.run_id, spec.clone()).await.unwrap();
    assert_eq!(state.runner.as_slice(), a.key().as_bytes());
    let (_, first) = poll(a, &input, 0).await;
    assert!(a.run_assigned(&input, &first, |work| async move {
        let pin = a.commit_history(&work.run, None, &output(&work.attempt_id, vec![0x65; 512 * 1024 + 7]))?;
        Ok(RunnerExit::Completed { checkpoint: pin })
    }).await.unwrap());
    a.sync_runner_attempt(&input, &first).await.unwrap();
    let pin = a.history_tip(&input).unwrap().unwrap();
    let b_profile = RunnerProfile { awake_until_ms: profile.awake_until_ms + 60_000, slots: 5, ..profile };
    b.configure_runner(host.key(), Some(b_profile)).unwrap();
    let mut dependent = TaskSpec { inputs: vec![InputPin { run_id: input.run_id.clone(), commit: pin.to_vec(), source: a.key().as_bytes().to_vec() }], ..spec };
    let permit = grant(a, b, input.resource(), Action::Read).await;
    dependent.effects = vec!["index/one".into()];
    let one = submit(client, host, "prefer cached input").await;
    assert_eq!(host.schedule_run(&one.run_id, dependent.clone()).await.unwrap().runner.as_slice(), a.key().as_bytes(), "zero bytes beats longer awake time and more slots");
    assert!(b.history_tip(&input).unwrap().is_none(), "pricing a bid cannot create or promote a copy");
    a.revoke_grant(&permit).await.unwrap();
    a.configure_runner(host.key(), None).unwrap(); // Storage remains available, runner opts out.
    dependent.effects = vec!["index/two".into()];
    let two = submit(client, host, "use authorized source").await;
    let waiting = host.schedule_run(&two.run_id, dependent.clone()).await.unwrap();
    assert_eq!(waiting.phase(), RunPhase::Waiting);
    assert!(waiting.runner.is_empty());
    grant(a, b, input.resource(), Action::Read).await;
    assert_eq!(host.schedule_run(&two.run_id, dependent.clone()).await.unwrap().runner.as_slice(), b.key().as_bytes());
    assert!(b.history_tip(&input).unwrap().is_none());
    let (cursor, attempt) = poll(b, &two, 0).await;
    let input = &input;
    assert!(b.run_assigned(&two, &attempt, |work| async move {
        let snapshot = b.restore_history(input, pin)?;
        assert_eq!(snapshot.entries[0].data, vec![0x65; 512 * 1024 + 7]);
        let saved = b.commit_history(&work.run, None, &output(&work.attempt_id, b"read verified input".to_vec()))?;
        Ok(RunnerExit::Completed { checkpoint: saved })
    }).await.unwrap());

    let changed = rusqlite::Connection::open(b.config().data_dir.join("history.sqlite")).unwrap().execute(
        "UPDATE history_parts SET publication = zeroblob(32) WHERE kind = 0 AND run_id = ?1 AND hash = ?2",
        rusqlite::params![&input.run_id, &pin[..]],
    ).unwrap();
    assert_eq!(changed, 1);
    assert_eq!(b.restore_history(input, pin).unwrap_err().code, Errc::Corrupt);
    dependent.effects = vec!["index/repair".into()];
    let three = submit(client, host, "repair an authorized pinned input").await;
    assert_eq!(host.schedule_run(&three.run_id, dependent).await.unwrap().runner.as_slice(), b.key().as_bytes());
    assert_eq!(b.restore_history(input, pin).unwrap_err().code, Errc::Corrupt, "placement pricing must not modify a corrupt cache");
    let (_, attempt) = poll(b, &three, cursor).await;
    assert!(b.run_assigned(&three, &attempt, |work| async move {
        assert_eq!(b.restore_history(input, pin)?.entries[0].data, vec![0x65; 512 * 1024 + 7]);
        let saved = b.commit_history(&work.run, None, &output(&work.attempt_id, b"read the repaired input".to_vec()))?;
        Ok(RunnerExit::Completed { checkpoint: saved })
    }).await.unwrap());
    tokio::join!(host.stop(), client.stop(), a.stop(), b.stop());
}
