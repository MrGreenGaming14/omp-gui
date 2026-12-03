//! Live #533 release gate: distinct processes, authenticated loopback transports, and durable stores.
//! The stdin control channel drives SDK calls; it never forwards traffic between peers.

#[path = "runner_mesh/commands.rs"]
mod commands;
#[path = "runner_mesh/conversation.rs"]
mod conversation;
#[path = "runner_mesh/desktop.rs"]
mod desktop;
#[path = "runner_mesh/process.rs"]
mod process;
#[path = "runner_mesh/workspace.rs"]
mod workspace;
#[path = "runner_mesh/work.rs"]
mod work;

use std::time::Duration;

use omgui_p2p::{AgentDelivery, DeliveryBody, Handoff, HistoryHash, NodeId, RunPhase, RunState};
use prost::Message;
use serde_json::{Value, json};
use tokio::time::{sleep, timeout};

use commands::{MODEL, text, wire};
use process::{Process, Role};

const DENY: &[&str] = &["PermissionDenied"];
const CONFLICT: &[&str] = &["Conflict"];
const OFFLINE: &[&str] = &["Io", "Closed", "Timeout"];
const ALL_TOOLS: &[&str] = &["render", "review"];
const RENDER: &[&str] = &["render"];
const A_AWAKE: i64 = 60 * 60_000;
const B_AWAKE: i64 = 2 * A_AWAKE;
const LEFT: &str = "left artifact";
const RIGHT: &str = "right artifact";

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
#[ignore = "spawned by maestro_runner_mesh"]
async fn runner_mesh_child() { process::serve().await; }

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn maestro_runner_mesh() {
    timeout(Duration::from_secs(90), scenario()).await.expect("live runner mesh exceeded its deadline");
}

