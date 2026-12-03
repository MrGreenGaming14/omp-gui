use futures::FutureExt;
use omgui_bus::{JournalOptions, SessionId, SessionWriter, Store};
use omgui_core::{Dom, Draft, ElementKind, NodeId as DomNodeId, PatchSink, Value, attr};
use omgui_util::time::now_ms;
use omgui_p2p::{AddedProtocol, DriveOutcome, GrantDirection, Node, NodeConfig, NodeEvent, Stream, TransportKind};
use omgui_session::library::Library;
use omgui_trust::{Action, GrantId, GrantStore, KeySource, NodeIdentity, Resource, Scope};
use omgui_util::error::{Errc, Result};
use std::net::SocketAddr;
use std::sync::{Arc, OnceLock};
use std::time::Duration;

#[path = "two_nodes/history.rs"]
mod history;
#[path = "two_nodes/placement.rs"]
mod placement;
#[path = "two_nodes/recovery.rs"]
mod recovery;
#[path = "two_nodes/source_retirement.rs"]
mod source_retirement;

#[derive(Default)]
struct Late(OnceLock<Arc<dyn omgui_bus::Authorize>>);

impl omgui_bus::Authorize for Late {
    fn authorize(&self, session: &SessionId, requester: &omgui_bus::NodeKey, draft: &Draft, dom: &Dom) -> Result<()> {
        self.0.get().expect("the node is open").authorize(session, requester, draft, dom)
    }
}

struct Peer {
    node: Node,
    library: Arc<Library>,
    grants: Arc<GrantStore>,
    identity: NodeIdentity,
    _dir: tempfile::TempDir,
}

async fn peer(name: &str) -> Peer { peer_with(name, |_| {}).await }

async fn peer_with(name: &str, configure: impl FnOnce(&mut NodeConfig)) -> Peer {
    let dir = tempfile::tempdir().unwrap();
    let mut config = NodeConfig::new(dir.path().join("node"), name, "0.4.2");
    config.bind = SocketAddr::from(([127, 0, 0, 1], 0));
    config.mdns = false;
    config.tailscale = None;
    config.presence_interval = Duration::from_secs(3600);
    configure(&mut config);
    open_peer(dir, config, NodeIdentity::generate().unwrap()).await
}

async fn open_peer(dir: tempfile::TempDir, config: NodeConfig, identity: NodeIdentity) -> Peer {
    let (store, late) = (Store::new(dir.path().join("sessions"), JournalOptions::default()).unwrap(), Arc::new(Late::default()));
    let library = Arc::new(Library::new(store, omgui_bus::NodeKey(identity.public_key().0), Arc::clone(&late) as _));
    let grants = Arc::new(GrantStore::open(&dir.path().join("grants.db")).unwrap());
    let node = Node::open(config, &identity, KeySource::Keychain, Arc::clone(&library), Arc::clone(&grants)).unwrap();
    assert!(late.0.set(node.authorizer()).is_ok());
    node.start().await.unwrap();
    Peer { node, library, grants, identity, _dir: dir }
}

async fn pair(owner: &str, guest: &str) -> (Peer, Peer) {
    let (owner, guest) = (peer(owner).await, peer(guest).await);
    meet(&owner.node, &guest.node).await;
    (owner, guest)
}

async fn meet(owner: &Node, guest: &Node) {
    guest.add_peer(&owner.key().to_string(), Some(&addresses(owner).0.to_string())).await.unwrap();
    owner.add_peer(&guest.key().to_string(), Some(&addresses(guest).0.to_string())).await.unwrap();
}

fn addresses(node: &Node) -> (SocketAddr, SocketAddr) {
    match node.status().endpoint {
        omgui_p2p::Endpoint::Listening { udp, tcp } => (udp[0], tcp),
        other => panic!("not listening: {other:?}"),
    }
}

async fn grant(owner: &Node, guest: &Node, resource: Resource, action: Action) -> GrantId {
    owner.issue_grant(&guest.key().to_string(), vec![Scope::new(resource, [action]).unwrap()], None, false).await.unwrap()
}

