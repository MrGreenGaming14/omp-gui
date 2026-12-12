use super::*;
use crate::runtime::test_host::{install_local, response, with_workspace};
use crate::session_activity::*;
use crate::session_controls::{session_controls, session_controls_set};
use omgui_contracts_harness::{Capabilities, ModelSwitch};
use omgui_core::{DomWriter, ElementKind, attr};
use omgui_harness::testing::ScriptedAdapter;
use serde_json::json;
use std::sync::Arc;

// Prime the registry's executable cache before replacing the adapters. A settings
// refresh then keeps our scripted providers, including for availability probes.
async fn desktop(dir: &str) -> Application {
    let app = install_local(dir, &omgui_trust::NodeIdentity::generate().unwrap()).await;
    app.config().edit(|config| {
        for entry in HARNESSES.iter().filter(|entry| !entry.traits.server_url) {
            config.harness.executables.insert(entry.id.into(), Path::new(dir).join(entry.id));
        }
    }).unwrap();
    app.refresh_harnesses().unwrap();
    for entry in HARNESSES {
        app.register_adapter(Arc::new(ScriptedAdapter::new(entry.id)), entry.traits.approval_modes);
    }
    app
}

async fn launch(dir: &str) -> String {
    start_session(dir.into(), "codex".into(), dir.into(), None, None).await.unwrap()
}

#[tokio::test]
async fn selected_harness_and_model_survive_reopening_the_session() {
    with_workspace(async |dir| {
        let app = desktop(dir).await;
        let adapter = ScriptedAdapter::new("codex")
            .capabilities(Capabilities::builder().model_switch(ModelSwitch::PerTurn).build())
            .models(&[("local/model", &[])]);
        app.register_adapter(Arc::new(adapter.clone()), &[]);
        harnesses_set_default(dir.into(), "codex".into()).await.unwrap();
        let invalid = harnesses_set_executable(dir.into(), "codex".into(), Some(dir.into())).await.unwrap_err();
        assert_eq!(invalid.status, Status::InvalidArg);
        assert_eq!(response(harnesses_overview(dir.into()).await)["defaultId"], "codex");
        assert_eq!(response(harnesses(dir.into()).await)[0]["id"], "codex");

        let id = launch(dir).await;
        app.close(&id, false).await.unwrap();
        let controls = async || response(session_controls(dir.into(), Some(id.clone()), None, false, None).await);
        let change = json!({"kind":"model", "value":"local/model"});
        session_controls_set(dir.into(), id.clone(), change.to_string()).await.unwrap();
        let pending = controls().await;
        assert_eq!(pending["bound"], false);
        assert_eq!(pending["modelPending"], true);
        assert_eq!(pending["model"], "local/model");
        reconnect_session(dir.into(), id.clone()).await.unwrap();
        assert_eq!(adapter.seen().configs.last().unwrap().model.as_deref(), Some("local/model"));
        let resumed = controls().await;
        assert_eq!(resumed["bound"], true);
        assert_eq!(resumed["modelPending"], false);
    }).await;
}

#[tokio::test]
async fn withdrawing_a_queued_attachment_does_not_answer_or_replay_the_pending_question() {
    with_workspace(async |dir| {
        let app = desktop(dir).await;
        let adapter = ScriptedAdapter::new("codex").with_question();
        app.register_adapter(Arc::new(adapter.clone()), &[]);
        let id = launch(dir).await;
        let chat = async || response(transcript(dir.into(), id.clone()).await);
        let first = send_prompt(dir.into(), id.clone(), "choose".into(), vec![], vec![], None).await.unwrap();
        let SendResult::Settled(outcome) = first else { panic!("first message queued") };
        assert_eq!(outcome.state, "accepted", "{:?}", outcome.message);
        let file = sent_files::RawPromptFile { name: "draft.txt".into(), bytes: b"private draft".to_vec() };
        let queued = send_prompt(dir.into(), id.clone(), "later".into(), vec![], vec![file], None).await.unwrap();
        let SendResult::Queued { sequence, task } = queued else { panic!("sent during a pending decision") };
        let row_id = queued_row_id(sequence);
        let pending = chat().await;
        let row = pending["messages"].as_array().unwrap().last().unwrap();
        assert_eq!(row["id"], row_id);
        assert_eq!(row["files"][0]["name"], "draft.txt");
        assert!(!row.to_string().contains("private draft"));
        withdraw_queued_message(dir.into(), id.clone(), row_id.clone()).await.unwrap();
        assert_eq!(task.await.unwrap().state, "withdrawn");
        assert!(!chat().await["messages"].as_array().unwrap().iter().any(|row| row["id"] == row_id));
        assert!(!std::fs::read_dir(app.data_dir().join("sessions").join(&id)).unwrap()
            .any(|entry| entry.unwrap().file_name().to_string_lossy().starts_with("files-")));

        let decision = pending["decisions"][0]["id"].as_str().unwrap();
        let reply = async || answer(dir.into(), id.clone(), decision.into(), vec!["Blue".into()], None).await;
        reply().await.unwrap();
        assert_eq!(chat().await["decisions"], json!([]));
        assert!(reply().await.unwrap_err().reason.contains("no longer waiting"));
        assert_eq!(adapter.seen().prompts, ["choose"]);
    }).await;
}