async fn scenario() {
    let root = tempfile::tempdir().unwrap();
    let dir = root.path();
    let (mut host, mut a, mut b, mut client, mut approver) = tokio::join!(
        Process::launch(dir, Role::Agent, None), Process::launch(dir, Role::A, None), Process::launch(dir, Role::B, None),
        Process::launch(dir, Role::Client, None), Process::launch(dir, Role::Approver, None),
    );
    let agent = host.key;
    let a_key = a.key;
    let b_key = b.key;
    assert_ne!(a_key, b_key);
    for peer in [&mut a, &mut b, &mut client, &mut approver] { meet(&mut host, peer).await; }
    meet(&mut a, &mut b).await;
    grant(&mut host, &a, &["run"]).await;
    grant(&mut host, &b, &["run"]).await;
    grant(&mut host, &client, &["read", "submit", "handoff"]).await;
    grant(&mut host, &approver, &["approve"]).await;

    // A lacks the required model; B is discovered and enrolled, but has not opted in.
    configure(&mut a, agent, "wrong-model", A_AWAKE, ALL_TOOLS).await;
    let left = submit(&mut client, agent, LEFT).await;
    waiting(&schedule(&mut host, &left, RENDER, &["notes/left"]).await);
    assert!(poll(&mut a, agent, 0).await.is_none());
    assert!(poll(&mut b, agent, 0).await.is_none());
    configure(&mut a, agent, MODEL, A_AWAKE, ALL_TOOLS).await;
    // No repeat schedule call: the durable waiting run wakes up through the real mesh timer.
    let assigned_a = await_assignment(&mut client, agent, &left).await;
    assert_assigned(&assigned_a, &left, a_key);
    let first_a = assignment(&mut a, agent, 0, &assigned_a).await;
    assert_eq!(poll(&mut a, agent, 0).await, Some(first_a.clone()), "repeat cursor changed the delivery");
    assert!(poll(&mut b, agent, 0).await.is_none());

    let seed = cmd(&mut a, json!(["start", agent.to_string(), &left, &assigned_a.attempt_id, null])).await;
    assert_eq!(cmd(&mut a, try_start(agent, &assigned_a)).await, json!(false), "active attempt re-entered");
    grant_history(&mut a, agent, &left, b_key).await;
    assert_eq!(replicate(&mut b, a_key, agent, &left, &seed).await, json!(assigned_a.attempt_id));
    b.request(try_start(agent, &assigned_a)).await.error(DENY);
    assert_eq!(cmd(&mut b, json!(["starts"])).await, json!([]), "copying a checkpoint started the run");

    // Both runners can take the next task. Pins cost zero on both; B's longer awake time wins
    // before either slot or measured RTT can break the tie.
    configure(&mut b, agent, MODEL, B_AWAKE, ALL_TOOLS).await;
    let right = submit(&mut client, agent, RIGHT).await;
    let assigned_b = schedule(&mut host, &right, RENDER, &["notes/right"]).await;
    assert_assigned(&assigned_b, &right, b_key);
    let first_b = assignment(&mut b, agent, 0, &assigned_b).await;
    cmd(&mut b, json!(["start", agent.to_string(), &right, &assigned_b.attempt_id, null])).await;
    let overlap = submit(&mut client, agent, "overlapping ancestor effect").await;
    let unknown = submit(&mut client, agent, "unspecified effects").await;
    waiting(&schedule(&mut host, &overlap, ALL_TOOLS, &["notes"]).await);
    waiting(&schedule(&mut host, &unknown, ALL_TOOLS, &[]).await);
    assert!(poll(&mut a, agent, first_a.cursor).await.is_none());
    assert!(poll(&mut b, agent, first_b.cursor).await.is_none());
    let online_a = status(&mut client, agent, &left).await;
    let online_b = status(&mut client, agent, &right).await;
    assert_live(&online_a, &assigned_a, true);
    assert_live(&online_b, &assigned_b, true);

    // Both callback processes survive a real cut of all their peer listeners. The controller
    // separately releases their local work after verifying the authority observes them offline.
    tokio::join!(cmd(&mut a, json!(["cut"])), cmd(&mut b, json!(["cut"])));
    let offline_a = status(&mut client, agent, &left).await;
    let offline_b = status(&mut client, agent, &right).await;
    assert_live(&offline_a, &assigned_a, false);
    assert_live(&offline_b, &assigned_b, false);
    assert_eq!((&offline_a.last_step, offline_a.confirmed_ms), (&online_a.last_step, online_a.confirmed_ms));
    assert_eq!((&offline_b.last_step, offline_b.confirmed_ms), (&online_b.last_step, online_b.confirmed_ms));
    let premature = handoff(&assigned_a, b_key, a_key, &seed);
    client.request(handoff_cmd(agent, &premature)).await.error(CONFLICT);
    waiting(&status(&mut client, agent, &overlap).await);
    waiting(&status(&mut client, agent, &unknown).await);
    let (left_done, right_done) = tokio::join!(cmd(&mut a, json!(["finish", false])), cmd(&mut b, json!(["finish", true])));
    assert_offline_artifact(&left_done, b"LEFT ARTIFACT");
    assert_offline_artifact(&right_done, b"RIGHT ARTIFACT");
    let final_a = &left_done["pin"];
    assert_ne!(final_a, &seed, "the stopped pin must not already be stored on B");
    assert_live(&status(&mut client, agent, &left).await, &assigned_a, false);
    assert_live(&status(&mut client, agent, &right).await, &assigned_b, false);

    // The two effect checks above made real bids with the review tool. Withdraw that tool for
    // the rest of the scenario so pending review work cannot take a slot after the cut heals.
    tokio::join!(configure(&mut a, agent, MODEL, A_AWAKE, RENDER), configure(&mut b, agent, MODEL, B_AWAKE, RENDER));
    tokio::join!(reconnect(&mut a), reconnect(&mut b));
    meet(&mut host, &mut a).await;
    meet(&mut host, &mut b).await;
    meet(&mut a, &mut b).await;
    tokio::join!(sync(&mut a, agent, &assigned_a), sync(&mut b, agent, &assigned_b));
    let stopped = status(&mut client, agent, &left).await;
    assert_eq!(stopped.phase, RunPhase::Stopped as i32);
    assert!(!stopped.uncertain);
    assert_eq!(stopped.attempt_id, assigned_a.attempt_id);
    assert_eq!(json!(stopped.checkpoint), *final_a);
    let completed = status(&mut client, agent, &right).await;
    assert_eq!(completed.phase, RunPhase::Completed as i32);
    assert_eq!(completed.attempt_id, assigned_b.attempt_id);
    assert_eq!(json!(completed.checkpoint), right_done["pin"]);
    assert!(poll(&mut a, agent, 0).await.is_none(), "stopped delivery was still live");
    assert!(poll(&mut b, agent, 0).await.is_none(), "completed delivery was still live");

    let request = handoff(&stopped, b_key, a_key, final_a);
    b.request(handoff_cmd(agent, &request)).await.error(DENY);
    approver.request(handoff_cmd(agent, &request)).await.error(DENY);
    let source_addr = a.addr;
    a.kill().await;
    client.request(handoff_cmd(agent, &request)).await.error(CONFLICT);
    assert_eq!(status(&mut client, agent, &left).await.attempt_id, stopped.attempt_id);
    assert!(poll(&mut b, agent, 0).await.is_none());
    b.request(try_start(agent, &stopped)).await.error(DENY);

    // Reopen the source's real store to copy the exact final pin. A stale assignment cannot
    // start there again even after restart; the data can still be replicated legitimately.
    let mut a = Process::launch(dir, Role::A, Some(source_addr)).await;
    assert_eq!(a.key, a_key);
    configure(&mut a, agent, MODEL, A_AWAKE, RENDER).await;
    assert_eq!(cmd(&mut a, try_start(agent, &stopped)).await, json!(false));
    assert_eq!(replicate(&mut b, a_key, agent, &left, final_a).await, json!(stopped.attempt_id));
    let count_a = cmd(&mut a, json!(["starts"])).await;
    assert_eq!(count_a, json!([[&left, &stopped.attempt_id, "fresh", b"LEFT ARTIFACT"]]));
    eprintln!("mesh A worker-start count=1 records={count_a}");
    a.kill().await;

    let grant_id = grant(&mut host, &approver, &["handoff"]).await;
    let (one, two) = tokio::join!(client.request(handoff_cmd(agent, &request)), approver.request(handoff_cmd(agent, &request)));
    let successor: RunState = wire(one.ok());
    let replay: RunState = wire(two.ok());
    assert_assigned(&successor, &left, b_key);
    assert_ne!(successor.attempt_id, stopped.attempt_id);
    assert_eq!(successor.attempt_id, replay.attempt_id, "concurrent approval created two successors");
    let changed = handoff(&stopped, b_key, a_key, &seed);
    client.request(handoff_cmd(agent, &changed)).await.error(CONFLICT);
    cmd(&mut host, json!(["revoke", grant_id])).await;
    approver.request(handoff_cmd(agent, &request)).await.error(DENY);
    let resumed = assignment(&mut b, agent, 0, &successor).await;
    let Some(DeliveryBody::Managed(managed)) = &resumed.body else { unreachable!() };
    let pin = managed.resume.as_ref().unwrap();
    assert_eq!(pin.attempt_id, stopped.attempt_id);
    assert_eq!(json!(pin.checkpoint), *final_a);
    assert_eq!(poll(&mut b, agent, 0).await, Some(resumed));

    // B has the exact bytes and authenticated assignment, but cannot Begin while the
    // authority is physically down. This failed preflight must not consume its one start.
    let authority_addr = host.addr;
    host.kill().await;
    b.request(try_start(agent, &successor)).await.error(OFFLINE);
    assert_eq!(cmd(&mut b, json!(["starts"])).await, json!([[&right, &assigned_b.attempt_id, "fresh", b"RIGHT ARTIFACT"]]));
    let mut host = Process::launch(dir, Role::Agent, Some(authority_addr)).await;
    assert_eq!(host.key, agent);
    assert_eq!(status(&mut client, agent, &left).await.attempt_id, successor.attempt_id);
    let replay: RunState = wire(cmd(&mut client, handoff_cmd(agent, &request)).await);
    assert_eq!(replay.attempt_id, successor.attempt_id);
    assert_eq!(cmd(&mut b, json!(["start", agent.to_string(), &left, &successor.attempt_id, final_a])).await, *final_a);
    assert_eq!(cmd(&mut b, try_start(agent, &successor)).await, json!(false));
    let result = cmd(&mut b, json!(["finish", true])).await;
    assert_eq!(result["artifact"], json!(b"LEFT ARTIFACT"));
    assert_ne!(result["pin"], *final_a);
    assert_eq!(cmd(&mut b, try_start(agent, &successor)).await, json!(false));
    assert!(poll(&mut b, agent, 0).await.is_none());
    let state = status(&mut client, agent, &left).await;
    assert_eq!(state.phase, RunPhase::Completed as i32);
    assert_eq!(state.attempt_id, successor.attempt_id);
    assert_eq!(json!(state.checkpoint), result["pin"]);
    let replay: RunState = wire(cmd(&mut client, handoff_cmd(agent, &request)).await);
    assert_eq!(replay.attempt_id, successor.attempt_id);
    let count_b = cmd(&mut b, json!(["starts"])).await;
    let mut expected = vec![(&right, &assigned_b.attempt_id, "fresh", Some(b"RIGHT ARTIFACT".as_slice())),
        (&left, &successor.attempt_id, "resume", None)];
    expected.sort_unstable();
    assert_eq!(count_b, json!(expected), "resuming must not re-render or run twice");
    eprintln!("mesh B worker-start count=2 records={count_b}");

    meet(&mut b, &mut client).await;
    grant_history(&mut b, agent, &left, client.key).await;
    assert_eq!(replicate(&mut client, b_key, agent, &left, &result["pin"]).await, json!(successor.attempt_id));
    assert_eq!(cmd(&mut client, json!(["restore-result", agent.to_string(), &left, &result["pin"]])).await, json!(b"LEFT ARTIFACT"));
    waiting(&status(&mut client, agent, &overlap).await);
    waiting(&status(&mut client, agent, &unknown).await);

    // The host may opt into planning unclassified submissions without a per-run host call.
    cmd(&mut host, json!(["default-spec", RENDER])).await;
    let automatic_run = submit(&mut client, agent, "classify later").await;
    cmd(&mut host, json!(["default-spec", null])).await;
    let automatic = await_assignment(&mut client, agent, &automatic_run).await;
    assert_assigned(&automatic, &automatic_run, b_key);
    let delivery = assignment(&mut b, agent, 0, &automatic).await;
    let Some(DeliveryBody::Managed(managed)) = delivery.body else { unreachable!() };
    assert_eq!(managed.text, "classify later");
    assert!(managed.spec.unwrap().effects.is_empty(), "unclassified work must stay exclusive");
    // Explicitly reap the remaining children on success; kill-on-drop also covers panic and deadline.
    tokio::join!(host.kill(), b.kill(), client.kill(), approver.kill());
}

