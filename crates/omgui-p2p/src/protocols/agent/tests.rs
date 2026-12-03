use super::*;
use crate::auth::Refuse;
use crate::{Endpoint, EntryKind, HistoryEntry, NodeConfig};
use omgui_bus::{JournalOptions, Store};
use omgui_session::library::Library;
use omgui_trust::{GrantId, GrantStore, KeySource, NodeIdentity, Resource, Scope};
use std::{path::Path, sync::Arc, time::Duration};

async fn device(dir: &Path, seed: u8) -> Node {
    let identity = NodeIdentity::from_secret_bytes(&[seed; 32]);
    let mut config = NodeConfig::new(dir.join("node"), format!("node-{seed}"), "test");
    config.bind = ([127, 0, 0, 1], 0).into();
    config.mdns = false;
    config.tailscale = None;
    config.presence_interval = Duration::from_secs(3600);
    let store = Store::new(dir.join("sessions"), JournalOptions::default()).unwrap();
    let library = Library::new(store, identity.public_key().into(), Arc::new(Refuse));
    let grants = GrantStore::open(&dir.join("grants.db")).unwrap();
    let node = Node::open(config, &identity, KeySource::Keychain, Arc::new(library), Arc::new(grants)).unwrap();
    node.start().await.unwrap();
    node
}

async fn meet(a: &Node, b: &Node) {
    for (from, to) in [(a, b), (b, a)] {
        let Endpoint::Listening { udp, .. } = to.status().endpoint else { panic!("not listening") };
        from.add_peer(&to.key().to_string(), Some(&udp[0].to_string())).await.unwrap();
    }
}

async fn grant(agent: &Node, holder: &Node, rights: &[Action]) -> GrantId {
    let scope = Scope::new(Resource::PersonalAgent, rights.iter().copied()).unwrap();
    agent.issue_grant(&holder.key().to_string(), vec![scope], None, false).await.unwrap()
}

async fn raw(client: &Node, agent: NodeId, packet: Packet) -> Result<AgentReply> {
    bounded(async {
        let (_conn, mut stream) = open(client, agent).await?;
        wire::send(&mut stream.send, &packet).await?;
        receive(&mut stream).await?.into_reply(client.key())
    }).await
}