#[tokio::test]
async fn sent_image_keys_are_scoped_to_the_owning_journal() {
    with_workspace(async |dir| {
        let _app = desktop(dir).await;
        let id = launch(dir).await;
        let other = launch(dir).await;
        let mut png = std::io::Cursor::new(Vec::new());
        image::RgbaImage::new(1, 1).write_to(&mut png, image::ImageFormat::Png).unwrap();
        let sent = send_prompt(dir.into(), id.clone(), "photo".into(), vec![png.get_ref().clone()], vec![], None).await.unwrap();
        let SendResult::Settled(outcome) = sent else { panic!("unexpected queued image") };
        assert_eq!(outcome.state, "accepted", "{:?}", outcome.message);
        let chat = response(transcript(dir.into(), id.clone()).await);
        let key = chat["messages"][0]["images"][0]["key"].as_str().unwrap();
        let bytes = sent_image(dir.into(), id, key.into()).await.unwrap().unwrap();
        assert_eq!(&bytes[..], png.get_ref());
        assert!(sent_image(dir.into(), other, key.into()).await.unwrap().is_none());
    }).await;
}

#[tokio::test]
async fn turn_ids_cannot_be_used_as_job_handles_or_malformed_branch_points() {
    with_workspace(async |dir| {
        let app = desktop(dir).await;
        let id = launch(dir).await;
        app.send(&id, Prompt { text: "summarize".into(), ..Prompt::default() }).await.unwrap();
        let tree = response(session_tree(dir.into(), id.clone()).await);
        let row = tree["rows"].as_array().unwrap().iter().find(|row| row["kind"] == "turn").unwrap();
        let turn = row["turnNodeId"].as_u64().unwrap();
        let activity = response(session_activity(dir.into(), id.clone()).await);
        assert_eq!(activity["jobs"], json!([]));
        assert!(session_job_stop(dir.into(), id.clone(), turn.to_string()).await.unwrap_err().reason.contains("Job not found"));
        assert!(session_agent_transcript(dir.into(), id.clone(), turn.to_string()).await.unwrap_err().reason.contains("Subagent job not found"));
        assert!(session_agent_transcript_preview(dir.into(), id.clone(), turn.to_string()).await.unwrap_err().reason.contains("Subagent job not found"));
        assert_eq!(session_agent_transcript_preview(dir.into(), id.clone(), format!("0{turn}")).await.unwrap_err().status, Status::InvalidArg);
        assert!(session_agent_detach(dir.into(), id.clone(), turn.to_string()).await.unwrap_err().reason.contains("Subagent not found"));
        let bad = format!("0{turn}");
        assert_eq!(session_tree_fork(dir.into(), id.clone(), bad.clone()).await.unwrap_err().status, Status::InvalidArg);
        assert_eq!(session_tree_rewind(dir.into(), id.clone(), bad).await.unwrap_err().status, Status::InvalidArg);
        assert_eq!(response(session_tree(dir.into(), id.clone()).await), tree);

        let writer = app.library().live(&id).unwrap().writer;
        DomWriter::new(&*writer).insert(omgui_core::NodeId(turn), ElementKind::Usage, [
            (attr::INPUT_TOKENS, 11_i64), (attr::OUTPUT_TOKENS, 3_i64),
        ], "").unwrap();
        let usage = response(session_usage::session_usage(dir.into(), id).await);
        assert_eq!(usage["tokens"], json!({"value": 14.0, "partial": false}));
        assert_eq!(usage["cost"], json!({"value": null, "partial": true}));
    }).await;
}

