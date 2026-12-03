use super::*;
use crate::auth::Refuse;
use crate::{Endpoint, NodeConfig};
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
async fn lost_receipt(host: &Node, client: &Node, submission: AgentSubmission) -> AgentReceipt {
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
    client.agent_call(agent, submission.into()).await.expect_err("a missing receipt is uncertain delivery");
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
    let original = lost_receipt(&host, &client, submission.clone()).await;
    let request = Packet::request(agent, submission.clone().into());
    assert_eq!(original.submission_id, submission.submission_id);
    let wrong_id = AgentReceipt { submission_id: "other".into(), run_id: original.run_id.clone() };
    for unexpected in [
        Packet::reply(agent, Ok(AgentReply::Receipt(original.clone()))),
        Packet::reply(client.key(), Ok(AgentReply::Receipt(wrong_id))),
        Packet::reply(client.key(), Ok(AgentReply::Recorded)),
    ] {
        assert_eq!(finish(&client, agent, &request, unexpected).unwrap_err().code, Errc::Protocol);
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