// Run the unmodified server and forward its grant challenge. Cut only the committed reply.
async fn lost_receipt(host: &Node, client: &Node, request: AgentRequest) -> AgentReceipt {
    use crate::protocols::handler;
    use crate::transport::{Net, RecvHalf, Router};
    use crate::{DiscoverySource, RelayConfig};
    use futures::FutureExt;
    let agent = host.key();
    host.stop().await;
    let (tap, mut captured) = tokio::sync::mpsc::channel(1);
    let mut router = Router::default();
    router.0.insert(wire::AGENT.to_vec(), handler(Arc::downgrade(&host.0), move |node, conn, stream| {
        let tap = tap.clone();
        async move {
            let (tx, rx) = tokio::io::duplex(4096);
            let mut rx: RecvHalf = Box::new(rx);
            let mut send = stream.send;
            let server = serve(node, conn.clone(), Stream { send: Box::new(tx), recv: stream.recv });
            let cut = async {
                let challenge = wire::expect::<Frame>(&mut rx).await?;
                wire::send(&mut send, &challenge).await?;
                let reply = wire::recv::<Packet>(&mut rx).await?.ok_or_else(|| protocol("server sent no reply"))?;
                conn.close(0, b"test: reply lost");
                tap.send(reply).await.unwrap();
                Ok(())
            };
            tokio::try_join!(server, cut)?;
            Ok(())
        }.boxed()
    }));
    let net = Net::bind(*host.0.grants.identity.secret_bytes(), host.config().bind, RelayConfig::Off, router).await.unwrap();
    let (udp, tcp) = net.local_addrs();
    client.0.peers.save(&agent, None, &[udp[0], tcp], DiscoverySource::Manual).unwrap();
    client.agent_call(agent, request).await.expect_err("a missing receipt is uncertain delivery");
    let packet = tokio::time::timeout(CALL_TIMEOUT, captured.recv()).await.unwrap().expect("server reply");
    net.close().await;
    let AgentReply::Receipt(receipt) = packet.into_reply(client.key()).unwrap() else { panic!("expected receipt") };
    receipt
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_receipt_survives_a_lost_reply_and_concurrent_retries() {
    let (host_dir, client_dir) = (tempfile::tempdir().unwrap(), tempfile::tempdir().unwrap());
    let (host, client) = tokio::join!(device(host_dir.path(), 1), device(client_dir.path(), 2));
    let agent = host.key();
    meet(&host, &client).await;
    grant(&host, &client, &[Action::Submit]).await;
    let submission = AgentSubmission::new("summarize");
    let original = lost_receipt(&host, &client, submission.clone().into()).await;
    let request = Packet::request(agent, submission.clone().into());
    assert_eq!(original.submission_id, submission.submission_id);
    let wrong_id = AgentReceipt { submission_id: "other".into(), run_id: original.run_id.clone() };
    for unexpected in [
        Packet::reply(agent, Ok(AgentReply::Receipt(original.clone()))),
        Packet::reply(client.key(), Ok(AgentReply::Receipt(wrong_id))),
        Packet::reply(client.key(), Ok(AgentReply::Recorded)),
    ] {
        assert_eq!(finish(&client, agent, &request, unexpected).await.unwrap_err().code, Errc::Protocol);
    }
    tokio::join!(host.stop(), client.stop());
    drop((host, client));

    let (host, client) = tokio::join!(device(host_dir.path(), 1), device(client_dir.path(), 2));
    assert_eq!(host.key(), agent);
    meet(&host, &client).await;
    let pending = client.pending_agent_submissions(agent).unwrap();
    assert_eq!(pending, [submission.clone()]);
    let replay: AgentRequest = pending.into_iter().next().unwrap().into();
    let (left, right) = tokio::join!(client.agent_call(agent, replay.clone()), client.agent_call(agent, replay.clone()));
    let expected = AgentReply::Receipt(original);
    assert_eq!((left.unwrap(), right.unwrap()), (expected.clone(), expected.clone()));
    assert!(client.pending_agent_submissions(agent).unwrap().is_empty());

    // Bypass the caller's outbox conflict check: the authority must compare exact content too.
    let changed = AgentRequest::Submit { submission_id: submission.submission_id, text: "summarize ".into() };
    assert_eq!(raw(&client, agent, Packet::request(agent, changed)).await.unwrap_err().code, Errc::Conflict);
    assert_eq!(client.agent_call(agent, replay).await.unwrap(), expected);
    tokio::join!(host.stop(), client.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_pinned_receipt_replays_after_reopen_but_content_cannot_change() {
    use crate::protocols::attachments::{snapshot, upload};

    let dirs = [(); 3].map(|_| tempfile::tempdir().unwrap());
    let (host, client, other) = tokio::join!(device(dirs[0].path(), 1), device(dirs[1].path(), 2), device(dirs[2].path(), 3));
    let agent = host.key();
    meet(&host, &client).await;
    meet(&host, &other).await;
    grant(&host, &client, &[Action::Submit]).await;
    grant(&host, &other, &[Action::Submit]).await;

    let submission_id = "a".repeat(32);
    let text = "include this input";
    let commit = snapshot(&client, agent, &submission_id, vec![
        HistoryEntry { kind: EntryKind::Input, name: "todo.txt".into(), data: b"original bytes".to_vec() },
    ]).unwrap();
    let request = AgentRequest::SubmitPinned { submission_id: submission_id.clone(), text: text.into(), commit };
    assert_eq!(client.agent_call(agent, request.clone()).await.unwrap_err().code, Errc::NotFound,
        "a local pin is not a verified authority attachment");
    let plain = AgentSubmission { submission_id: "0-text".into(), text: "plain".into() };
    client.0.agent.queue(agent, &plain.submission_id, &plain.text).unwrap();
    assert_eq!(client.pending_agent_submissions(agent).unwrap(), [plain.clone()]);
    upload(&client, agent, &submission_id, commit).await.unwrap();

    let mut malformed = Packet::request(agent, request.clone());
    let Some(Direction::Request(Command { op: Some(Op::SubmitPinned(s)) })) = &mut malformed.body else { unreachable!() };
    s.commit.pop();
    assert_eq!(raw(&client, agent, malformed).await.unwrap_err().code, Errc::Protocol);
    let oversized = AgentRequest::SubmitPinned { submission_id: submission_id.clone(), text: "x".repeat(wire::MAX_FRAME_SIZE - 180), commit };
    assert_eq!(prepare(&client, agent, oversized.clone()).unwrap_err().code, Errc::Protocol);
    let packet = Packet::request(agent, oversized);
    assert!(packet.encoded_len() <= wire::MAX_FRAME_SIZE);
    assert_eq!(raw(&client, agent, packet).await.unwrap_err().code, Errc::Protocol, "the request fits but its managed assignment would not");

    let db = rusqlite::Connection::open(host.config().data_dir.join("agent.sqlite")).unwrap();
    db.execute_batch("CREATE TRIGGER stop_pin BEFORE INSERT ON agent_run_inputs BEGIN SELECT RAISE(ABORT, 'pin failure'); END;").unwrap();
    assert_eq!(client.agent_call(agent, request.clone()).await.unwrap_err().code, Errc::Io);
    db.execute_batch("DROP TRIGGER stop_pin").unwrap();
    drop(db);

    // The raw client won't acknowledge the receipt to its outbox.
    let expected = raw(&client, agent, Packet::request(agent, request.clone())).await.unwrap();
    let AgentReply::Receipt(receipt) = &expected else { panic!("expected committed receipt"); };
    assert_eq!(raw(&other, agent, Packet::request(agent, request.clone())).await.unwrap_err().code, Errc::NotFound,
        "the same pin cannot speak for another client");
    tokio::join!(host.stop(), client.stop(), other.stop());
    drop((host, client, other));

    let (host, client) = tokio::join!(device(dirs[0].path(), 1), device(dirs[1].path(), 2));
    meet(&host, &client).await;
    let queued = client.0.agent.submissions(agent).unwrap();
    let [first, second] = queued.as_slice() else { panic!("expected both queued submissions"); };
    assert_eq!((first.submission_id.as_str(), first.text.as_str(), first.input, first.run_id.as_ref()),
        (submission_id.as_str(), text, Some(commit), None));
    assert_eq!(second.submission_id, plain.submission_id);
    assert_eq!(client.pending_agent_submissions(agent).unwrap(), [plain]);

    let (a, b) = tokio::join!(client.agent_call(agent, request.clone()), client.agent_call(agent, request.clone()));
    assert_eq!(a.unwrap(), expected);
    assert_eq!(b.unwrap(), expected);
    let saved = client.0.agent.submission(agent, &submission_id).unwrap().unwrap();
    assert_eq!((saved.run_id.as_ref(), saved.input), (Some(&receipt.run_id), Some(commit)));

    let text_only = AgentRequest::Submit { submission_id: submission_id.clone(), text: text.into() };
    let changed_text = AgentRequest::SubmitPinned { submission_id: submission_id.clone(), text: "new text".into(), commit };
    let changed_pin = AgentRequest::SubmitPinned { submission_id, text: text.into(), commit: [1; 32] };
    for changed in [text_only, changed_text, changed_pin] {
        assert_eq!(prepare(&client, agent, changed.clone()).unwrap_err().code, Errc::Conflict, "client outbox is immutable");
        assert_eq!(raw(&client, agent, Packet::request(agent, changed)).await.unwrap_err().code, Errc::Conflict, "authority acceptance is immutable");
    }
    assert_eq!(client.agent_call(agent, request).await.unwrap(), expected);
    tokio::join!(host.stop(), client.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_recovery_source_receipt_replays_exact_reference_and_kind_after_reopen() {
    let dirs = [(); 2].map(|_| tempfile::tempdir().unwrap());
    let (host, client) = tokio::join!(device(dirs[0].path(), 1), device(dirs[1].path(), 2));
    let agent = host.key();
    meet(&host, &client).await;
    let grant_id = grant(&host, &client, &[Action::Submit]).await;
    let source_file = dirs[1].path().join("private path.txt");
    let contents = b"owner-local bytes, never a portable attachment\n";
    std::fs::write(&source_file, contents).unwrap();
    let version = ring::digest::digest(&ring::digest::SHA256, contents).as_ref().try_into().unwrap();
    let submission = AgentSubmission { submission_id: "a".repeat(32), text: "count lines".into() };
    let (id, text) = (&submission.submission_id, &submission.text);
    let source = |version| AgentRequest::SubmitSource { submission_id: id.clone(), text: text.clone(), version };
    let portable = AgentRequest::SubmitPinned { submission_id: id.clone(), text: text.clone(), commit: version };
    let plain: AgentRequest = submission.clone().into();

    assert_eq!(prepare(&client, agent, source(version)).unwrap_err().code, Errc::NotFound);
    client.queue_source_submission(agent, submission.clone(), source_file.clone()).await.unwrap();
    client.queue_source_submission(agent, submission.clone(), source_file.clone()).await.unwrap();
    client.set_active_client_submission(agent, Some(id)).unwrap();
    assert!(client.pending_agent_submissions(agent).unwrap().is_empty(), "legacy text retries cannot see the source reference");
    for operation in [plain.clone(), portable.clone(), source([9; 32])] {
        assert_eq!(prepare(&client, agent, operation).unwrap_err().code, Errc::Conflict);
    }
    assert_eq!(client.queue_client_submission(agent, submission.clone(), vec![source_file.clone()]).await.unwrap_err().code,
        Errc::Conflict, "switching formats may not stage this file");
    let portable_scope = attachments::scope(agent, client.key(), id).unwrap();
    assert_eq!(client.0.history.tip(&portable_scope).unwrap(), None);

    let mut malformed = Packet::request(agent, source(version));
    let Some(Direction::Request(Command { op: Some(Op::SubmitSource(s)) })) = &mut malformed.body else { unreachable!() };
    s.version.pop();
    assert_eq!(raw(&client, agent, malformed).await.unwrap_err().code, Errc::Protocol);
    let receipt = lost_receipt(&host, &client, source(version)).await;
    assert!(client.client_submissions(agent).unwrap()[0].run_id.is_none());
    client.stop().await;
    drop((host, client));
    std::fs::remove_file(source_file).unwrap();

    let (host, client) = tokio::join!(device(dirs[0].path(), 1), device(dirs[1].path(), 2));
    meet(&host, &client).await;
    let saved = client.client_submissions(agent).unwrap().pop().unwrap();
    assert_eq!((saved.source_only, saved.input, saved.run_id), (true, Some(version), None));
    assert_eq!(client.active_client_submission(agent).unwrap().as_deref(), Some(id.as_str()));
    let (left, right) = tokio::join!(client.deliver_client_submission(agent, id), client.deliver_client_submission(agent, id));
    assert_eq!((left.unwrap(), right.unwrap()), (receipt.clone(), receipt.clone()), "delivery reuses the reference, not current bytes");
    assert!(client.0.agent.source_receipt_matches(agent, id, &receipt.run_id).unwrap());
    let changed_text = AgentRequest::SubmitSource { submission_id: id.clone(), text: "edited prompt".into(), version };
    for operation in [plain, portable, source([9; 32]), changed_text] {
        assert_eq!(raw(&client, agent, Packet::request(agent, operation)).await.unwrap_err().code, Errc::Conflict,
            "typed conflicts must be detected on the authority independently of the client queue");
    }
    assert_eq!(raw(&client, agent, Packet::request(agent, source(version))).await.unwrap(), AgentReply::Receipt(receipt));

    let other_id = "b".repeat(32);
    let portable_version = attachments::snapshot(&client, agent, &other_id, vec![
        HistoryEntry { kind: EntryKind::Input, name: "input.txt".into(), data: b"separate portable file".to_vec() }
    ]).unwrap();
    attachments::upload(&client, agent, &other_id, portable_version).await.unwrap();
    let request = AgentRequest::SubmitPinned { submission_id: other_id.clone(), text: text.clone(), commit: portable_version };
    assert!(matches!(raw(&client, agent, Packet::request(agent, request)).await.unwrap(), AgentReply::Receipt(_)));
    let collision = AgentRequest::SubmitSource { submission_id: other_id, text: text.clone(), version: portable_version };
    assert_eq!(raw(&client, agent, Packet::request(agent, collision)).await.unwrap_err().code, Errc::Conflict);
    host.revoke_grant(&grant_id).await.unwrap();
    assert_eq!(raw(&client, agent, Packet::request(agent, source(version))).await.unwrap_err().code, Errc::PermissionDenied,
        "an exact source replay still requires live submit access");
    tokio::join!(host.stop(), client.stop());
}

#[test]
fn maestro_recovery_old_client_cannot_decode_source_submission_or_assignment() {
    #[derive(Clone, PartialEq, Message)]
    struct LegacyPacket {
        #[prost(bytes = "vec", tag = "1")] destination: Vec<u8>,
        #[prost(message, optional, tag = "2")] command: Option<LegacyCommand>,
        #[prost(message, optional, tag = "3")] answer: Option<LegacyAnswer>,
    }
    #[derive(Clone, PartialEq, Message)]
    struct LegacyCommand {
        #[prost(oneof = "LegacyOp", tags = "2,9")] op: Option<LegacyOp>,
    }
    #[derive(Clone, PartialEq, prost::Oneof)]
    enum LegacyOp {
        #[prost(message, tag = "2")] Submit(AgentSubmission),
        #[prost(message, tag = "9")] SubmitPinned(super::messages::PinnedSubmission),
    }
    #[derive(Clone, PartialEq, Message)]
    struct LegacyAnswer {
        #[prost(oneof = "LegacyOutcome", tags = "4")] outcome: Option<LegacyOutcome>,
    }
    #[derive(Clone, PartialEq, prost::Oneof)]
    enum LegacyOutcome {
        #[prost(message, tag = "4")] Delivery(AgentDelivery),
    }

    let agent = iroh::SecretKey::from_bytes(&[1; 32]).public();
    let submission_id = "a".repeat(32);
    let text = "include one file".to_owned();
    let digest = [7; 32];
    let decode = |request| LegacyPacket::decode(Packet::request(agent, request).encode_to_vec().as_slice()).unwrap().command.unwrap().op;
    assert!(matches!(decode(AgentRequest::Submit { submission_id: submission_id.clone(), text: text.clone() }), Some(LegacyOp::Submit(_))));
    assert!(matches!(decode(AgentRequest::SubmitPinned { submission_id: submission_id.clone(), text: text.clone(), commit: digest }),
        Some(LegacyOp::SubmitPinned(_))));
    assert!(decode(AgentRequest::SubmitSource { submission_id: submission_id.clone(), text: text.clone(), version: digest }).is_none(),
        "a pre-source authority sees no recognized operation and must reject the request");

    let mut spec = TaskSpec { adapter: "index".into(), model: "local".into(), ..TaskSpec::default() };
    let delivery = |spec| AgentReply::Delivery(AgentDelivery { cursor: 1, run_id: "run".into(), attempt_id: "attempt".into(),
        body: Some(DeliveryBody::Managed(crate::ManagedAssignment { text: text.clone(), spec: Some(spec), resume: None })) });
    let legacy_outcome = |packet: &Packet| LegacyPacket::decode(packet.encode_to_vec().as_slice()).unwrap().answer.unwrap().outcome;
    assert!(matches!(legacy_outcome(&Packet::reply(agent, Ok(delivery(spec.clone())))), Some(LegacyOutcome::Delivery(_))));
    spec.inputs.push(crate::InputPin { run_id: crate::source::scope(agent, &submission_id).unwrap(),
        source: agent.as_bytes().to_vec(), commit: digest.to_vec() });
    let assigned = delivery(spec);
    let source_only = Packet::reply(agent, Ok(assigned.clone()));
    assert!(legacy_outcome(&source_only).is_none(), "a legacy Poll decoder must reject a source-only assignment");
    assert_eq!(source_only.into_reply(agent).unwrap(), assigned);
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_decision_state_distinguishes_pending_missing_and_saved_denial() {
    let dirs = [(); 3].map(|_| tempfile::tempdir().unwrap());
    let (host, reader, approver) = tokio::join!(device(dirs[0].path(), 1), device(dirs[1].path(), 2), device(dirs[2].path(), 3));
    let agent = host.key();
    meet(&host, &reader).await;
    meet(&host, &approver).await;
    grant(&host, &reader, &[Action::Submit, Action::Run]).await;
    let read_grant = grant(&host, &reader, &[Action::Read]).await;
    grant(&host, &approver, &[Action::Approve]).await;
    let AgentReply::Receipt(r) = reader.agent_call(agent, AgentSubmission::new("needs review").into()).await.unwrap() else {
        panic!("expected receipt");
    };
    let attempt_id = host.assign_agent_run(&r.run_id, reader.key()).unwrap();
    let query = AgentRequest::DecisionState { run_id: r.run_id.clone(), decision_id: "d".into() };
    let decide = |allow| AgentRequest::Decide { run_id: r.run_id.clone(), decision_id: "d".into(), allow };
    assert_eq!(reader.agent_call(agent, query.clone()).await.unwrap_err().code, Errc::NotFound);
    assert_eq!(approver.agent_call(agent, query.clone()).await.unwrap_err().code, Errc::PermissionDenied);
    let report = |id: &str, expires_ms| AgentRequest::Report { run_id: r.run_id.clone(), attempt_id: attempt_id.clone(),
        event_id: id.into(), body: ReportBody::DecisionRequested(AgentDecision {
            decision_id: id.into(), action: "save".into(), destination: "result.txt".into(), inputs: String::new(), expires_ms,
        }),
    };
    reader.agent_call(agent, report("d", now_ms() + 60_000)).await.unwrap();
    reader.agent_call(agent, report("expired", now_ms() - 1)).await.unwrap();
    let expired = AgentRequest::DecisionState { run_id: r.run_id.clone(), decision_id: "expired".into() };
    assert_eq!(reader.agent_call(agent, expired).await.unwrap(), AgentReply::Empty);
    assert_eq!(reader.agent_call(agent, query.clone()).await.unwrap(), AgentReply::Empty);
    assert_eq!(reader.agent_call(agent, decide(true)).await.unwrap_err().code, Errc::PermissionDenied);

    let expected = AgentReply::Decided(AgentDisposition { decision_id: "d".into(), allow: false });
    assert_eq!(approver.agent_call(agent, decide(false)).await.unwrap(), expected);
    assert_eq!(approver.agent_call(agent, decide(true)).await.unwrap(), expected);
    assert_eq!(reader.agent_call(agent, query.clone()).await.unwrap(), expected);
    let (_conn, mut proven) = open(&reader, agent).await.unwrap();
    host.revoke_grant(&read_grant).await.unwrap();
    wire::send(&mut proven.send, &Packet::request(agent, query)).await.unwrap();
    assert_eq!(receive(&mut proven).await.unwrap().into_reply(reader.key()).unwrap_err().code, Errc::PermissionDenied);
    tokio::join!(host.stop(), reader.stop(), approver.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_checks_direction_recipient_and_this_streams_live_proofs() {
    let dirs = [(); 3].map(|_| tempfile::tempdir().unwrap());
    let (host, client, runner) = tokio::join!(device(dirs[0].path(), 3), device(dirs[1].path(), 4), device(dirs[2].path(), 5));
    let agent = host.key();
    meet(&host, &client).await;
    meet(&host, &runner).await;
    meet(&client, &runner).await;
    let grant_id = grant(&host, &client, &[Action::Submit]).await;
    grant(&host, &runner, &[Action::Run]).await;
    let s = AgentSubmission::new("original");
    let wrong = Packet::request(runner.key(), s.clone().into());
    assert_eq!(raw(&client, agent, wrong).await.unwrap_err().code, Errc::Protocol);
    let corrected = AgentSubmission { text: "correct recipient".into(), ..s };
    let AgentReply::Receipt(r) = client.agent_call(agent, corrected.clone().into()).await.unwrap() else { panic!("missing receipt") };

    for (target, body) in [(agent, DeliveryBody::Assignment("unsolicited".into())), (runner.key(), DeliveryBody::Decision(AgentDisposition { decision_id: "d".into(), allow: true }))] {
        // A supposed authority reply, but the authenticated stream belongs to the client.
        let fake = AgentDelivery { cursor: 1, run_id: r.run_id.clone(), attempt_id: "unassigned".into(), body: Some(body) };
        assert_eq!(raw(&client, target, Packet::reply(target, Ok(AgentReply::Delivery(fake)))).await.unwrap_err().code, Errc::Protocol);
    }
    assert_eq!(runner.agent_call(agent, AgentRequest::Poll { after: 0 }).await.unwrap(), AgentReply::Empty);
    let missing_id = AgentRequest::Submit { submission_id: String::new(), text: "no ID".into() };
    for invalid in [Packet { destination: agent.as_bytes().to_vec(), body: None }, Packet::request(agent, missing_id)] {
        assert_eq!(raw(&client, agent, invalid).await.unwrap_err().code, Errc::Protocol);
    }

    let conn = client.dial(agent, wire::AGENT).await.unwrap();
    let mut empty = conn.open_stream().await.unwrap();
    wire::send(&mut empty.send, &Frame::from(Body::Ack(Ack::default()))).await.unwrap();
    assert!(matches!(wire::expect::<Frame>(&mut empty.recv).await.unwrap().body, Some(Body::Challenge(_))));
    wire::send(&mut empty.send, &Frame::from(Body::Present(wire::Present::default()))).await.unwrap();
    let connect = AgentRequest::Connect;
    assert_eq!(client.agent_call(agent, connect.clone()).await.unwrap(), AgentReply::Connected(vec![Action::Submit]));
    wire::send(&mut empty.send, &Packet::request(agent, connect)).await.unwrap();
    assert_eq!(receive(&mut empty).await.unwrap().into_reply(client.key()).unwrap_err().code, Errc::PermissionDenied);

    let (_conn, mut proven) = open(&client, agent).await.unwrap();
    host.revoke_grant(&grant_id).await.unwrap();
    wire::send(&mut proven.send, &Packet::request(agent, corrected.into())).await.unwrap();
    assert_eq!(receive(&mut proven).await.unwrap().into_reply(client.key()).unwrap_err().code, Errc::PermissionDenied);
    tokio::join!(host.stop(), client.stop(), runner.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_rejects_uncommitted_or_undeliverable_writes() {
    let dirs = [(); 2].map(|_| tempfile::tempdir().unwrap());
    let (host, client) = tokio::join!(device(dirs[0].path(), 6), device(dirs[1].path(), 7));
    let agent = host.key();
    meet(&host, &client).await;
    grant(&host, &client, &[Action::Read, Action::Submit]).await;
    let s = AgentSubmission::new("small");
    let db = rusqlite::Connection::open(host.config().data_dir.join("agent.sqlite")).unwrap();
    db.execute_batch("CREATE TRIGGER stop_insert BEFORE INSERT ON agent_runs BEGIN SELECT RAISE(ABORT, 'private database detail'); END;").unwrap();
    let error = client.agent_call(agent, s.clone().into()).await.unwrap_err();
    assert_eq!(error.code, Errc::Io);
    assert!(!error.msg.contains("private database detail"));
    assert_eq!(client.pending_agent_submissions(agent).unwrap(), [s.clone()]);
    db.execute_batch("DROP TRIGGER stop_insert").unwrap();

    let large = AgentSubmission { submission_id: s.submission_id.clone(), text: "x".repeat(wire::MAX_FRAME_SIZE - 95) };
    let packet = Packet::request(agent, large.into());
    assert!(packet.encoded_len() <= wire::MAX_FRAME_SIZE);
    assert_eq!(raw(&client, agent, packet).await.unwrap_err().code, Errc::Protocol, "the eventual assignment would not fit");
    let AgentReply::Receipt(r) = client.agent_call(agent, s.into()).await.unwrap() else { panic!("expected receipt") };
    let end = now_ms() - 1;
    let ended = omgui_trust::GrantSpec {
        scopes: vec![Scope::new(Resource::PersonalAgent, [Action::Run]).unwrap()], ttl_ms: 100, until_ms: Some(end), reshare: false,
    };
    host.grant_store().issue(&host.0.grants.identity, client.key().into(), ended, end - 100).unwrap();
    assert_eq!(host.assign_agent_run(&r.run_id, client.key()).unwrap_err().code, Errc::PermissionDenied);
    grant(&host, &client, &[Action::Run]).await;
    let attempt = host.assign_agent_run(&r.run_id, client.key()).unwrap();
    let report = |n| AgentRequest::Report { run_id: r.run_id.clone(), attempt_id: attempt.clone(), event_id: "edge".into(), body: ReportBody::Progress("x".repeat(n)) };
    let half = wire::MAX_FRAME_SIZE / 2;
    let overhead = Packet::request(agent, report(half)).encoded_len() - half;
    assert_eq!(client.agent_call(agent, report(wire::MAX_FRAME_SIZE - overhead)).await.unwrap_err().code, Errc::Protocol);
    assert_eq!(client.agent_call(agent, AgentRequest::Read { run_id: r.run_id.clone(), after: 0 }).await.unwrap(), AgentReply::Empty);
    assert_eq!(client.agent_call(agent, report(2)).await.unwrap(), AgentReply::Recorded);
    tokio::join!(host.stop(), client.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_missing_alpn_never_submits_through_session_sharing() {
    use crate::protocols::{PROTOCOLS, handler};
    use crate::transport::{Net, Router};
    use crate::{DiscoverySource, RelayConfig};
    let dirs = [(); 2].map(|_| tempfile::tempdir().unwrap());
    let (host, client) = tokio::join!(device(dirs[0].path(), 8), device(dirs[1].path(), 9));
    meet(&host, &client).await;
    grant(&host, &client, &[Action::Submit]).await;
    let drive = Scope::new(Resource::FutureSessions { after_ms: 0 }, [Action::Drive]).unwrap();
    host.issue_grant(&client.key().to_string(), vec![drive], None, false).await.unwrap();
    host.stop().await;
    let mut router = Router::default();
    for p in PROTOCOLS.iter().filter(|p| p.label != wire::AGENT) {
        router.0.insert(p.label.to_vec(), handler(Arc::downgrade(&host.0), p.serve));
    }
    let legacy = Net::bind(*host.0.grants.identity.secret_bytes(), host.config().bind, RelayConfig::Off, router).await.unwrap();
    let (udp, tcp) = legacy.local_addrs();
    let agent = host.key();
    client.0.peers.save(&agent, None, &[udp[0], tcp], DiscoverySource::Manual).unwrap();
    client.list_remote(&agent.to_string()).await.unwrap(); // same identity, reachable via the session ALPN
    let submission = AgentSubmission::new("summarize");
    assert!(client.agent_call(agent, submission.clone().into()).await.is_err());
    assert_eq!(client.pending_agent_submissions(agent).unwrap(), [submission]);
    legacy.close().await;
    client.stop().await;
}
