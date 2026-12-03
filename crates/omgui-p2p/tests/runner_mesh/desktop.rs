use std::fs;
use std::time::Duration;

use omgui_p2p::{AgentDelivery, AgentReceipt, DeliveryBody, ReportBody, RunPhase, RunState};
use serde_json::json;
use tokio::time::timeout;

use super::commands::{MODEL, text, wire};
use super::conversation::{ARTIFACT, DECISION, sha256};
use super::process::{Process, Role};
use super::{cmd, grant, grant_history, meet, status, DENY, OFFLINE, RENDER};

const INPUT: &[u8] = b"Maestro pinned bytes: alpha-534\n";
const OUTPUT: &[u8] = b"MAESTRO PINNED BYTES: ALPHA-534\n";
const MESSAGE: &str = "Summarize and publish the pinned intake.";

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn maestro_desktop_workflow() {
    timeout(Duration::from_secs(40), scenario()).await.expect("desktop workflow exceeded its deadline");
}

async fn scenario() {
    let root = tempfile::tempdir().unwrap();
    let data = fs::canonicalize(root.path()).unwrap();
    let dir = data.as_path();
    let (mut authority, mut runner, mut client, mut unassigned) = tokio::join!(
        Process::launch(dir, Role::Agent, None), Process::launch(dir, Role::A, None),
        Process::launch(dir, Role::Client, None), Process::launch(dir, Role::B, None),
    );
    let agent = authority.key;
    let client_key = client.key;
    let agent_key = agent.to_string();
    let client_addr = client.addr;
    let authority_addr = authority.addr;
    meet(&mut authority, &mut runner).await;
    meet(&mut authority, &mut client).await;
    meet(&mut authority, &mut unassigned).await;
    meet(&mut runner, &mut client).await;
    grant(&mut authority, &runner, &["run"]).await;
    grant(&mut authority, &client, &["read", "submit", "approve"]).await;
    grant(&mut authority, &unassigned, &["run"]).await;
    assert_eq!(cmd(&mut client, json!(["client-connect", agent_key])).await, json!(["read", "submit", "approve"]));
    assert_eq!(cmd(&mut runner, json!(["client-connect", agent_key])).await, json!(["run"]));
    assert_eq!(cmd(&mut unassigned, json!(["client-connect", agent_key])).await, json!(["run"]));
    cmd(&mut runner, json!(["configure", agent_key, MODEL, 60 * 60_000, RENDER])).await;
    cmd(&mut authority, json!(["default-spec", RENDER])).await;

    let input = dir.join("intake.txt");
    fs::write(&input, INPUT).unwrap();
    cmd(&mut client, json!(["client-select", agent_key])).await;
    let submission = text(&cmd(&mut client, json!(["client-queue", agent_key, MESSAGE, input])).await).to_owned();
    cmd(&mut client, json!(["client-track", agent_key, submission])).await;
    let queued = cmd(&mut client, json!(["client-outbox", agent_key])).await;
    let pin = queued[0]["input"].as_array().expect("attachment wasn't pinned");
    assert_eq!(pin.len(), 32);
    assert_eq!(queued, json!([{"id": submission, "run": null, "text": MESSAGE, "input": pin}]));

    // A failed transmission keeps the durable submission retryable even after its original file is removed.
    authority.kill().await;
    fs::remove_file(&input).unwrap();
    let deliver = json!(["client-deliver", agent_key, submission]);
    client.request(deliver.clone()).await.error(OFFLINE);
    assert_eq!(cmd(&mut client, json!(["client-outbox", agent_key])).await, queued);
    let authority = Process::launch(dir, Role::Agent, Some(authority_addr)).await;
    assert_eq!(authority.key, agent);
    let receipt: AgentReceipt = wire(cmd(&mut client, deliver.clone()).await);
    assert_eq!(receipt.submission_id, submission);
    let run = receipt.run_id;
    let replay: AgentReceipt = wire(cmd(&mut client, json!(["client-replay", agent_key, submission])).await);
    assert_eq!(replay.run_id, run, "retry created a different run at the authority");

    let ready = cmd(&mut runner, json!(["runner-start", agent_key])).await;
    let attempt = text(&ready["attempt_id"]);
    let input_scope = text(&ready["input_scope"]);
    assert_eq!(ready, json!({"run_id": run, "attempt_id": attempt, "input_name": "intake.txt",
        "input_scope": input_scope, "input_pin": pin, "input_sha256": sha256(INPUT), "output_sha256": sha256(OUTPUT)}));
    let read_input = json!(["replicate", agent_key, input_scope, agent_key, pin]);
    unassigned.request(read_input.clone()).await.error(DENY);
    client.request(read_input).await.error(DENY);
    let before: AgentDelivery = wire(cmd(&mut client, json!(["client-read", agent_key, run, 0])).await);
    let Some(DeliveryBody::Report(progress)) = before.body else { panic!("missing pinned input progress"); };
    assert_eq!(progress.body, Some(ReportBody::Progress(format!("Verified pinned input intake.txt (SHA-256 {})", sha256(INPUT)))));
    let read_next = json!(["client-read", agent_key, run, before.cursor]);
    assert!(cmd(&mut client, read_next.clone()).await.is_null(), "a decision appeared before the offline trigger");

    // Physically close the SDK client, then trigger the gated report while that process cannot observe it.
    client.kill().await;
    let request = cmd(&mut runner, json!(["runner-request-decision", agent_key])).await;
    let mut client = Process::launch(dir, Role::Client, Some(client_addr)).await;
    assert_eq!(client.key, client_key);
    assert!(!input.exists());
    assert_eq!(cmd(&mut client, json!(["client-active", agent_key])).await, agent_key);
    assert_eq!(cmd(&mut client, json!(["client-selected", agent_key])).await, submission);
    assert_eq!(cmd(&mut client, json!(["client-outbox", agent_key])).await,
        json!([{"id": submission, "run": run, "text": MESSAGE, "input": pin}]));
    let receipt: AgentReceipt = wire(cmd(&mut client, deliver).await);
    assert_eq!(receipt.run_id, run, "reopening did not retain the accepted run");

    let seen: AgentDelivery = wire(cmd(&mut client, read_next.clone()).await);
    assert_eq!(wire::<AgentDelivery>(cmd(&mut client, read_next).await), seen);
    assert_eq!((&seen.run_id, seen.attempt_id.as_str()), (&run, attempt));
    let Some(DeliveryBody::Report(report)) = seen.body else { panic!("missing offline decision event"); };
    let Some(ReportBody::DecisionRequested(decision)) = report.body else { panic!("expected the actual runner decision"); };
    assert_eq!(request, json!({"id": decision.decision_id, "action": decision.action,
        "destination": decision.destination, "inputs": decision.inputs}));
    assert_eq!(decision.decision_id, DECISION);
    assert_eq!(decision.action, "Publish result");
    assert_eq!(decision.destination, ARTIFACT);
    assert!(decision.inputs.contains(&sha256(INPUT)) && decision.inputs.contains(&sha256(OUTPUT)));
    let decision_state = json!(["client-decision", agent_key, run, DECISION]);
    assert!(cmd(&mut client, decision_state.clone()).await.is_null());
    assert_eq!(status(&mut client, agent, &run).await.phase(), RunPhase::Running);
    assert_eq!(cmd(&mut client, json!(["client-decide", agent_key, run, DECISION, true])).await, true);
    assert_eq!(cmd(&mut client, json!(["client-decide", agent_key, run, DECISION, false])).await, true);
    assert_eq!(cmd(&mut client, decision_state).await, true);

    let finish = cmd(&mut runner, json!(["runner-finish", agent_key])).await;
    assert_eq!(finish["artifact"], json!({"name": ARTIFACT, "size": OUTPUT.len(), "sha256": sha256(OUTPUT)}));
    let completed: RunState = status(&mut client, agent, &run).await;
    assert_eq!(completed.phase(), RunPhase::Completed);
    assert_eq!(completed.attempt_id, attempt);
    assert_eq!(json!(completed.checkpoint), finish["checkpoint"]);

    // The personal-agent grant isn't a general history grant. Issue only the accepted run read on its actual producer.
    let results = json!(["client-results", agent_key, run]);
    client.request(results.clone()).await.error(DENY);
    let runner_key = runner.key;
    let replicate = |run: &str| json!(["replicate", agent_key, run, runner_key.to_string(), finish["checkpoint"]]);
    client.request(replicate(&run)).await.error(DENY);
    grant_history(&mut runner, agent, &run, client_key).await;
    client.request(replicate(&format!("{run}-other"))).await.error(DENY);
    assert_eq!(cmd(&mut client, results.clone()).await, json!([{"name": ARTIFACT, "size": OUTPUT.len(), "saved": null}]));
    let dest = dir.join(ARTIFACT);
    let save = |path: &std::path::Path| json!(["client-save", agent_key, run, ARTIFACT, path]);
    let occupied = dir.join("occupied.txt");
    fs::write(&occupied, b"do not overwrite\n").unwrap();
    client.request(save(&occupied)).await.error(&["AlreadyExists"]);
    assert_eq!(fs::read(&occupied).unwrap(), b"do not overwrite\n");
    assert_eq!(cmd(&mut client, save(&dest)).await, json!(dest));
    assert_eq!(fs::read(&dest).unwrap(), OUTPUT);

    // The saved path is durable, and replay must not publish a second copy at a new destination.
    client.kill().await;
    let mut client = Process::launch(dir, Role::Client, Some(client_addr)).await;
    assert_eq!(client.key, client_key);
    assert_eq!(cmd(&mut client, results).await, json!([{"name": ARTIFACT, "size": OUTPUT.len(), "saved": dest}]));
    let duplicate = dir.join("copy.txt");
    assert_eq!(cmd(&mut client, save(&duplicate)).await, json!(dest));
    assert!(!duplicate.exists());
    assert_eq!(fs::read(&dest).unwrap(), OUTPUT);
    tokio::join!(authority.kill(), runner.kill(), client.kill(), unassigned.kill());
}