async fn cmd(peer: &mut Process, command: Value) -> Value { peer.request(command).await.ok() }

async fn meet(a: &mut Process, b: &mut Process) {
    let a_knows_b = json!(["meet", b.key.to_string(), b.addr.to_string()]);
    let b_knows_a = json!(["meet", a.key.to_string(), a.addr.to_string()]);
    tokio::join!(cmd(a, a_knows_b), cmd(b, b_knows_a));
}

async fn reconnect(peer: &mut Process) { peer.addr = text(&cmd(peer, json!(["reconnect"])).await).parse().unwrap(); }

async fn grant(host: &mut Process, holder: &Process, actions: &[&str]) -> Value {
    cmd(host, json!(["grant", holder.key.to_string(), actions])).await
}

async fn grant_history(source: &mut Process, agent: NodeId, run: &str, reader: NodeId) {
    cmd(source, json!(["grant-history", agent.to_string(), run, reader.to_string()])).await;
}

async fn configure(runner: &mut Process, agent: NodeId, model: &str, awake_ms: i64, tools: &[&str]) {
    cmd(runner, json!(["configure", agent.to_string(), model, awake_ms, tools])).await;
}

async fn submit(client: &mut Process, agent: NodeId, text: &str) -> String {
    serde_json::from_value(cmd(client, json!(["submit", agent.to_string(), text])).await).unwrap()
}

