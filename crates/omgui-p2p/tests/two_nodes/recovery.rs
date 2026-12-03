use super::*;
use omgui_p2p::{AgentReply as Reply, AgentRequest as Req, AgentSubmission, Checkpoint, DeliveryBody, Endpoint, EntryKind, FileTreeView, HistoryEntry, HistoryHash, HistoryRun, NodeId, RunPhase, RunState, RunnerExit, RunnerProfile, TaskSpec};
use ring::digest::{Context, SHA256, digest};
use rusqlite::{Connection, params};
use std::fs;

async fn reopen(peer: Peer, offline: impl FnOnce(&NodeConfig)) -> Peer {
    let Peer { node, library, grants, identity, _dir: dir } = peer;
    assert!(matches!(node.status().endpoint, Endpoint::Stopped));
    let config = node.config().clone();
    drop((node, library, grants));
    offline(&config);
    open_peer(dir, config, identity).await
}

fn sha256(bytes: &[u8]) -> HistoryHash { digest(&SHA256, bytes).as_ref().try_into().unwrap() }

async fn submit(client: &Node, host: &Node, text: &str) -> HistoryRun {
    let Reply::Receipt(receipt) = client.agent_call(host.key(), AgentSubmission::new(text).into()).await.unwrap() else { panic!("missing receipt") };
    HistoryRun { agent: host.key(), run_id: receipt.run_id }
}

fn output(attempt: &str, bytes: Vec<u8>) -> Checkpoint {
    Checkpoint {
        attempt_id: attempt.into(), adapter_version: "inspect/1".into(), next_step: "done".into(),
        completed_actions: vec!["inspect".into()], pending_decisions: vec![],
        entries: vec![HistoryEntry { kind: EntryKind::Result, name: "summary.txt".into(), data: bytes }],
    }
}

fn runner_profile() -> RunnerProfile {
    RunnerProfile {
        adapters: vec!["inspect/1".into()], models: vec!["local".into()], slots: 2,
        memory_bytes: 1 << 20, disk_bytes: 1 << 20, awake_until_ms: now_ms() + 120_000,
        ..Default::default()
    }
}

fn spec() -> TaskSpec { TaskSpec { adapter: "inspect/1".into(), model: "local".into(), ..Default::default() } }

fn expect_waiting(state: &RunState, reason: &str) {
    assert_eq!(state.phase(), RunPhase::Waiting, "{state:?}");
    assert!(state.runner.is_empty() && state.attempt_id.is_empty(), "{state:?}");
    assert!(state.reason.contains(reason), "expected {reason:?} in {:?}", state.reason);
}

fn source_scope(run: &HistoryRun, owner: NodeId, id: &str) -> HistoryRun {
    HistoryRun { agent: run.agent, run_id: format!("source-v1-{}-{id}", omgui_trust::PublicKey::from(owner)) }
}

