use super::{Process, Role, cmd, grant_history, meet};
use ring::digest::{SHA256, digest};
use serde_json::json;

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn maestro_recovery_writers_converge_with_authority_process_offline() {
    let root = tempfile::tempdir().unwrap();
    let (mut host, mut a, mut b) = tokio::join!(Process::launch(root.path(), Role::Agent, None),
        Process::launch(root.path(), Role::A, None), Process::launch(root.path(), Role::B, None));
    let host_key = host.key;
    let (authority, left, right) = (host_key.to_string(), a.key.to_string(), b.key.to_string());
    meet(&mut host, &mut a).await;
    meet(&mut host, &mut b).await;
    meet(&mut a, &mut b).await;
    let tree = cmd(&mut host, json!(["tree-create"])).await.as_str().unwrap().to_owned();
    for writer in [&left, &right] { cmd(&mut host, json!(["tree-writer", authority, tree, writer])).await; }
    grant_history(&mut a, host_key, &tree, b.key).await;
    grant_history(&mut b, host_key, &tree, a.key).await;
    let pull = |key: &str| json!(["tree-sync", authority, tree, key]);
    let base = cmd(&mut a, pull(&authority)).await;
    assert_eq!(cmd(&mut b, pull(&authority)).await, base);
    host.kill().await;
    // Each editor commits with its transport stopped. Reconnecting exchanges authority-signed
    // writer credentials directly between the two holders; no central process can vouch for a tip.
    tokio::join!(cmd(&mut a, json!(["cut"])), cmd(&mut b, json!(["cut"])));
    for (writer, bytes) in [(&mut a, "left"), (&mut b, "right")] {
        cmd(writer, json!(["tree-edit", authority, tree, base["head"], "draft.txt", bytes])).await;
    }
    let (aa, bb) = tokio::join!(cmd(&mut a, json!(["reconnect"])), cmd(&mut b, json!(["reconnect"])));
    cmd(&mut a, json!(["meet", right, bb])).await;
    cmd(&mut b, json!(["meet", left, aa])).await;
    let merged = cmd(&mut b, pull(&left)).await;
    let mut hashes = ["left", "right"].map(|s| digest(&SHA256, s.as_bytes()).as_ref().to_vec());
    hashes.sort();
    assert_eq!(merged["files"], json!([["draft.txt", hashes]]));
    assert_eq!(cmd(&mut a, pull(&right)).await, merged);
    assert_eq!(cmd(&mut b, pull(&left)).await, merged);
    tokio::join!(a.kill(), b.kill());
}