#[tokio::test]
async fn subagent_transcripts_follow_delegated_sessions_and_recorded_references() {
    with_workspace(async |dir| {
        let missing = session_agent_transcript_preview(dir.into(), "local".into(), "1".into()).await.unwrap_err();
        assert!(missing.reason.contains("Session local doesn't exist"), "{}", missing.reason);
        let app = desktop(dir).await;
        let id = launch(dir).await;
        let child = launch(dir).await;
        app.send(&child, Prompt { text: "old\none\ntwo\r\nthree\nfour\nfive".into(), ..Prompt::default() }).await.unwrap();
        let writer = app.library().live(&id).unwrap().writer;
        let root = writer.with_dom(|dom| dom.root().unwrap().id);
        let job = |attrs: &[(&'static str, &str)]| {
            let attrs = [(attr::KIND, "subagent")].into_iter().chain(attrs.iter().copied());
            DomWriter::new(&*writer).insert(root, ElementKind::Job, attrs.collect::<Vec<_>>(), "").unwrap().0.to_string()
        };
        let delegated = job(&[(attr::DELEGATED_ACCESS, "ask"), (attr::SESSION, &child)]);
        let reference = job(&[(attr::SESSION, &child)]);
        let elsewhere = job(&[(attr::SESSION, "/nowhere/agent.jsonl")]);
        let unshared = job(&[(attr::DELEGATED_ACCESS, "ask")]);
        let unknown = job(&[]);

        let preview = async |node: &str| session_agent_transcript_preview(dir.into(), id.clone(), node.into()).await;
        let tail = response(preview(&delegated).await);
        assert_eq!(tail, json!([{"id":"3", "role":"user", "text":"two\nthree\nfour\nfive"}, {"id":"4", "role":"assistant", "text":"ok"}]));
        assert_eq!(response(preview(&reference).await), tail);
        let full = response(session_agent_transcript(dir.into(), id.clone(), reference.clone()).await);
        assert_eq!(full["transcript"]["messages"][0]["text"], "old\none\ntwo\r\nthree\nfour\nfive");
        assert_eq!(full["transcript"]["working"], false);
        for (node, reason) in [
            (elsewhere, "isn't on this machine"),
            (unshared, "Delegated subagent session is unavailable"),
            (unknown, "No transcript is available"),
        ] {
            let error = preview(&node).await.unwrap_err();
            assert!(error.reason.contains(reason), "{}", error.reason);
        }
    }).await;
}

#[tokio::test]
async fn side_questions_cannot_start_or_cancel_work_in_closed_history() {
    with_workspace(async |dir| {
        let app = desktop(dir).await;
        let id = launch(dir).await;
        app.close(&id, false).await.unwrap();
        let before = response(session_btw(dir.into(), id.clone()).await);
        assert_eq!(before["bound"], false);
        let ask = session_btw_ask(dir.into(), id.clone(), "Still there?".into(), None).await.unwrap_err();
        assert!(ask.reason.contains("Send a message first"));
        let cancel = session_btw_cancel(dir.into(), id.clone(), None).await.unwrap_err();
        assert!(cancel.reason.contains("isn't running"));
        assert_eq!(response(session_btw(dir.into(), id).await), before);
    }).await;
}

#[tokio::test]
async fn jam_snapshot_changes_after_a_post_but_not_a_library_read() {
    with_workspace(async |dir| {
        let app = desktop(dir).await;
        let id = launch(dir).await;
        app.open_jam(&id).unwrap();
        let snapshot = async |known| response(jam_snapshot(dir.into(), id.clone(), known, None, None, None).await);
        let first = snapshot(None).await;
        let revision = first["revision"].as_str().unwrap();
        let list = response(jam_library(dir.into(), id.clone(), json!({"kind":"list"}).to_string()).await);
        assert_eq!(list["names"], json!([]));
        assert!(snapshot(Some(revision.into())).await.is_null());
        let channel = &first["channels"][0]["name"];
        let post = json!({"kind":"post", "channel":channel, "title":"Check", "body":"Review this session"});
        jam_action(dir.into(), id.clone(), post.to_string()).await.unwrap();
        let changed = snapshot(Some(revision.into())).await;
        assert_eq!(changed["posts"][0]["body"], "Review this session");
        assert_ne!(changed["revision"], first["revision"]);
    }).await;
}

#[test]
fn desktop_startup_without_a_workload_manager() {
    // Linux caches the manager for the process lifetime. Keep the failed
    // lookup out of other tests and never start the machine's systemd-run.
    const CHILD: &str = "OMGUI_TEST_NO_MANAGER";
    if cfg!(target_os = "linux") && std::env::var_os(CHILD).is_none() {
        let empty = tempfile::tempdir().unwrap();
        let output = std::process::Command::new(std::env::current_exe().unwrap())
            .args(["--exact", std::thread::current().name().unwrap()])
            .env("PATH", empty.path()).env(CHILD, "1").output().unwrap();
        let stdout = String::from_utf8_lossy(&output.stdout);
        assert!(output.status.success() && stdout.contains("1 passed"), "{stdout}\n{}", String::from_utf8_lossy(&output.stderr));
        return;
    }
    let warning = init_workload();
    if cfg!(target_os = "linux") {
        assert!(warning.unwrap().contains("Linux cgroup protection unavailable"));
    } else {
        assert_eq!(warning, None, "unsupported platforms should not show a startup warning");
    }
    shutdown_workload();
}
