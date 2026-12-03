use super::*;
use crate::agent_store::AgentStore;
use crate::auth::Refuse;
use crate::{EntryKind, HistoryRun, KeySource, NodeConfig};
use omgui_bus::{JournalOptions, Store};
use omgui_session::library::Library;
use omgui_trust::{GrantStore, NodeIdentity};
use std::{fs, path::Path, sync::Arc};

fn key(seed: u8) -> NodeId { NodeId::try_from(NodeIdentity::from_secret_bytes(&[seed; 32]).public_key()).unwrap() }

fn offline_node(dir: &Path) -> Node {
    let id = NodeIdentity::from_secret_bytes(&[1; 32]);
    let config = NodeConfig::new(dir.join("node"), "client", "test");
    let journal = Store::new(dir.join("sessions"), JournalOptions::default()).unwrap();
    let library = Library::new(journal, id.public_key().into(), Arc::new(Refuse));
    let grants = GrantStore::open(&dir.join("grants.sqlite")).unwrap();
    Node::open(config, &id, KeySource::Keychain, Arc::new(library), Arc::new(grants)).unwrap()
}

#[tokio::test]
async fn maestro_client_keeps_original_queued_attachment_after_reopen() {
    let root = tempfile::tempdir().unwrap();
    let node = offline_node(root.path());
    let agent = key(2);
    let source = root.path().join("input.txt");
    fs::write(&source, b"original").unwrap();
    let submission = AgentSubmission { submission_id: "ab".repeat(16), text: "summarize".into() };
    node.queue_client_submission(agent, submission.clone(), vec![source.clone()]).await.unwrap();
    let later = AgentSubmission { submission_id: "02".repeat(16), text: "later".into() };
    node.queue_client_submission(agent, later.clone(), Vec::new()).await.unwrap();
    node.set_active_client_agent(Some(agent)).unwrap();
    node.set_active_client_submission(agent, Some(&submission.submission_id)).unwrap();
    drop(node);

    fs::write(&source, b"modified").unwrap();
    let node = offline_node(root.path());
    assert_eq!(node.active_client_agent().unwrap(), Some(agent));
    assert_eq!(node.active_client_submission(agent).unwrap().as_deref(), Some(submission.submission_id.as_str()));
    let rows = node.client_submissions(agent).unwrap();
    assert_eq!(rows.iter().map(|s| s.submission_id.as_str()).collect::<Vec<_>>(), [submission.submission_id.as_str(), later.submission_id.as_str()]);
    assert!(rows[0].run_id.is_none());
    let pin = rows[0].input.unwrap();
    assert_eq!(node.queue_client_submission(agent, submission.clone(), vec![source]).await.unwrap_err().code, Errc::Conflict);
    assert_eq!(node.queue_client_submission(agent, submission.clone(), Vec::new()).await.unwrap_err().code, Errc::Conflict);
    node.deliver_client_submission(agent, &submission.submission_id).await.unwrap_err();
    let saved = node.client_submissions(agent).unwrap().remove(0);
    assert!(saved.run_id.is_none());
    assert_eq!(saved.input, Some(pin));
    let scope = attachments::scope(agent, node.key(), &saved.submission_id).unwrap();
    let checkpoint = node.restore_history(&scope, pin).unwrap();
    assert_eq!(checkpoint.entries[0].kind, EntryKind::Input);
    assert_eq!(checkpoint.entries[0].data, b"original");
    assert_eq!(checkpoint.entries[0].name, "input.txt");
}

#[test]
fn maestro_client_export_recovers_publication_without_saving_twice() {
    let root = tempfile::tempdir().unwrap();
    let db = root.path().join("agent.sqlite");
    let store = AgentStore::open(&db, key(1)).unwrap();
    let run = HistoryRun { agent: key(2), run_id: "finished".into() };
    let pin = [3; 32];
    let first = root.path().join("original.txt");
    let second = root.path().join("duplicate.txt");
    let output = b"confirmed result";
    let err = store.publish_client_save(&run, pin, "result.txt", || files::new_destination(&first), |stage| files::prepare_result(stage, output), |path, staged| {
        files::publish_result(path, staged, output)?;
        // Stop after actual publication, before the ledger transaction can commit.
        fail(Errc::Cancelled, "test interrupted publication")
    }).unwrap_err();
    assert_eq!(err.code, Errc::Cancelled);
    assert_eq!(fs::read(&first).unwrap(), output);
    assert!(!store.client_saved_paths(&run, pin).unwrap().contains_key("result.txt"));
    drop(store);

    let store = AgentStore::open(&db, key(1)).unwrap();
    let saved = store.publish_client_save(&run, pin, "result.txt", || files::new_destination(&second),
        |stage| files::prepare_result(stage, output),
        |path, staged| files::publish_result(path, staged, output)).unwrap();
    assert_eq!(saved, first.canonicalize().unwrap());
    assert_eq!(store.client_saved_paths(&run, pin).unwrap()["result.txt"], saved);
    fs::remove_file(&saved).unwrap();
    assert_eq!(store.publish_client_save(&run, pin, "result.txt", || files::new_destination(&second),
        |stage| files::prepare_result(stage, output),
        |path, staged| files::publish_result(path, staged, output)).unwrap(), saved);
    assert!(!second.exists());
    assert!(!first.exists(), "the saved ledger is not a request to regenerate a removed file");
}

#[test]
fn maestro_client_export_never_claims_equal_existing_files() {
    let root = tempfile::tempdir().unwrap();
    let store = AgentStore::open(&root.path().join("agent.sqlite"), key(1)).unwrap();
    let run = HistoryRun { agent: key(2), run_id: "finished".into() };
    let pin = [3; 32];
    let target = root.path().join("existing.txt");
    let other = root.path().join("other.txt");
    let output = b"same bytes, different file";
    let err = store.publish_client_save(&run, pin, "result.txt", || files::new_destination(&target), |stage| files::prepare_result(stage, output), |path, staged| {
        // Simulate a competing process winning the destination after reservation.
        fs::write(path, output)?;
        files::publish_result(path, staged, output)
    }).unwrap_err();
    assert_eq!(err.code, Errc::AlreadyExists);
    assert_eq!(fs::read(&target).unwrap(), output);
    let retry = store.publish_client_save(&run, pin, "result.txt", || files::new_destination(&other),
        |stage| files::prepare_result(stage, output),
        |path, staged| files::publish_result(path, staged, output));
    assert_eq!(retry.unwrap_err().code, Errc::AlreadyExists);
    assert!(store.client_saved_path(&run, pin, "result.txt").unwrap().is_none());
    assert!(!other.exists());
}