fn assert_not_staged(node: &Node, owner: NodeId, id: &str) {
    let suffix = format!("%{}-{id}", omgui_trust::PublicKey::from(owner));
    let db = Connection::open(node.config().data_dir.join("history.sqlite")).unwrap();
    let parts: i64 = db.query_row("SELECT count(*) FROM history_parts WHERE run_id LIKE ?1", [suffix], |r| r.get(0)).unwrap();
    assert_eq!(parts, 0, "no source or portable-upload parts for {id} on {}", node.key());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_recovery_source_stays_local_and_work_waits_for_the_exact_owner_revision() {
    let (agent, owner_peer) = pair("source agent", "owner runner").await;
    let other_peer = peer("other enrolled runner").await;
    let (host, other) = (&agent.node, &other_peer.node);
    meet(host, other).await;
    for r in [&owner_peer.node, other] {
        grant(host, r, Resource::PersonalAgent, Action::Run).await;
    }
    grant(host, &owner_peer.node, Resource::PersonalAgent, Action::Submit).await;
    grant(host, other, Resource::PersonalAgent, Action::Read).await;
    other.configure_runner(host.key(), Some(runner_profile())).unwrap();
    let path = owner_peer._dir.path().join("private-source-file.txt");
    let original = b"restricted original contents\n";
    let updated = b"restricted replacement contents\nsecond line\nlast line without LF";
    fs::write(&path, original).unwrap();
    let request = AgentSubmission::new("Produce only a size, line count and digest");
    let owner_key = owner_peer.node.key();
    owner_peer.node.queue_source_submission(host.key(), request.clone(), path.clone()).await.unwrap();
    owner_peer.node.stop().await;
    let owner_peer = reopen(owner_peer, |_| {}).await;
    let owner = &owner_peer.node;
    meet(host, owner).await;
    let saved = owner.client_submissions(host.key()).unwrap().pop().unwrap();
    assert_eq!(saved.submission_id, request.submission_id);
    assert_eq!(saved.text, request.text);
    assert!(saved.run_id.is_none());
    assert!(saved.source_only);
    let receipt = owner.deliver_client_submission(host.key(), &request.submission_id).await.unwrap();
    assert_eq!(receipt.submission_id, request.submission_id);
    let run = HistoryRun { agent: host.key(), run_id: receipt.run_id.clone() };
    let source = source_scope(&run, owner_key, &request.submission_id);
    let replay = Req::SubmitSource { submission_id: request.submission_id.clone(), text: request.text.clone(), version: sha256(original) };
    assert_eq!(owner.agent_call(host.key(), replay.clone()).await.unwrap(), Reply::Receipt(receipt.clone()));
    assert!(host.assign_agent_run(&run.run_id, other.key()).is_err(), "manual assignment cannot bypass the source-owner fence");

    meet(owner, other).await;
    grant(owner, other, source.resource(), Action::Read).await;
    assert_eq!(other.replicate_history(owner_key, &source, Some(sha256(original))).await.unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(other.repair_history(&source, sha256(original), &[owner_key]).await.unwrap_err().code, Errc::PermissionDenied);
    for node in [host, owner, other] { assert_not_staged(node, owner_key, &request.submission_id); }

    owner.configure_runner(host.key(), Some(runner_profile())).unwrap();
    owner.stop().await;
    expect_waiting(&host.schedule_run(&run.run_id, spec()).await.unwrap(), "source owner is offline");
    assert_eq!(other.agent_call(host.key(), Req::Poll { after: 0 }).await.unwrap(), Reply::Empty);

    // The authority's manual plan and the owner's authorization must survive independent restarts.
    let host_key = host.key();
    host.stop().await;
    let agent = reopen(agent, |_| {}).await;
    let host = &agent.node;
    assert_eq!(host.key(), host_key);
    meet(host, other).await;
    let owner_peer = reopen(owner_peer, |_| fs::write(&path, updated).unwrap()).await;
    let owner = &owner_peer.node;
    assert_eq!(owner.key(), owner_key);
    meet(host, owner).await;
    meet(owner, other).await;
    owner.configure_runner(host.key(), Some(runner_profile())).unwrap();
    assert_eq!(owner.agent_call(host.key(), replay).await.unwrap(), Reply::Receipt(receipt));
    expect_waiting(&host.schedule_run(&run.run_id, spec()).await.unwrap(), "source file changed");
    assert_eq!(owner.agent_call(host.key(), Req::Poll { after: 0 }).await.unwrap(), Reply::Empty);
    let changed = Req::SubmitSource { submission_id: request.submission_id.clone(), text: request.text.clone(), version: sha256(updated) };
    assert_eq!(owner.agent_call(host.key(), changed).await.unwrap_err().code, Errc::Conflict);
    owner.revoke_source(host.key(), &request.submission_id).unwrap();
    expect_waiting(&host.schedule_run(&run.run_id, spec()).await.unwrap(), "source authorization was revoked");

    // A fresh ID is an explicit new pin. Exercise the default path without manually supplying a spec.
    host.set_default_runner_spec(Some(&spec())).unwrap();
    let new = AgentSubmission::new(&request.text);
    owner.queue_source_submission(host.key(), new.clone(), path.clone()).await.unwrap();
    let received = owner.deliver_client_submission(host.key(), &new.submission_id).await.unwrap();
    let fresh = HistoryRun { agent: host.key(), run_id: received.run_id };
    assert_ne!(fresh, run);
    let assigned = tokio::time::timeout(Duration::from_secs(5), async {
        loop {
            let state = other.agent_run_state(host.key(), &fresh.run_id).await.unwrap();
            if state.phase() == RunPhase::Assigned { break state; }
            tokio::time::sleep(Duration::from_millis(25)).await;
        }
    }).await.expect("timed out waiting for the default plan to reach the owner");
    assert_eq!(assigned.runner.as_slice(), owner_key.as_bytes());
    assert_eq!(other.agent_call(host.key(), Req::Poll { after: 0 }).await.unwrap(), Reply::Empty);
    let Reply::Delivery(delivery) = owner.agent_call(host.key(), Req::Poll { after: 0 }).await.unwrap() else { panic!("owner did not get the fresh assignment") };
    assert_eq!((delivery.run_id, &delivery.attempt_id), (fresh.run_id.clone(), &assigned.attempt_id));
    let Some(DeliveryBody::Managed(assignment)) = delivery.body else { panic!("expected a managed assignment") };
    let pin = assignment.spec.unwrap().inputs.remove(0);
    let new_source = source_scope(&fresh, owner_key, &new.submission_id);
    assert_eq!(pin.run_id, new_source.run_id);
    assert_eq!(pin.source.as_slice(), owner_key.as_bytes());
    assert_eq!(pin.commit, sha256(updated));
    assert!(other.inspect_assigned_source(&fresh, &assigned.attempt_id, &pin).is_err());

    let expected = format!("{} bytes, 2 lines, {:02x?}", updated.len(), sha256(updated)).into_bytes();
    let expected_result = output(&assigned.attempt_id, expected);
    let result = &expected_result;
    let file = &path;
    assert!(owner.run_assigned(&fresh, &assigned.attempt_id, |work| async move {
        let [pin] = work.spec.inputs.as_slice() else { panic!("expected one source pin") };
        let summary = owner.inspect_assigned_source(&work.run, &work.attempt_id, pin)?;
        assert_eq!((summary.bytes, summary.lines, summary.sha256), (updated.len() as u64, 2, sha256(updated)));
        // A successful probe, Poll, and first use are not permission to use a later replacement.
        fs::write(file, original)?;
        assert_eq!(owner.inspect_assigned_source(&work.run, &work.attempt_id, pin).unwrap_err().code, Errc::Conflict);
        let derived = format!("{} bytes, {} lines, {:02x?}", summary.bytes, summary.lines, summary.sha256).into_bytes();
        let checkpoint = output(&work.attempt_id, derived);
        assert_eq!(&checkpoint, result);
        let checkpoint = owner.commit_history(&work.run, None, &checkpoint)?;
        Ok(RunnerExit::Completed { checkpoint })
    }).await.unwrap());
    owner.sync_runner_attempt(&fresh, &assigned.attempt_id).await.unwrap();
    let completed = other.agent_run_state(host.key(), &fresh.run_id).await.unwrap();
    assert_eq!(completed.phase(), RunPhase::Completed);
    let result_pin: HistoryHash = completed.checkpoint.try_into().unwrap();
    grant(owner, other, fresh.resource(), Action::Read).await;
    other.replicate_history(owner_key, &fresh, Some(result_pin)).await.unwrap();
    assert_eq!(other.restore_history(&fresh, result_pin).unwrap(), expected_result, "only derived metadata is portable");
    grant(owner, other, new_source.resource(), Action::Read).await;
    assert_eq!(other.replicate_history(owner_key, &new_source, Some(sha256(updated))).await.unwrap_err().code, Errc::PermissionDenied);
    for node in [host, owner, other] { assert_not_staged(node, owner_key, &new.submission_id); }
    expect_waiting(&other.agent_run_state(host.key(), &run.run_id).await.unwrap(), "source authorization was revoked");
    tokio::join!(host.stop(), owner.stop(), other.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_recovery_native_source_action_runs_only_the_local_approved_summary() {
    use std::fmt::Write as _;

    let (agent, owner_peer) = pair("operator authority", "source operator").await;
    let other_peer = peer("non-owner operator").await;
    let (host, owner, other) = (&agent.node, &owner_peer.node, &other_peer.node);
    meet(host, other).await;
    grant(host, owner, Resource::PersonalAgent, Action::Submit).await;
    grant(host, owner, Resource::PersonalAgent, Action::Read).await;
    grant(host, other, Resource::PersonalAgent, Action::Run).await;
    let private = b"first restricted line\nanother restricted line\nunterminated";
    let path = owner_peer._dir.path().join("private-operator-input.txt");
    fs::write(&path, private).unwrap();
    let request = AgentSubmission::new("Summarize the source metadata");
    owner.queue_source_submission(host.key(), request.clone(), path).await.unwrap();
    let receipt = owner.deliver_client_submission(host.key(), &request.submission_id).await.unwrap();
    let run = HistoryRun { agent: host.key(), run_id: receipt.run_id };

    assert!(other.run_source_summary(host.key(), &request.submission_id).await.is_err(), "Run is not a source owner's authorization");
    assert_eq!(owner.run_source_summary(host.key(), &request.submission_id).await.unwrap_err().code, Errc::PermissionDenied);
    let waiting = owner.agent_run_state(host.key(), &run.run_id).await.unwrap();
    assert_eq!(waiting.phase(), RunPhase::Waiting);
    assert!(waiting.attempt_id.is_empty(), "a denied operator action must not begin an attempt");

    grant(host, owner, Resource::PersonalAgent, Action::Run).await;
    let plain = AgentSubmission::new("unrelated text");
    let plain_id = plain.submission_id.clone();
    owner.queue_client_submission(host.key(), plain, vec![]).await.unwrap();
    let plain = owner.deliver_client_submission(host.key(), &plain_id).await.unwrap();
    let portable = AgentSubmission::new("ordinary portable attachment");
    let portable_id = portable.submission_id.clone();
    let path = owner_peer._dir.path().join("portable.txt");
    fs::write(&path, b"shareable attachment fixture").unwrap();
    owner.queue_client_submission(host.key(), portable, vec![path]).await.unwrap();
    let portable = owner.deliver_client_submission(host.key(), &portable_id).await.unwrap();
    for receipt in [plain, portable] {
        assert!(owner.run_source_summary(host.key(), &receipt.submission_id).await.is_err());
        let waiting = owner.agent_run_state(host.key(), &receipt.run_id).await.unwrap();
        assert_eq!(waiting.phase(), RunPhase::Waiting);
        assert!(waiting.attempt_id.is_empty());
    }

    // The native operator API opts in this owner for the bounded adapter, plans the exact
    // accepted submission at its remote authority, and runs it. No test callback or default plan.
    owner.run_source_summary(host.key(), &request.submission_id).await.unwrap();
    let completed = owner.agent_run_state(host.key(), &run.run_id).await.unwrap();
    assert_eq!(completed.phase(), RunPhase::Completed);
    assert_eq!(completed.runner.as_slice(), owner.key().as_bytes());
    owner.run_source_summary(host.key(), &request.submission_id).await.unwrap();
    assert_eq!(owner.agent_run_state(host.key(), &run.run_id).await.unwrap(), completed, "repeating the operator action cannot start a second attempt");

    let results = owner.client_results(host.key(), &completed).await.unwrap();
    let [summary] = results.as_slice() else { panic!("expected only the derived source summary") };
    assert_eq!(summary.name, "source-summary.txt");
    let export = owner_peer._dir.path().join("exported-summary.txt");
    assert_eq!(owner.save_client_result(host.key(), &completed, &summary.name, export.clone()).await.unwrap(), export);
    let report = fs::read_to_string(&export).unwrap();
    assert_eq!(summary.size, report.len() as u64);
    let mut hex = String::with_capacity(64);
    for byte in sha256(private) { write!(hex, "{byte:02x}").unwrap(); }
    assert_eq!(report, format!("bytes: {}\nlines: 2\nsha256: {hex}\n", private.len()), "the result contains only the derived metadata");
    assert_not_staged(host, owner.key(), &request.submission_id);
    tokio::join!(host.stop(), owner.stop(), other.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_recovery_repairs_exact_corrupt_ciphertext_without_rewinding_the_head() {
    let (agent, source_peer) = pair("repair agent", "original producer").await;
    let (damaged_peer, backup_peer) = tokio::join!(peer("damaged replica"), peer("independent replica"));
    let (host, source, damaged, backup) = (&agent.node, &source_peer.node, &damaged_peer.node, &backup_peer.node);
    meet(source, damaged).await;
    meet(source, backup).await;
    meet(backup, damaged).await;
    grant(host, source, Resource::PersonalAgent, Action::Run).await;
    grant(host, source, Resource::PersonalAgent, Action::Submit).await;
    let run = submit(source, host, "produce two checkpoint revisions").await;
    let attempt = host.assign_agent_run(&run.run_id, source.key()).unwrap();
    assert!(matches!(source.agent_call(host.key(), Req::Poll { after: 0 }).await.unwrap(), Reply::Delivery(d) if d.attempt_id == attempt));
    let original = output(&attempt, b"the exact bytes to recover".to_vec());
    let latest = output(&attempt, b"a later revision already on the replica".to_vec());
    let old = source.commit_history(&run, None, &original).unwrap();
    let head = source.commit_history(&run, Some(old), &latest).unwrap();
    let source_read = grant(source, damaged, run.resource(), Action::Read).await;
    grant(source, backup, run.resource(), Action::Read).await;
    for replica in [damaged, backup] {
        replica.replicate_history(source.key(), &run, Some(head)).await.unwrap();
        assert_eq!(replica.restore_history(&run, old).unwrap(), original);
    }
    source.revoke_grant(&source_read).await.unwrap();
    grant(backup, damaged, HistoryRun { agent: host.key(), run_id: "unrelated-run".into() }.resource(), Action::Read).await;

    let damaged_key = damaged.key();
    let mut digest = Context::new(&SHA256);
    digest.update(b"omgui-history/1/chunk\0");
    digest.update(&original.entries[0].data);
    let chunk = digest.finish();
    damaged.stop().await;
    let damaged_peer = reopen(damaged_peer, |config| {
        // Directly damage the real SQLite cells after endpoint shutdown, leaving hashes and publication records intact.
        let db = Connection::open(config.data_dir.join("history.sqlite")).unwrap();
        for (kind, hash) in [(0, &old[..]), (1, chunk.as_ref())] {
            let count = db.execute("UPDATE history_parts SET ciphertext = zeroblob(length(ciphertext))
                WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND kind = ?4 AND hash = ?5 AND publication IS NOT NULL",
                params![damaged_key.as_bytes().as_slice(), run.agent.as_bytes().as_slice(), &run.run_id, kind, hash]).unwrap();
            assert_eq!(count, 1, "the fault must damage exactly the selected published part");
        }
    }).await;
    let damaged = &damaged_peer.node;
    assert_eq!(damaged.key(), damaged_key);
    meet(source, damaged).await;
    meet(backup, damaged).await;
    assert_eq!(damaged.history_tip(&run).unwrap(), Some(head));
    assert_eq!(damaged.restore_history(&run, old).unwrap_err().code, Errc::Corrupt);
    for candidate in [source.key(), backup.key()] {
        assert_eq!(damaged.repair_history(&run, old, &[candidate]).await.unwrap_err().code, Errc::PermissionDenied);
        assert_eq!(damaged.restore_history(&run, old).unwrap_err().code, Errc::Corrupt, "unverified repair must not clear corrupt parts");
    }
    grant(backup, damaged, run.resource(), Action::Read).await;
    let repaired = damaged.repair_history(&run, old, &[source.key(), backup.key()]).await.unwrap();
    assert_eq!(repaired.commit, old);
    assert_eq!(damaged.restore_history(&run, old).unwrap(), original);
    assert_eq!(damaged.history_tip(&run).unwrap(), Some(head), "repairing an old pin must not overwrite the current head");
    assert_eq!(damaged.restore_history(&run, head).unwrap(), latest);

    tokio::join!(source.stop(), backup.stop(), damaged.stop());
    let damaged_peer = reopen(damaged_peer, |_| {}).await;
    let damaged = &damaged_peer.node;
    assert_eq!(damaged.restore_history(&run, old).unwrap(), original);
    assert_eq!(damaged.history_tip(&run).unwrap(), Some(head));
    meet(damaged, host).await;
    grant(damaged, host, run.resource(), Action::Read).await;
    assert_eq!(host.replicate_history(damaged.key(), &run, Some(old)).await.unwrap().commit, old);
    assert_eq!(host.restore_history(&run, old).unwrap(), original, "the repaired pin has verified local publication and can serve a fresh authorized reader");
    tokio::join!(host.stop(), damaged.stop());
}

fn versions<'a>(tree: &'a FileTreeView, path: &str) -> &'a [Option<HistoryHash>] {
    &tree.files.iter().find(|f| f.path == path).unwrap_or_else(|| panic!("missing {path} at {:?}", tree.head)).versions
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_recovery_merges_offline_file_branches_and_preserves_conflicts_until_chosen() {
    let (agent, writer_peer) = pair("workspace authority", "offline workspace writer").await;
    let reader_peer = peer("read-only workspace replica").await;
    let (host, writer, reader) = (&agent.node, &writer_peer.node, &reader_peer.node);
    meet(host, reader).await;
    grant(host, writer, Resource::PersonalAgent, Action::Run).await;
    writer.configure_runner(host.key(), Some(runner_profile())).unwrap();
    grant(host, reader, Resource::PersonalAgent, Action::Submit).await;
    grant(host, reader, Resource::PersonalAgent, Action::Read).await;
    let pending = submit(reader, host, "an unrelated request without a plan").await;
    let unchanged = reader.agent_run_state(host.key(), &pending.run_id).await.unwrap();
    assert_eq!(unchanged.phase(), RunPhase::Waiting);

    let tree = host.create_file_tree().unwrap();
    let write = grant(host, writer, tree.resource(), Action::Write).await;
    grant(writer, host, tree.resource(), Action::Read).await;
    grant(host, reader, tree.resource(), Action::Read).await;
    grant(reader, host, tree.resource(), Action::Read).await;
    let empty = host.read_file_tree(&tree).unwrap();
    let draft = "draft.txt";
    let removed = "delete-or-edit.txt";
    let first = host.edit_file_tree(&tree, empty.head, draft, Some(b"base draft")).unwrap();
    let base = host.edit_file_tree(&tree, first.head, removed, Some(b"base to delete")).unwrap();
    assert_eq!(host.restore_history(&tree, base.head).unwrap_err().code, Errc::PermissionDenied, "a file workspace is not an executable checkpoint");
    let unrelated_tree = host.create_file_tree().unwrap();
    assert_eq!(writer.sync_file_tree(host.key(), &unrelated_tree).await.unwrap_err().code, Errc::PermissionDenied, "workspace rights are exact, not a global edit/read capability");
    assert_eq!(writer.sync_file_tree(host.key(), &tree).await.unwrap().head, base.head, "Write implies Read for this exact tree");
    assert_eq!(reader.sync_file_tree(host.key(), &tree).await.unwrap().head, base.head);
    assert_eq!(reader.edit_file_tree(&tree, base.head, draft, Some(b"unauthorized")).unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(host.sync_file_tree(reader.key(), &tree).await.unwrap_err().code, Errc::PermissionDenied, "a readable replica is not an enrolled branch origin");

    tokio::join!(host.stop(), writer.stop());
    let left_bytes = b"authority offline edit";
    let right_bytes = b"writer offline edit";
    let survivor_bytes = b"writer edit concurrent with deletion";
    let left = host.edit_file_tree(&tree, base.head, "authority.bin", Some(b"\0\xff\x01")).unwrap();
    let left = host.edit_file_tree(&tree, left.head, draft, Some(left_bytes)).unwrap();
    let left = host.edit_file_tree(&tree, left.head, removed, None).unwrap();
    let right = writer.edit_file_tree(&tree, base.head, "writer.bin", Some(b"\xff\0\x02")).unwrap();
    let right = writer.edit_file_tree(&tree, right.head, draft, Some(right_bytes)).unwrap();
    let right = writer.edit_file_tree(&tree, right.head, removed, Some(survivor_bytes)).unwrap();
    assert_ne!(left.head, right.head);
    let (agent, writer_peer) = tokio::join!(reopen(agent, |_| {}), reopen(writer_peer, |_| {}));
    let (host, writer) = (&agent.node, &writer_peer.node);
    assert_eq!(host.read_file_tree(&tree).unwrap().head, left.head);
    assert_eq!(writer.read_file_tree(&tree).unwrap().head, right.head);
    meet(host, writer).await;
    meet(host, reader).await;
    writer.configure_runner(host.key(), Some(runner_profile())).unwrap();
    let merged = writer.sync_file_tree(host.key(), &tree).await.unwrap();
    assert_ne!(merged.head, left.head);
    assert_ne!(merged.head, right.head);
    assert_eq!(host.sync_file_tree(writer.key(), &tree).await.unwrap().head, merged.head);
    assert_eq!(writer.sync_file_tree(host.key(), &tree).await.unwrap().head, merged.head, "repeating either direction does not append a merge");
    assert_eq!(reader.sync_file_tree(host.key(), &tree).await.unwrap().head, merged.head);
    let (left_version, right_version, survivor_version) = (sha256(left_bytes), sha256(right_bytes), sha256(survivor_bytes));
    for node in [host, writer, reader] {
        let seen = node.read_file_tree(&tree).unwrap();
        let draft_versions = versions(&seen, draft);
        assert_eq!(draft_versions.len(), 2);
        assert!(draft_versions.contains(&Some(left_version)) && draft_versions.contains(&Some(right_version)));
        let deleted_versions = versions(&seen, removed);
        assert_eq!(deleted_versions.len(), 2);
        assert!(deleted_versions.contains(&None) && deleted_versions.contains(&Some(survivor_version)));
        for (path, bytes) in [(draft, left_bytes.as_slice()), (draft, right_bytes), (removed, survivor_bytes), ("authority.bin", b"\0\xff\x01"), ("writer.bin", b"\xff\0\x02")] {
            assert_eq!(node.read_file_version(&tree, seen.head, path, sha256(bytes)).unwrap(), bytes);
        }
    }
    assert_eq!(reader.resolve_file_conflict(&tree, merged.head, draft, Some(right_version)).unwrap_err().code, Errc::PermissionDenied);
    let resolved = host.resolve_file_conflict(&tree, merged.head, draft, Some(right_version)).unwrap();
    assert_eq!(versions(&resolved, draft), [Some(right_version)]);
    assert_eq!(host.resolve_file_conflict(&tree, merged.head, removed, None).unwrap_err().code, Errc::Conflict, "a stale view cannot resolve a conflict");
    assert_eq!(host.read_file_tree(&tree).unwrap().head, resolved.head);
    let resolved = host.resolve_file_conflict(&tree, resolved.head, removed, None).unwrap();
    assert_eq!(writer.sync_file_tree(host.key(), &tree).await.unwrap().head, resolved.head);
    assert_eq!(reader.agent_run_state(host.key(), &pending.run_id).await.unwrap(), unchanged);
    assert_eq!(reader.agent_call(host.key(), Req::Read { run_id: pending.run_id, after: 0 }).await.unwrap(), Reply::Empty);
    assert_eq!(writer.agent_call(host.key(), Req::Poll { after: 0 }).await.unwrap(), Reply::Empty);

    writer.stop().await;
    let writer_peer = reopen(writer_peer, |_| {}).await;
    let writer = &writer_peer.node;
    let durable = writer.read_file_tree(&tree).unwrap();
    assert_eq!(durable.head, resolved.head);
    assert_eq!(versions(&durable, draft), [Some(right_version)]);
    assert!(durable.files.iter().find(|f| f.path == removed).is_none_or(|f| f.versions == [None]));
    assert_eq!(writer.read_file_version(&tree, durable.head, draft, right_version).unwrap(), right_bytes);
    meet(host, writer).await;
    host.revoke_grant(&write).await.unwrap();
    assert_eq!(host.sync_file_tree(writer.key(), &tree).await.unwrap_err().code, Errc::PermissionDenied, "formerly authorized branches are not accepted after revocation");
    writer.stop().await;
    assert_eq!(writer.edit_file_tree(&tree, durable.head, draft, Some(b"stale enrollment")).unwrap_err().code, Errc::PermissionDenied);
    tokio::join!(host.stop(), reader.stop());
}