async fn schedule(host: &mut Process, run: &str, tools: &[&str], effects: &[&str]) -> RunState {
    wire(cmd(host, json!(["schedule", run, tools, effects])).await)
}

async fn status(client: &mut Process, agent: NodeId, run: &str) -> RunState {
    wire(cmd(client, json!(["status", agent.to_string(), run])).await)
}

async fn await_assignment(client: &mut Process, agent: NodeId, run: &str) -> RunState {
    timeout(Duration::from_secs(10), async {
        loop {
            let state = status(client, agent, run).await;
            if state.phase != RunPhase::Waiting as i32 { break state; }
            sleep(Duration::from_millis(80)).await;
        }
    }).await.unwrap_or_else(|_| panic!("pending run {run} did not wake"))
}

async fn poll(peer: &mut Process, agent: NodeId, cursor: u64) -> Option<AgentDelivery> {
    let response = cmd(peer, json!(["poll", agent.to_string(), cursor])).await;
    (!response.is_null()).then(|| wire(response))
}

async fn assignment(peer: &mut Process, agent: NodeId, cursor: u64, state: &RunState) -> AgentDelivery {
    let delivery = poll(peer, agent, cursor).await.expect("missing assignment");
    assert_eq!((&delivery.run_id, &delivery.attempt_id), (&state.run_id, &state.attempt_id));
    assert!(matches!(&delivery.body, Some(DeliveryBody::Managed(_))));
    delivery
}

