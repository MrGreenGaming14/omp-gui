use super::*;
use crate::auth::Refuse;
use crate::history::model::MAX_PART;
use crate::{Endpoint, NodeConfig};
use omgui_bus::{JournalOptions, Store};
use omgui_session::library::Library;
use omgui_trust::{GrantId, GrantStore, KeySource, NodeIdentity, Resource, Scope};
use std::path::Path;

const ID: &str = "0123456789abcdef0123456789abcdef";
const OTHER: &str = "00000000000000000000000000000000";

async fn device(dir: &Path, seed: u8) -> Node {
    let identity = NodeIdentity::from_secret_bytes(&[seed; 32]);
    let mut config = NodeConfig::new(dir.join("node"), format!("node-{seed}"), "test");
    config.bind = ([127, 0, 0, 1], 0).into();
    config.mdns = false;
    config.tailscale = None;
    config.presence_interval = Duration::from_secs(3600);
    let sessions = Store::new(dir.join("sessions"), JournalOptions::default()).unwrap();
    let library = Library::new(sessions, identity.public_key().into(), Arc::new(Refuse));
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

async fn grant(host: &Node, holder: &Node, action: Action) -> GrantId {
    let permission = Scope::new(Resource::PersonalAgent, [action]).unwrap();
    host.issue_grant(&holder.key().to_string(), vec![permission], None, false).await.unwrap()
}

fn file(name: &str, data: Vec<u8>) -> HistoryEntry {
    HistoryEntry { kind: EntryKind::Input, name: name.into(), data }
}

fn begin(id: &str, manifest: Vec<u8>) -> Body {
    let commit = digest(Part::Commit, &manifest).to_vec();
    Body::Begin(Begin { submission_id: id.into(), commit, manifest })
}

fn crafted(run: &HistoryRun, parent: Option<HistoryHash>, entries: Vec<HistoryEntry>) -> Vec<u8> {
    let checkpoint = Checkpoint {
        attempt_id: ATTEMPT.into(), adapter_version: ADAPTER.into(), next_step: NEXT.into(),
        completed_actions: Vec::new(), pending_decisions: Vec::new(), entries,
    };
    Manifest::build(run, parent, &checkpoint, |data| Ok(digest(Part::Chunk, data))).unwrap().bytes()
}

async fn finish(upload: &mut Upload, client: &Node) -> Result<()> {
    let Body::Finished(status) = receive(&mut upload.stream, client.key()).await? else { panic!("expected finished upload") };
    Status::try_from(status).unwrap().into_result()
}

async fn request(upload: &mut Upload, client: &Node) -> HistoryHash {
    let Body::Need(key) = receive(&mut upload.stream, client.key()).await.unwrap() else { panic!("expected chunk request") };
    hash(&key).unwrap()
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_attachments_bound_portable_names_sizes_and_manifest_shape() {
    let dirs = [(); 2].map(|_| tempfile::tempdir().unwrap());
    let (host, client) = tokio::join!(device(dirs[0].path(), 31), device(dirs[1].path(), 32));
    let agent = host.key();
    let run = scope(agent, client.key(), ID).unwrap();
    let five = || (0..=MAX_FILES).map(|i| file(&format!("{i}.txt"), Vec::new())).collect::<Vec<_>>();
    for bad in [
        Vec::new(), five(), vec![file("dir/file.txt", vec![1])], vec![file("CON.txt", vec![1])],
        vec![file("Report", vec![1]), file("report", vec![2])], vec![file("big", vec![0; MAX_FILE_BYTES + 1])],
    ] {
        assert_eq!(snapshot(&client, agent, ID, bad).unwrap_err().code, Errc::InvalidArgument);
    }
    assert_eq!(snapshot(&client, agent, &ID.to_uppercase(), vec![file("valid", vec![])]).unwrap_err().code, Errc::InvalidArgument);
    assert_eq!(client.history_tip(&run).unwrap(), None);

    meet(&host, &client).await;
    grant(&host, &client, Action::Submit).await;
    let wrong_kind = HistoryEntry { kind: EntryKind::Result, ..file("result.txt", vec![1]) };
    for (parent, entries) in [
        (Some([1; 32]), vec![file("input.txt", vec![1])]),
        (None, vec![wrong_kind]), (None, five()), (None, vec![file("dir/input.txt", vec![1])]),
    ] {
        let manifest = crafted(&run, parent, entries);
        let commit = digest(Part::Commit, &manifest);
        let mut upload = Upload::open(&client, agent).await.unwrap();
        send(&mut upload.stream, agent, begin(ID, manifest)).await.unwrap();
        assert_eq!(finish(&mut upload, &client).await.unwrap_err().code, Errc::Protocol);
        assert!(host.0.history.part(&run, Part::Commit, commit).unwrap().is_none());
    }
    let files = || vec![file("a.txt", vec![1, 2]), file("b.txt", vec![])];
    let commit = snapshot(&client, agent, ID, files()).unwrap();
    let mut reversed = files();
    reversed.reverse();
    assert_eq!(snapshot(&client, agent, ID, reversed).unwrap(), commit);
    assert_eq!(snapshot(&client, agent, ID, vec![file("a.txt", vec![3])]).unwrap_err().code, Errc::Conflict);
    tokio::join!(host.stop(), client.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_attachments_check_holder_recipient_and_revocation_before_staging() {
    let dirs = [(); 3].map(|_| tempfile::tempdir().unwrap());
    let (host, client, other) = tokio::join!(device(dirs[0].path(), 33), device(dirs[1].path(), 34), device(dirs[2].path(), 35));
    let agent = host.key();
    let run = scope(agent, client.key(), ID).unwrap();
    meet(&host, &client).await;
    meet(&host, &other).await;
    grant(&host, &other, Action::Run).await;
    let right = grant(&host, &client, Action::Submit).await;
    let data = vec![7, 8, 9];
    let commit = snapshot(&client, agent, ID, vec![file("input.txt", data.clone())]).unwrap();
    let manifest = client.0.history.offer(&run, Part::Commit, commit).unwrap();
    let other_commit = snapshot(&other, agent, ID, vec![file("input.txt", vec![5])]).unwrap();
    assert_eq!(upload(&other, agent, ID, other_commit).await.unwrap_err().code, Errc::PermissionDenied);

    let mut spoof = Upload::open(&client, agent).await.unwrap();
    send(&mut spoof.stream, other.key(), begin(ID, manifest.clone())).await.unwrap();
    assert_eq!(finish(&mut spoof, &client).await.unwrap_err().code, Errc::Protocol);
    assert_eq!(host.history_tip(&run).unwrap(), None);
    assert!(host.0.history.part(&run, Part::Commit, commit).unwrap().is_none());

    grant(&host, &other, Action::Submit).await;
    let mut spoof = Upload::open(&other, agent).await.unwrap();
    send(&mut spoof.stream, agent, begin(ID, manifest.clone())).await.unwrap();
    assert_eq!(finish(&mut spoof, &other).await.unwrap_err().code, Errc::Corrupt);
    assert!(host.0.history.part(&scope(agent, other.key(), ID).unwrap(), Part::Commit, commit).unwrap().is_none());

    let mut started = Upload::open(&client, agent).await.unwrap();
    send(&mut started.stream, agent, begin(ID, manifest)).await.unwrap();
    let hash = request(&mut started, &client).await;
    host.revoke_grant(&right).await.unwrap();
    send(&mut started.stream, agent, Body::Chunk(data)).await.unwrap();
    assert_eq!(finish(&mut started, &client).await.unwrap_err().code, Errc::PermissionDenied);
    assert!(host.0.history.part(&run, Part::Chunk, hash).unwrap().is_none());
    assert_eq!(verified(&host, client.key(), ID, commit).unwrap_err().code, Errc::NotFound);
    tokio::join!(host.stop(), client.stop(), other.stop());
}

#[tokio::test(flavor = "multi_thread", worker_threads = 4)]
async fn maestro_attachments_resume_after_reopen_and_keep_the_first_root() {
    let dirs = [(); 2].map(|_| tempfile::tempdir().unwrap());
    let (host, client) = tokio::join!(device(dirs[0].path(), 36), device(dirs[1].path(), 37));
    let agent = host.key();
    let run = scope(agent, client.key(), ID).unwrap();
    meet(&host, &client).await;
    grant(&host, &client, Action::Submit).await;
    let commit = snapshot(&client, agent, ID, vec![file("input.bin", vec![3; MAX_PART + 2])]).unwrap();
    let manifest = client.0.history.offer(&run, Part::Commit, commit).unwrap();
    let mut first = Upload::open(&client, agent).await.unwrap();
    send(&mut first.stream, agent, begin(ID, manifest.clone())).await.unwrap();
    let staged = request(&mut first, &client).await;
    let bytes = client.0.history.offer(&run, Part::Chunk, staged).unwrap();
    // A bad frame of the correct length must neither stage bytes nor publish the root.
    send(&mut first.stream, agent, Body::Chunk(vec![4; bytes.len()])).await.unwrap();
    assert_eq!(finish(&mut first, &client).await.unwrap_err().code, Errc::Corrupt);
    assert!(host.0.history.part(&run, Part::Chunk, staged).unwrap().is_none());
    drop(first);

    let mut first = Upload::open(&client, agent).await.unwrap();
    send(&mut first.stream, agent, begin(ID, manifest.clone())).await.unwrap();
    assert_eq!(request(&mut first, &client).await, staged);
    send(&mut first.stream, agent, Body::Chunk(bytes)).await.unwrap();
    let missing = request(&mut first, &client).await;
    assert_ne!(missing, staged);
    drop(first);
    assert_eq!(verified(&host, client.key(), ID, commit).unwrap_err().code, Errc::NotFound);
    host.stop().await;
    drop(host);

    let host = device(dirs[0].path(), 36).await;
    meet(&host, &client).await;
    let changed = crafted(&run, None, vec![file("input.bin", vec![9])]);
    let mut divergent = Upload::open(&client, agent).await.unwrap();
    send(&mut divergent.stream, agent, begin(ID, changed)).await.unwrap();
    assert_eq!(finish(&mut divergent, &client).await.unwrap_err().code, Errc::Conflict);
    drop(divergent);

    let mut retry = Upload::open(&client, agent).await.unwrap();
    send(&mut retry.stream, agent, begin(ID, manifest)).await.unwrap();
    assert_eq!(request(&mut retry, &client).await, missing);
    let bytes = client.0.history.offer(&run, Part::Chunk, missing).unwrap();
    send(&mut retry.stream, agent, Body::Chunk(bytes)).await.unwrap();
    finish(&mut retry, &client).await.unwrap();
    drop(retry);

    upload(&client, agent, ID, commit).await.unwrap();
    let pin = verified(&host, client.key(), ID, commit).unwrap();
    assert_eq!(pin.run_id, run.run_id);
    assert_eq!(pin.commit, commit);
    assert_eq!(pin.source.as_slice(), agent.as_bytes());
    assert_eq!(host.restore_history(&run, commit).unwrap().entries, vec![file("input.bin", vec![3; MAX_PART + 2])]);
    assert_eq!(verified(&host, client.key(), OTHER, commit).unwrap_err().code, Errc::NotFound);
    tokio::join!(host.stop(), client.stop());
}
