use super::*;
use omgui_p2p::{AgentReply as R, AgentRequest as Q, AgentSubmission, Checkpoint, DeliveryBody as D, EntryKind as K, HistoryEntry, HistoryRun};

fn entry(kind: K, name: &str, bytes: &[u8]) -> HistoryEntry { HistoryEntry { kind, name: name.into(), data: bytes.into() } }

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_history_restores_an_exact_checkpoint_without_the_original_runner() {
    let (agent, runner) = pair("agent", "runner").await;
    let (storage, client) = tokio::join!(peer("replica"), peer("recovering client"));
    let (host, replica, reader) = (&agent.node, &storage.node, &client.node);
    for p in [replica, reader] { meet(host, p).await; }
    meet(replica, reader).await;
    for a in [Action::Read, Action::Submit] { grant(host, reader, Resource::PersonalAgent, a).await; }
    let run_grant = grant(host, &runner.node, Resource::PersonalAgent, Action::Run).await;
    grant(host, replica, Resource::PersonalAgent, Action::Run).await;
    let R::Receipt(receipt) = reader.agent_call(host.key(), AgentSubmission::new("index the attachment").into()).await.unwrap() else { panic!("missing receipt") };
    let run = HistoryRun { agent: host.key(), run_id: receipt.run_id };
    let origin = runner.node.key();
    let attempt = host.assign_agent_run(&run.run_id, origin).unwrap();
    let first = Checkpoint {
        attempt_id: attempt.clone(), adapter_version: "index/2.3".into(), next_step: "collect".into(),
        completed_actions: vec!["extract".into()], pending_decisions: vec!["publish".into()],
        entries: vec![entry(K::Message, "m1", b"index the attachment"), entry(K::Decision, "d1", b"extract approved"),
            entry(K::Message, "m2", b"indexing"), entry(K::Memory, "facts", b"two documents"), entry(K::Input, "input.txt", b"the source"),
            HistoryEntry { kind: K::File, name: "intermediate/index.bin".into(), data: vec![0x9b; 512 * 1024 + 23] }],
    };
    assert_eq!(runner.node.commit_history(&run, None, &first).unwrap_err().code, Errc::PermissionDenied, "knowing an attempt ID is not an assignment");
    assert!(matches!(runner.node.agent_call(host.key(), Q::Poll { after: 0 }).await.unwrap(), R::Delivery(d) if d.attempt_id == attempt && matches!(d.body, Some(D::Assignment(_)))));
    // The endpoint is completely offline at the commit boundary.
    let Peer { node, identity, _dir: dir, library, grants } = runner;
    node.stop().await;
    let base = node.commit_history(&run, None, &first).unwrap();
    let config = node.config().clone();
    drop((node, library, grants));
    let restarted = open_peer(dir, config, identity).await;
    let source = &restarted.node;
    assert_eq!(source.key(), origin);
    assert_eq!(source.history_tip(&run).unwrap(), Some(base));
    assert_eq!(source.restore_history(&run, base).unwrap(), first);
    meet(host, source).await;
    meet(source, replica).await;
    grant(source, replica, Resource::PersonalAgent, Action::Read).await;
    assert_eq!(replica.replicate_history(origin, &run, None).await.unwrap_err().code, Errc::PermissionDenied, "agent-bus access does not grant file access");
    let read_grant = grant(source, replica, run.resource(), Action::Read).await;
    let before = replica.history_replicas(&run, base, &[origin, origin]).await;
    assert_eq!(before.complete, [origin]);
    assert_eq!(before.incomplete, [replica.key()]);
    let initial = replica.replicate_history(origin, &run, None).await.unwrap();
    assert_eq!((initial.commit, initial.fetched_commits, initial.fetched_chunks), (base, 1, 7));

    let mut next = first.clone();
    next.next_step = "await publication".into();
    next.entries[3] = entry(K::Memory, "facts", b"two documents indexed");
    next.entries.push(entry(K::Result, "summary.txt", b"complete result"));
    let pin = source.commit_history(&run, Some(base), &next).unwrap();
    assert_ne!(pin, base);
    assert_eq!(source.commit_history(&run, Some(base), &first).unwrap_err().code, Errc::Conflict);
    assert_eq!(source.history_tip(&run).unwrap(), Some(pin));
    source.publish_checkpoint(&run, pin).await.unwrap();
    source.publish_checkpoint(&run, pin).await.unwrap(); // Same hash, one catch-up event.
    let read = |after| Q::Read { run_id: run.run_id.clone(), after };
    let R::Delivery(d) = reader.agent_call(host.key(), read(0)).await.unwrap() else { panic!("missing checkpoint update") };
    let Some(D::Report(event)) = d.body else { panic!("checkpoint is not a report") };
    assert_eq!(event.checkpoint.unwrap().location().unwrap(), (origin, pin));
    assert_eq!(reader.agent_call(host.key(), read(d.cursor)).await.unwrap(), R::Empty);
    assert_eq!(replica.agent_call(host.key(), Q::Checkpoint { run_id: run.run_id.clone(), attempt_id: attempt, commit: pin }).await.unwrap_err().code, Errc::PermissionDenied);

    let delta = replica.replicate_history(origin, &run, Some(pin)).await.unwrap();
    assert_eq!((delta.commit, delta.fetched_commits, delta.fetched_chunks), (pin, 1, 2));
    for h in [pin, base] {
        let cached = replica.replicate_history(origin, &run, Some(h)).await.unwrap();
        assert_eq!((cached.commit, cached.fetched_commits, cached.fetched_chunks), (h, 0, 0));
    }
    assert_eq!(replica.history_tip(&run).unwrap(), Some(pin), "checking out a parent must not rewind the branch");
    let wrong_run = HistoryRun { agent: run.agent, run_id: "other-run".into() };
    assert_eq!(replica.replicate_history(origin, &wrong_run, Some(pin)).await.unwrap_err().code, Errc::PermissionDenied);
    let both = replica.history_replicas(&run, pin, &[origin, replica.key(), origin]).await;
    assert_eq!(both.complete.len(), 2);
    assert!(both.complete.contains(&origin) && both.complete.contains(&replica.key()));
    source.revoke_grant(&read_grant).await.unwrap();
    assert_eq!(replica.replicate_history(origin, &run, Some(pin)).await.unwrap_err().code, Errc::PermissionDenied, "a cached pin must not bypass revocation");
    let revoked = replica.history_replicas(&run, pin, &[origin]).await;
    assert_eq!(revoked.complete, [replica.key()]);
    assert!(matches!(revoked.unconfirmed.as_slice(), [(p,e)] if *p == origin && e.code == Errc::PermissionDenied));
    host.revoke_grant(&run_grant).await.unwrap();
    assert_eq!(source.commit_history(&run, Some(pin), &next).unwrap_err().code, Errc::PermissionDenied, "a prior assignment is not a live enrollment");
    assert_eq!(source.restore_history(&run, pin).unwrap(), next);
    source.stop().await;

    grant(replica, reader, run.resource(), Action::Read).await;
    assert_eq!(reader.replicate_history(replica.key(), &run, Some(pin)).await.unwrap().commit, pin);
    assert_eq!(reader.restore_history(&run, base).unwrap(), first);
    assert_eq!(reader.restore_history(&run, pin).unwrap(), next);
    assert_eq!(replica.agent_call(host.key(), Q::Poll { after: 0 }).await.unwrap(), R::Empty);
    for copy in [replica, reader] {
        assert_eq!(copy.commit_history(&run, Some(pin), &next).unwrap_err().code, Errc::PermissionDenied);
        assert_eq!(copy.publish_checkpoint(&run, pin).await.unwrap_err().code, Errc::PermissionDenied);
    }
    tokio::join!(host.stop(), replica.stop(), reader.stop());
}