fn seed(writer: &SessionWriter, id: &str, node: &Node, title: &str, prompt: &str) -> DomNodeId {
    let ts = now_ms();
    let attrs = [
        (attr::ID, Value::from(id)),
        (attr::HARNESS, Value::from("omp")),
        (attr::NODE, Value::from(node.key().to_string().as_str())),
        (attr::CREATED, Value::Int(ts)),
        (attr::SCHEMA, Value::Int(1)),
        (attr::TITLE, Value::from(title)),
        (attr::PROJECT, Value::from("/home/owner/secret-project")),
    ];
    let root = writer.commit_at(Draft::insert(DomNodeId::DOCUMENT, ElementKind::Session, attrs, ""), ts).unwrap();
    let turn = writer.commit_at(Draft::insert(root.node, ElementKind::Turn, std::iter::empty::<(&str, Value)>(), ""), ts).unwrap();
    writer.commit_at(Draft::insert(turn.node, ElementKind::Message, [(attr::ROLE, Value::from("user"))], prompt), ts).unwrap();
    turn.node
}

fn session(owner: &Peer, id: &str) -> (Arc<SessionWriter>, DomNodeId) {
    let writer = owner.library.create(id).unwrap().writer;
    let turn = seed(&writer, id, &owner.node, "Fix the parser", "Why does it fail?");
    let answer = writer.commit_at(Draft::insert(turn, ElementKind::Message, [(attr::ROLE, Value::from("assistant"))], "Because"), now_ms()).unwrap();
    (writer, answer.node)
}

async fn eventually(what: &str, mut check: impl FnMut() -> bool) {
    for _ in 0..200 {
        if check() {
            return;
        }
        tokio::time::sleep(Duration::from_millis(25)).await;
    }
    panic!("timed out waiting for {what}");
}

fn text_of(dom: &Dom, role: &str) -> Option<String> {
    dom.iter().find(|n| n.kind == ElementKind::Message && n.str_attr(attr::ROLE) == Some(role)).map(|n| n.text.clone())
}

fn first_message(dom: &Dom) -> DomNodeId { dom.iter().find(|n| n.kind == ElementKind::Message).unwrap().id }