async fn replicate(peer: &mut Process, source: NodeId, agent: NodeId, run: &str, hash: &Value) -> Value {
    cmd(peer, json!(["replicate", agent.to_string(), run, source.to_string(), hash])).await
}

async fn sync(peer: &mut Process, agent: NodeId, state: &RunState) {
    cmd(peer, json!(["sync", agent.to_string(), &state.run_id, &state.attempt_id])).await;
}

fn waiting(state: &RunState) {
    assert_eq!(state.phase, RunPhase::Waiting as i32, "{state:?}");
    assert!(state.attempt_id.is_empty());
    assert!(!state.reason.trim().is_empty(), "waiting run must expose a blocker");
    eprintln!("mesh Waiting run={}: {}", state.run_id, state.reason);
}

fn assert_assigned(state: &RunState, run: &str, runner: NodeId) {
    assert_eq!(state.phase, RunPhase::Assigned as i32, "{state:?}");
    assert_eq!(state.run_id, run);
    assert_eq!(state.runner, runner.as_bytes());
    assert!(!state.attempt_id.is_empty());
    eprintln!("mesh Assigned run={run} attempt={} runner={runner}", state.attempt_id);
}

fn assert_live(state: &RunState, assigned: &RunState, reachable: bool) {
    assert_eq!(state.phase, RunPhase::Running as i32, "{state:?}");
    assert_eq!(state.reachable, Some(reachable), "{state:?}");
    assert_eq!((&state.runner, &state.attempt_id), (&assigned.runner, &assigned.attempt_id));
    assert!(state.confirmed_ms > 0, "{state:?}");
    assert_eq!(state.last_step, "ready to render");
    eprintln!("mesh Running run={} attempt={} reachable={reachable}, confirmed_ms={}, last_step={}", state.run_id, state.attempt_id, state.confirmed_ms, state.last_step);
}

fn try_start(agent: NodeId, state: &RunState) -> Value {
    json!(["try-start", agent.to_string(), &state.run_id, &state.attempt_id])
}

fn handoff(stopped: &RunState, target: NodeId, source: NodeId, checkpoint: &Value) -> Handoff {
    Handoff { run_id: stopped.run_id.clone(), previous: stopped.attempt_id.clone(), checkpoint: serde_json::from_value(checkpoint.clone()).unwrap(),
        target: target.as_bytes().to_vec(), source: source.as_bytes().to_vec() }
}

fn handoff_cmd(agent: NodeId, request: &Handoff) -> Value { json!(["handoff", agent.to_string(), request.encode_to_vec()]) }

fn assert_offline_artifact(result: &Value, expected: &[u8]) {
    assert_eq!(result["artifact"], json!(expected));
    let hash: HistoryHash = serde_json::from_value(result["pin"].clone()).unwrap();
    eprintln!("mesh offline artifact={:?} checkpoint={}", std::str::from_utf8(expected).unwrap(), hex(&hash));
}

fn hex(hash: &HistoryHash) -> String { hash.iter().map(|b| format!("{b:02x}")).collect() }