fn given(node: &Node) -> Vec<GrantId> { node.grants().into_iter().filter(|g| g.direction == GrantDirection::Given && !g.ended).map(|g| g.id).collect() }

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn a_shared_session_is_viewed_driven_prompted_forked_and_revoked() {
    let (owner, guest) = pair("owner-box", "guest-box").await;
    let seen = guest.node.peers();
    assert_eq!((seen.len(), seen[0].online, seen[0].transport), (1, true, Some(TransportKind::Quic)));
    assert_eq!((seen[0].app_version.as_deref(), seen[0].name.as_deref(), seen[0].shared_protocol), (Some("0.4.2"), Some("owner-box"), Some(true)));

    let (writer, answer) = session(&owner, "s-shared");
    let mut owner_events = owner.node.events();
    for action in [Action::Drive, Action::Fork] {
        grant(&owner.node, &guest.node, Resource::Session { id: "s-shared".into() }, action).await;
    }
    let received: Vec<_> = guest.node.grants().into_iter().filter(|g| g.direction == GrantDirection::Received).collect();
    assert_eq!(received.len(), 2, "both grants were delivered over omp/control/1");
    assert!(received.iter().all(|g| g.peer == owner.node.key() && g.renews_at_ms.is_some()));

    let owner_key = owner.node.key().to_string();
    let listed = guest.node.list_remote(&owner_key).await.unwrap();
    assert_eq!((listed.len(), listed[0].title.as_str()), (1, "Fix the parser"));
    assert!(listed[0].actions.contains(&Action::Drive) && listed[0].actions.contains(&Action::Fork));
    assert_eq!(guest.node.remote_sessions().len(), 1, "peer sessions are kept for Recents");

    let view = guest.node.open_remote(&owner_key, "s-shared").await.unwrap();
    assert!(view.can(Action::Drive) && view.can(Action::Fork));
    assert_eq!(view.source_seq(), writer.seq());
    view.writer().with_dom(|dom| {
        assert!(!dom.root().unwrap().attrs.contains_key(attr::PROJECT), "project paths stay with the owner");
        assert_eq!(text_of(dom, "assistant").as_deref(), Some("Because"));
    });

    writer.commit_at(Draft::append(answer, " the lexer drops tokens"), now_ms()).unwrap();
    eventually("the owner's patch on the view", || view.writer().with_dom(|dom| text_of(dom, "assistant").as_deref() == Some("Because the lexer drops tokens"))).await;

    let visible = view.writer().with_dom(|dom| dom.iter().find(|n| n.str_attr(attr::ROLE) == Some("assistant")).unwrap().id);
    let before = view.source_seq();
    assert_eq!(view.drive(Draft::append(visible, ".")).await.unwrap(), DriveOutcome::Applied { source_seq: before + 1 });
    writer.with_dom(|dom| assert_eq!(text_of(dom, "assistant").as_deref(), Some("Because the lexer drops tokens.")));
    eventually("the driven patch back on the view", || view.source_seq() == before + 1).await;
    writer.commit_at(Draft::append(answer, "!"), now_ms()).unwrap();
    assert_eq!(view.drive_at(before, Draft::append(visible, "?")).await.unwrap(), DriveOutcome::Conflict { current: before + 2 });

    view.prompt("Now write a test").await.unwrap();
    let requested = tokio::time::timeout(Duration::from_secs(5), async {
        loop {
            if let Ok(NodeEvent::PromptRequested { peer, session, text }) = owner_events.recv().await {
                break (peer, session, text);
            }
        }
    });
    assert_eq!(requested.await.unwrap(), (guest.node.key(), "s-shared".to_owned(), "Now write a test".to_owned()));

    let forked = guest.node.fork_remote(&owner_key, "s-shared").await.unwrap();
    let dom = guest.library.store().open(&forked).unwrap().load().unwrap();
    let root = dom.root().unwrap();
    assert_eq!((root.str_attr(attr::NODE), root.str_attr(attr::PARENT_SESSION)), (Some(guest.node.key().to_string().as_str()), Some("s-shared")));
    assert_eq!(text_of(&dom, "user").as_deref(), Some("Why does it fail?"));

    for id in given(&owner.node) {
        owner.node.revoke_grant(&id).await.unwrap();
    }
    writer.commit_at(Draft::append(answer, " after revoke"), now_ms()).unwrap();
    eventually("the view to end", || view.ended().is_some()).await;
    view.writer().with_dom(|dom| assert!(!text_of(dom, "assistant").unwrap().contains("after revoke")));
    assert!(guest.node.grants().iter().filter(|g| g.direction == GrantDirection::Received).all(|g| g.ended));
    assert!(guest.node.open_remote(&owner_key, "s-shared").await.is_err());

    let stranger = omgui_p2p::NodeId::try_from(NodeIdentity::generate().unwrap().public_key()).unwrap();
    guest.node.add_peer(&stranger.to_string(), Some(&addresses(&owner.node).0.to_string())).await.unwrap();
    assert!(guest.node.peers().iter().any(|p| p.key == stranger && !p.online));
    guest.node.stop().await;
    assert!(guest.node.peers().iter().all(|p| p.transport.is_none()));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn view_only_grants_refuse_drive_and_hide_other_prompts() {
    let (owner, guest) = pair("owner", "guest").await;
    let (writer, _) = session(&owner, "s-view");
    let root = writer.with_dom(|dom| dom.root().unwrap().id);
    let second = writer.commit_at(Draft::insert(root, ElementKind::Turn, std::iter::empty::<(&str, Value)>(), ""), now_ms()).unwrap();
    writer.commit_at(Draft::insert(second.node, ElementKind::Message, [(attr::ROLE, Value::from("user"))], "only this one"), now_ms()).unwrap();

    grant(&owner.node, &guest.node, Resource::Prompt { session: "s-view".into(), turn: second.node }, Action::View).await;
    let owner_key = owner.node.key().to_string();
    let listed = guest.node.list_remote(&owner_key).await.unwrap();
    assert!(listed.len() == 1 && listed[0].partial && listed[0].actions.is_empty() && listed[0].title.is_empty());

    let view = guest.node.open_remote(&owner_key, "s-view").await.unwrap();
    let messages: Vec<_> = view.writer().with_dom(|dom| dom.iter().filter(|n| n.kind == ElementKind::Message).map(|n| n.text.clone()).collect());
    assert_eq!(messages, ["only this one"]);
    let message = view.writer().with_dom(first_message);
    assert!(view.drive(Draft::append(message, "!")).await.is_err(), "view-only grants can't drive");
    assert!(view.prompt("hi").await.is_err());
    assert!(guest.node.fork_remote(&owner_key, "s-view").await.is_err());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn grants_wait_for_offline_holders_renew_over_tcp_and_stop_after_revocation() {
    let owner = peer("owner").await;
    let guest = peer_with("guest", |config| config.renew_margin_ms = 20 * 60_000).await;
    let guest_key = guest.node.key().to_string();
    owner.node.add_peer(&guest_key, Some(&addresses(&guest.node).0.to_string())).await.unwrap();
    assert!(owner.node.peers()[0].online);
    guest.node.stop().await;
    owner.node.refresh_presence().await;
    assert!(!owner.node.peers()[0].online, "a peer that stops answering is offline");

    let id = grant(&owner.node, &guest.node, Resource::Session { id: "s".into() }, Action::View).await;
    assert!(guest.node.grants().is_empty());
    guest.node.start().await.unwrap();
    guest.node.add_peer(&owner.node.key().to_string(), Some(&addresses(&owner.node).1.to_string())).await.unwrap();
    assert_eq!(guest.node.peers()[0].transport, Some(TransportKind::Tcp));
    owner.node.remove_peer(&guest_key).unwrap();
    owner.node.add_peer(&guest_key, Some(&addresses(&guest.node).0.to_string())).await.unwrap();
    assert_eq!(guest.node.grants().iter().map(|g| &g.id).collect::<Vec<_>>(), [&id], "the waiting grant was delivered once the holder answered");
    let first = guest.node.grants()[0].expires_ms.unwrap();
    tokio::time::sleep(Duration::from_millis(5)).await;
    let outcomes = guest.node.renew_due().await;
    assert!(matches!(outcomes.as_slice(), [(_, Ok(_))]), "{outcomes:?}");
    assert!(guest.node.grants()[0].expires_ms.unwrap() > first);

    owner.node.revoke_grant(&id).await.unwrap();
    assert!(guest.node.grants()[0].ended);
    assert!(guest.node.renew_due().await.is_empty(), "a refused grant stops renewing");
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn journaled_library_sessions_are_listed_viewed_and_driven_by_peers() {
    let (owner, guest) = pair("owner", "guest").await;
    seed(&owner.library.create("s-journaled").unwrap().writer, "s-journaled", &owner.node, "Journaled", "hello");
    assert!(owner.library.close("s-journaled").unwrap());
    assert!(owner.node.resources().iter().any(|(_, label)| label == "Journaled"), "closed sessions are grant resources");

    grant(&owner.node, &guest.node, Resource::Session { id: "s-journaled".into() }, Action::Drive).await;
    assert_eq!(owner.grants.issued().unwrap().len(), 1, "the node writes into the shared store");
    let owner_key = owner.node.key().to_string();
    let listed = guest.node.list_remote(&owner_key).await.unwrap();
    assert_eq!(listed.iter().map(|s| s.title.as_str()).collect::<Vec<_>>(), ["Journaled"]);

    let view = guest.node.open_remote(&owner_key, "s-journaled").await.unwrap();
    let message = view.writer().with_dom(first_message);
    assert!(matches!(view.drive(Draft::append(message, " there")).await.unwrap(), DriveOutcome::Applied { .. }));
    owner.library.close("s-journaled").unwrap();
    assert_eq!(text_of(&owner.library.store().open("s-journaled").unwrap().load().unwrap(), "user").as_deref(), Some("hello there"));
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn added_protocols_serve_only_peers_with_a_covering_grant() {
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    let (owner, guest) = (peer("owner-box").await, peer("guest-box").await);
    let required = (Resource::Sandbox, Action::Exec);
    let echo = |_: omgui_p2p::NodeId, mut stream: Stream| {
        async move {
            let _ = tokio::io::copy(&mut stream.recv, &mut stream.send).await;
            let _ = stream.send.shutdown().await;
        }
        .boxed()
    };
    owner.node.add_protocol(AddedProtocol { name: "omgui-echo", version: 1, required: required.clone(), handler: Arc::new(echo) });
    owner.node.stop().await;
    owner.node.start().await.unwrap();
    assert!(owner.node.resources().iter().any(|(resource, label)| *resource == Resource::Sandbox && *label == omgui_p2p::resource_label(&Resource::Sandbox)));
    meet(&owner.node, &guest.node).await;

    let refused = guest.node.open_stream(owner.node.key(), "omgui-echo", 1).await;
    assert!(matches!(&refused, Err(e) if e.code == Errc::Rejected), "{:?}", refused.err());
    grant(&owner.node, &guest.node, Resource::Ssh { host: "box".into() }, Action::Exec).await;
    assert!(guest.node.open_stream(owner.node.key(), "omgui-echo", 1).await.is_err(), "another resource doesn't cover it");

    let id = grant(&owner.node, &guest.node, Resource::Sandbox, Action::Exec).await;
    eventually("the sandbox grant at the guest", || guest.node.granting_peers(&required) == [owner.node.key()]).await;
    let mut stream = guest.node.open_stream(owner.node.key(), "omgui-echo", 1).await.unwrap();
    stream.send.write_all(b"ping").await.unwrap();
    stream.send.shutdown().await.unwrap();
    let mut echoed = Vec::new();
    stream.recv.read_to_end(&mut echoed).await.unwrap();
    assert_eq!(echoed, b"ping");

    owner.node.revoke_grant(&id).await.unwrap();
    assert!(guest.node.open_stream(owner.node.key(), "omgui-echo", 1).await.is_err());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn folder_grants_list_read_and_write_only_inside_the_folder() {
    let (owner, guest) = pair("owner-box", "guest-box").await;
    let files = tempfile::tempdir().unwrap();
    let base = omgui_util::fs::canonicalize(files.path()).unwrap();
    let share = base.join("share");
    std::fs::create_dir_all(share.join("docs")).unwrap();
    std::fs::write(base.join("secret.txt"), "outside").unwrap();
    let big: Vec<u8> = (0..1_300_000u32).map(|i| (i % 251) as u8).collect();
    std::fs::write(share.join("docs/big.bin"), &big).unwrap();
    std::fs::write(share.join("notes.txt"), "hello").unwrap();
    let folder = share.to_str().unwrap().to_owned();
    let (owner_key, g) = (owner.node.key().to_string(), &guest.node);
    assert!(matches!(g.list_folder(&owner_key, &folder, "").await, Err(e) if e.code == Errc::Rejected));

    let id = grant(&owner.node, g, Resource::Folder { path: folder.clone() }, Action::Read).await;
    eventually("the folder grant at the guest", || !g.shared_folders().is_empty()).await;
    assert_eq!(g.shared_folders(), [omgui_p2p::SharedFolder { peer: owner.node.key(), path: folder.clone(), can_write: false }]);
    let entries = g.list_folder(&owner_key, &folder, "").await.unwrap();
    assert_eq!(entries.iter().map(|e| (e.name.as_str(), e.dir)).collect::<Vec<_>>(), [("docs", true), ("notes.txt", false)]);
    assert_eq!(g.read_folder_file(&owner_key, &folder, "docs/big.bin").await.unwrap(), big);
    assert_eq!(g.list_folder(&owner_key, &format!("{folder}/docs"), "").await.unwrap()[0].size, big.len() as u64);
    for escape in ["../secret.txt", "/etc/hostname", "docs/../../secret.txt"] {
        assert!(g.read_folder_file(&owner_key, &folder, escape).await.is_err(), "{escape}");
    }
    assert!(g.list_folder(&owner_key, base.to_str().unwrap(), "").await.is_err(), "the folder above");
    let write = g.write_folder_file(&owner_key, &folder, "notes.txt", b"changed").await;
    assert!(matches!(&write, Err(e) if e.code == Errc::Rejected && e.msg.contains("no grant")), "{write:?}");

    grant(&owner.node, g, Resource::Folder { path: folder.clone() }, Action::Write).await;
    eventually("the write grant at the guest", || g.shared_folders().first().is_some_and(|f| f.can_write)).await;
    g.write_folder_file(&owner_key, &folder, "docs/copy.bin", &big).await.unwrap();
    assert_eq!(std::fs::read(share.join("docs/copy.bin")).unwrap(), big);
    g.write_folder_file(&owner_key, &folder, "empty.txt", b"").await.unwrap();
    assert_eq!(std::fs::read(share.join("empty.txt")).unwrap(), b"");
    g.write_folder_file(&owner_key, &folder, "notes.txt", b"updated").await.unwrap();
    assert_eq!(std::fs::read(share.join("notes.txt")).unwrap(), b"updated");
    #[cfg(unix)]
    {
        std::os::unix::fs::symlink("notes.txt", share.join("link.txt")).unwrap();
        assert!(g.write_folder_file(&owner_key, &folder, "link.txt", b"changed").await.is_err());
        assert_eq!(std::fs::read(share.join("notes.txt")).unwrap(), b"updated");
        assert!(std::fs::symlink_metadata(share.join("link.txt")).unwrap().file_type().is_symlink());
    }
    assert!(g.write_folder_file(&owner_key, &folder, "../escaped.txt", b"x").await.is_err());
    assert!(!base.join("escaped.txt").exists());
    assert!(owner.node.resources().iter().any(|(resource, label)| *resource == Resource::Folder { path: folder.clone() } && *label == format!("Folder {folder}")));

    owner.node.revoke_grant(&id).await.unwrap();
    assert!(g.list_folder(&owner_key, &folder, "").await.is_ok());
    for id in given(&owner.node) {
        owner.node.revoke_grant(&id).await.unwrap();
    }
    assert!(g.list_folder(&owner_key, &folder, "").await.is_err());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_routes_reports_and_first_decisions_only_to_their_audience() {
    use omgui_p2p::{AgentDecision, AgentDelivery, AgentDisposition, AgentReply as R, AgentReport, AgentRequest as Q, AgentSubmission, DeliveryBody as D, ReportBody as E};

    let (owner, sender) = pair("agent", "submitter").await;
    let (runner_a, runner_b, viewer) = tokio::join!(peer("runner A"), peer("runner B"), peer("reader"));
    let (host, sender, a, b, viewer) = (&owner.node, &sender.node, &runner_a.node, &runner_b.node, &viewer.node);
    let agent = host.key();
    for holder in [a, b, viewer] { meet(host, holder).await; }
    assert!(sender.peers().iter().any(|p| p.key == agent && p.protocols.iter().any(|p| p == "omp/agent/1")));
    grant(host, sender, Resource::Session { id: "shared".into() }, Action::Drive).await;
    assert_eq!(sender.agent_call(agent, Q::Connect).await.unwrap_err().code, Errc::PermissionDenied);
    let submit_right = grant(host, sender, Resource::PersonalAgent, Action::Submit).await;
    let read_right = grant(host, viewer, Resource::PersonalAgent, Action::Read).await;
    assert_eq!(sender.agent_call(agent, Q::Connect).await.unwrap(), R::Connected(vec![Action::Submit]));
    let submission = AgentSubmission::new("summarize");
    let R::Receipt(receipt) = sender.agent_call(agent, submission.clone().into()).await.unwrap() else { panic!("expected receipt") };
    let run = &receipt.run_id;
    assert_eq!(receipt.submission_id, submission.submission_id);
    assert_eq!(host.assign_agent_run(run, sender.key()).unwrap_err().code, Errc::PermissionDenied);
    grant(host, a, Resource::PersonalAgent, Action::Run).await;
    let run_b_right = grant(host, b, Resource::PersonalAgent, Action::Run).await;
    let attempt = host.assign_agent_run(run, a.key()).unwrap();
    assert_eq!(host.assign_agent_run(run, a.key()).unwrap(), attempt);
    assert_eq!(host.assign_agent_run(run, b.key()).unwrap_err().code, Errc::Conflict);

    let delivery = |reply| match reply {
        R::Delivery(d) => { assert_eq!((&d.run_id, &d.attempt_id), (run, &attempt)); d }
        other => panic!("expected addressed delivery, got {other:?}"),
    };
    let poll = |after| Q::Poll { after };
    let read = |after| Q::Read { run_id: run.clone(), after };
    let report = |event: &str, body| Q::Report { run_id: run.clone(), attempt_id: attempt.clone(), event_id: event.into(), body };
    let decide = |id: &str, allow| Q::Decide { run_id: run.clone(), decision_id: id.into(), allow };
    let assignment = delivery(a.agent_call(agent, poll(0)).await.unwrap());
    assert_eq!(assignment.body, Some(D::Assignment(submission.text.clone())));
    assert_eq!(a.agent_call(agent, poll(0)).await.unwrap(), R::Delivery(assignment.clone()));
    assert_eq!(b.agent_call(agent, poll(0)).await.unwrap(), R::Empty);
    assert_eq!(viewer.agent_call(agent, read(0)).await.unwrap(), R::Empty, "assignments are not client updates");
    assert_eq!(viewer.agent_call(agent, poll(0)).await.unwrap_err().code, Errc::PermissionDenied);
    let progress = E::Progress("indexed".into());
    let update = report("p", progress.clone());
    assert_eq!(b.agent_call(agent, update.clone()).await.unwrap_err().code, Errc::PermissionDenied);
    let wrong_attempt = Q::Report { run_id: run.clone(), attempt_id: "other".into(), event_id: "p".into(), body: progress.clone() };
    assert_eq!(a.agent_call(agent, wrong_attempt).await.unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(a.agent_call(agent, update.clone()).await.unwrap(), R::Recorded);
    assert_eq!(a.agent_call(agent, update.clone()).await.unwrap(), R::Recorded);
    assert_eq!(b.agent_call(agent, update).await.unwrap_err().code, Errc::PermissionDenied, "replays also require the exact runner");
    assert_eq!(a.agent_call(agent, report("p", E::Result("different".into()))).await.unwrap_err().code, Errc::Conflict);
    let event = |d: AgentDelivery, id: &str, body| {
        assert_eq!(d.body, Some(D::Report(AgentReport { event_id: id.into(), body: Some(body), checkpoint: None })));
        d.cursor
    };
    let first = delivery(viewer.agent_call(agent, read(0)).await.unwrap());
    assert_eq!(viewer.agent_call(agent, read(0)).await.unwrap(), R::Delivery(first.clone()));
    let after_progress = event(first, "p", progress);
    assert_eq!(viewer.agent_call(agent, read(after_progress)).await.unwrap(), R::Empty);
    assert_eq!(sender.agent_call(agent, read(0)).await.unwrap_err().code, Errc::PermissionDenied);

    let decision = AgentDecision { decision_id: "publish".into(), action: "save".into(), destination: "notes".into(), inputs: "summary".into(), expires_ms: now_ms() + 60_000 };
    let body = E::DecisionRequested(decision.clone());
    assert_eq!(a.agent_call(agent, report("ask", body.clone())).await.unwrap(), R::Recorded);
    let changed = AgentDecision { destination: "elsewhere".into(), ..decision.clone() };
    assert_eq!(a.agent_call(agent, report("new-event", E::DecisionRequested(changed))).await.unwrap_err().code, Errc::Conflict);
    let after_request = event(delivery(viewer.agent_call(agent, read(after_progress)).await.unwrap()), "ask", body);
    assert_eq!(viewer.agent_call(agent, read(after_request)).await.unwrap(), R::Empty);
    for unauthorized in [sender, viewer, a] {
        assert_eq!(unauthorized.agent_call(agent, decide("publish", true)).await.unwrap_err().code, Errc::PermissionDenied);
    }
    let approve_right = grant(host, viewer, Resource::PersonalAgent, Action::Approve).await;
    assert_eq!(viewer.agent_call(agent, Q::Connect).await.unwrap(), R::Connected(vec![Action::Read, Action::Approve]));
    let saved = AgentDisposition { decision_id: "publish".into(), allow: true };
    for answer in [true, true, false] {
        assert_eq!(viewer.agent_call(agent, decide("publish", answer)).await.unwrap(), R::Decided(saved.clone()));
    }
    let response = delivery(a.agent_call(agent, poll(assignment.cursor)).await.unwrap());
    assert_eq!(response.body, Some(D::Decision(saved)));
    assert_eq!(a.agent_call(agent, poll(response.cursor)).await.unwrap(), R::Empty);
    assert_eq!(b.agent_call(agent, poll(0)).await.unwrap(), R::Empty);
    assert_eq!(viewer.agent_call(agent, read(after_request)).await.unwrap(), R::Empty, "the disposition is runner-only");
    assert_eq!(viewer.agent_call(agent, decide("absent", false)).await.unwrap_err().code, Errc::NotFound);
    let expired = E::DecisionRequested(AgentDecision { decision_id: "late".into(), expires_ms: now_ms() - 1, ..decision });
    assert_eq!(a.agent_call(agent, report("ask-late", expired.clone())).await.unwrap(), R::Recorded);
    assert_eq!(viewer.agent_call(agent, decide("late", false)).await.unwrap_err().code, Errc::Conflict);
    assert_eq!(a.agent_call(agent, poll(response.cursor)).await.unwrap(), R::Empty);
    let after_expired = event(delivery(viewer.agent_call(agent, read(after_request)).await.unwrap()), "ask-late", expired);
    let result = E::Result("summary ready".into());
    assert_eq!(a.agent_call(agent, report("end", result.clone())).await.unwrap(), R::Recorded);
    event(delivery(viewer.agent_call(agent, read(after_expired)).await.unwrap()), "end", result);

    grant(host, b, Resource::PersonalAgent, Action::Submit).await;
    let independent = Q::Submit { submission_id: submission.submission_id.clone(), text: "from the other holder".into() };
    let (one, two) = tokio::join!(b.agent_call(agent, independent.clone()), b.agent_call(agent, independent));
    let R::Receipt(other) = one.unwrap() else { panic!("missing independent receipt") };
    assert_ne!(other.run_id, *run);
    assert_eq!(two.unwrap(), R::Receipt(other));

    for right in [submit_right, read_right, approve_right, run_b_right] { host.revoke_grant(&right).await.unwrap(); }
    assert_eq!(sender.agent_call(agent, submission.into()).await.unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(viewer.agent_call(agent, read(0)).await.unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(viewer.agent_call(agent, decide("publish", true)).await.unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(host.assign_agent_run(run, b.key()).unwrap_err().code, Errc::PermissionDenied);
    tokio::join!(host.stop(), sender.stop(), a.stop(), b.stop(), viewer.stop());
}
