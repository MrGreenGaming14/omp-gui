#![cfg(unix)]

use iced::Task;
use omgui_contracts::tools::{CallCtx, ToolOutput};
use omgui_jam::run::{Control, NodeState, Run, RunStatus};
use omgui_ui_core::app::{App, Message};
use omgui_ui_session::{hooks, sessions::StateAccess as _};
use omgui_ui_tools::tools::StateAccess as _;
use serde_json::json;

use crate::app::tests::TestApp;

fn jam() -> (TestApp, String) {
    let mut test = TestApp::test("omp");
    let root = test.session("Set up deterministic checks");
    test.app.services.boards.create(&root, "lead", "ask").unwrap();
    (test, root)
}

fn record(app: &App, root: &str) -> Run {
    let board = app.services.boards.load(root).unwrap();
    Run::from_record(&board.runs.last().unwrap().record).unwrap()
}

fn apply(test: &mut TestApp, root: &str, source: &str) -> Task<Message> {
    let _entered = test.runtime.enter();
    hooks::jam_graph_apply(&mut test.app, root, None, source, false).unwrap()
}

fn approve(test: &mut TestApp, root: &str, run: &str, path: &str, yes: bool) {
    let task = {
        let _entered = test.runtime.enter();
        hooks::jam_approve(&mut test.app, root, run, path, yes)
    };
    test.run(task);
}

fn single(command: &str) -> String { format!("[[node]]\nid = 'gate'\nrun = {command}\noutcomes = ['pass', 'fail']\n") }

fn lead_write(test: &mut TestApp, root: &str, source: &str, run: Option<&str>) -> ToolOutput {
    let spec = test.app.tools().interop.tools(test.app.services.config.clone()).into_iter()
        .find(|tool| tool.name == "jam_graph_write").unwrap();
    let caller = CallCtx { session_id: root.into(), ..Default::default() };
    let args = if let Some(run) = run { json!({ "toml": source, "run": run }) } else { json!({ "toml": source }) };
    let called = test.runtime.spawn((spec.run)(caller, args));
    test.until("the lead's graph is applied", |_| called.is_finished());
    test.runtime.block_on(called).unwrap().unwrap()
}

fn write_graph(test: &mut TestApp, root: &str, source: &str) {
    let result = lead_write(test, root, source, None);
    assert!(!result.is_error, "{}", result.joined_text());
}

#[test]
fn exit_and_last_stdout_json_choose_the_branch() {
    let (mut test, root) = jam();
    for (command, expected, summary) in [
        ("['true']", "pass", None),
        ("['sh', '-c', 'exit 1']", "fail", None),
        (r#"'''echo '{"outcome":"fail","summary":"from JSON","items":["one","two"]}'; echo; echo '{"outcome":"pass"}' >&2'''"#, "fail", Some("from JSON")),
    ] {
        let mut source = single(command);
        source.push_str(r#"
[[node]]
id = 'success'
run = ['true']
outcomes = ['good']
[[node]]
id = 'failure'
run = ['true']
outcomes = ['bad']
[[edge]]
from = 'gate'
on = 'pass'
to = 'success'
[[edge]]
from = 'gate'
on = 'fail'
to = 'failure'
"#);
        let task = apply(&mut test, &root, &source);
        test.run(task);
        let run = record(&test.app, &root);
        let (chosen, other, terminal) = if expected == "pass" { ("success", "failure", "good") } else { ("failure", "success", "bad") };
        assert_eq!(run.status, RunStatus::Finished { outcome: Some(terminal.into()) });
        let gate = run.nodes.iter().find(|node| node.path == "gate").unwrap();
        assert_eq!(gate.outcome.as_deref(), Some(expected));
        assert!(run.nodes.iter().any(|node| node.path == chosen && node.state == NodeState::Done));
        assert!(!run.nodes.iter().any(|node| node.path == other && node.state == NodeState::Done));
        if let Some(summary) = summary {
            assert_eq!(gate.summary.as_deref(), Some(summary));
            assert_eq!(gate.items, ["one", "two"]);
            let board = test.app.services.boards.load(&root).unwrap();
            let post = board.posts.iter().rev().find(|post| post.title == "gate: fail").unwrap();
            assert_eq!(post.channel, "#main");
            assert_eq!(post.content, summary);
            assert!(board.label(&post.author).starts_with("gate"));
            assert_ne!(post.author, root);
        }
    }
}

#[test]
fn agent_commands_are_held_until_approved_and_deny_never_runs() {
    let (mut test, root) = jam();
    let cwd = test.app.sessions().get(&root).unwrap().cwd().unwrap();
    let source = single(r#"'''printf '%s\n' "$JAM_RUN" "$JAM_NODE" > result'''"#);
    for yes in [false, true] {
        write_graph(&mut test, &root, &source);
        let held = record(&test.app, &root);
        assert_eq!(held.nodes[0].state, NodeState::Held);
        assert_eq!(held.nodes[0].pending.as_ref().unwrap().cwd, cwd.to_str().unwrap());
        assert!(!cwd.join("result").exists());
        approve(&mut test, &root, &held.id, "gate", yes);
        let ended = record(&test.app, &root);
        if yes {
            assert_eq!(ended.nodes[0].outcome.as_deref(), Some("pass"));
            assert_eq!(std::fs::read_to_string(cwd.join("result")).unwrap(), format!("{}\ngate\n", held.id));
        } else {
            assert_eq!(ended.nodes[0].outcome.as_deref(), Some("denied"));
            assert_eq!(ended.nodes[0].summary.as_deref(), Some("Denied by the user"));
            assert!(!cwd.join("result").exists());
        }
    }
    let approved = record(&test.app, &root).id;
    write_graph(&mut test, &root, &source);
    test.until("the exact approved command runs again", |app| {
        let run = record(app, &root);
        run.id != approved && run.status == (RunStatus::Finished { outcome: Some("pass".into()) })
    });
    let repeated = record(&test.app, &root);
    assert_eq!(std::fs::read_to_string(cwd.join("result")).unwrap(), format!("{}\ngate\n", repeated.id));
}

#[test]
fn tools_mode_holds_programs_and_full_access_releases_them_without_trusting_the_command() {
    let (mut test, root) = jam();
    let set_mode = |test: &mut TestApp, mode| {
        let task = {
            let _entered = test.runtime.enter();
            hooks::jam_permissions(&mut test.app, &root, mode)
        };
        test.run(task);
    };
    set_mode(&mut test, "tools");
    write_graph(&mut test, &root, &single("'echo held'"));
    assert_eq!(record(&test.app, &root).nodes[0].state, NodeState::Held);
    set_mode(&mut test, "full");
    let resumed = record(&test.app, &root);
    assert_eq!(resumed.nodes[0].summary.as_deref(), Some("held"));
    assert_eq!(resumed.nodes[0].approval.as_deref(), Some("Approved by jam mode"));
    write_graph(&mut test, &root, &single("'echo immediate'"));
    test.until("the next program finishes without approval", |app| {
        record(app, &root).nodes[0].summary.as_deref() == Some("immediate")
    });
    let immediate = record(&test.app, &root);
    assert_eq!(immediate.nodes[0].approval.as_deref(), Some("Approved by jam mode"));
    assert!(test.app.services.boards.load(&root).unwrap().approved.is_empty());
    set_mode(&mut test, "ask");
    write_graph(&mut test, &root, &single("'echo held'"));
    assert_eq!(record(&test.app, &root).nodes[0].state, NodeState::Held);
}

#[test]
fn deny_fires_its_edge_without_running_the_rejected_command() {
    let (mut test, root) = jam();
    let source = single("['touch', 'rejected']") + r#"
[[node]]
id = 'fallback'
run = ['true']
outcomes = ['recovered']
[[edge]]
from = 'gate'
on = 'denied'
to = 'fallback'
"#;
    write_graph(&mut test, &root, &source);
    let live = record(&test.app, &root);
    approve(&mut test, &root, &live.id, "gate", false);
    let branched = record(&test.app, &root);
    assert_eq!(branched.nodes[0].outcome.as_deref(), Some("denied"));
    assert!(branched.nodes.iter().any(|node| node.path == "fallback" && node.state == NodeState::Held));
    approve(&mut test, &root, &live.id, "fallback", true);
    assert_eq!(record(&test.app, &root).status, RunStatus::Finished { outcome: Some("recovered".into()) });
    assert!(!test.app.sessions().get(&root).unwrap().cwd().unwrap().join("rejected").exists());
}

#[test]
fn applying_unrelated_graph_edits_does_not_approve_a_held_program() {
    let (mut test, root) = jam();
    let original = single("['touch', 'needs-review']");
    write_graph(&mut test, &root, &original);
    let held = record(&test.app, &root);
    let pending = held.nodes[0].pending.as_ref().unwrap();
    let held_key = omgui_jam::run::approval_key(held.held_exec("gate").unwrap(), &pending.cwd);
    let draft = original + "\n[[node]]\nid = 'other'\nrun = ['true']\noutcomes = ['checked']\n";
    let task = {
        let _entered = test.runtime.enter();
        hooks::jam_graph_apply(&mut test.app, &root, Some(&held.id), &draft, false).unwrap()
    };
    test.run(task);
    let applied = record(&test.app, &root);
    assert_eq!(applied.nodes[0].state, NodeState::Held);
    assert_eq!(applied.nodes.iter().find(|node| node.path == "other").unwrap().outcome.as_deref(), Some("checked"));
    assert!(!test.app.services.boards.load(&root).unwrap().approved.contains(&held_key));
    assert!(!test.app.sessions().get(&root).unwrap().cwd().unwrap().join("needs-review").exists());
}

#[test]
fn lead_cannot_start_another_live_run_but_user_can_replace_it() {
    let (mut test, root) = jam();
    let source = format!("name = 'Original check'\n{}", single("['true']"));
    write_graph(&mut test, &root, &source);
    let live = record(&test.app, &root);
    let next = single("['false']");
    let refused = lead_write(&mut test, &root, &next, None);
    assert!(refused.is_error, "{}", refused.joined_text());
    assert!(refused.joined_text().contains("Original check"));
    hooks::jam_save_config(&test.app, &root, "next", &next, false).unwrap();
    let refused = omgui_ui_tools::tools::jam::runner::start_run(&mut test.app, &root, "next", Default::default()).err().unwrap();
    assert!(refused.contains("Original check"), "{refused}");
    assert!(hooks::jam_start_config(&mut test.app, &root, "missing", Default::default(), true).is_err());
    let board = test.app.services.boards.load(&root).unwrap();
    assert_eq!(board.runs.len(), 1);
    assert_eq!(board.live_run().unwrap().id, live.id);
    let amended = source + "\n[[node]]\nid = 'another'\nrun = ['false']\noutcomes = ['checked']\n";
    let revised = lead_write(&mut test, &root, &amended, Some(&live.id));
    assert!(!revised.is_error, "{}", revised.joined_text());
    let revised = record(&test.app, &root);
    assert_eq!(revised.id, live.id);
    assert_eq!(revised.nodes.iter().find(|node| node.path == "another").unwrap().added_by.as_deref(), Some("lead"));

    let task = {
        let _entered = test.runtime.enter();
        hooks::jam_start_config(&mut test.app, &root, "next", Default::default(), true).unwrap()
    };
    test.run(task);
    let board = test.app.services.boards.load(&root).unwrap();
    assert_eq!(board.runs.len(), 2);
    let replaced = Run::from_record(&board.runs.iter().find(|entry| entry.id == live.id).unwrap().record).unwrap();
    assert_eq!(replaced.status, RunStatus::Cancelled);
    assert_eq!(replaced.cancelled_by.as_deref(), Some(omgui_jam::USER));
    assert_ne!(board.live_run().unwrap().id, live.id);
    assert_eq!(record(&test.app, &root).config.as_deref(), Some("next"));
}

#[test]
fn approval_cannot_be_reused_with_different_argument_boundaries() {
    let (mut test, root) = jam();
    let task = apply(&mut test, &root, &single("['sh', '-c', 'true', '; touch escaped']"));
    test.run(task);
    assert_eq!(record(&test.app, &root).nodes[0].outcome.as_deref(), Some("pass"));
    write_graph(&mut test, &root, &single("['sh', '-c', 'true ; touch escaped']"));
    assert_eq!(record(&test.app, &root).nodes[0].state, NodeState::Held);
    let cwd = test.app.sessions().get(&root).unwrap().cwd().unwrap();
    assert!(!cwd.join("escaped").exists());
}

#[test]
fn timeout_fails_even_when_the_program_printed_success_json() {
    let (mut test, root) = jam();
    let source = single(r#"'''echo '{"outcome":"pass"}'; exec sleep 30'''"#) + "timeout_ms = 100\n";
    let task = apply(&mut test, &root, &source);
    test.run(task);
    let run = record(&test.app, &root);
    assert_eq!(run.nodes[0].state, NodeState::Failed);
    assert_eq!(run.nodes[0].outcome.as_deref(), Some("failed"));
    assert!(run.nodes[0].summary.as_deref().unwrap().contains("timed out"));
}

#[test]
fn cancel_kills_a_running_program() {
    use iced::futures::StreamExt as _;
    use std::process::Command;

    let (mut test, root) = jam();
    let cwd = test.app.sessions().get(&root).unwrap().cwd().unwrap();
    let pid_file = cwd.join("pids");
    let task = apply(&mut test, &root, &single(r#"'''sleep 30 & printf '%s %s\n' "$$" "$!" > pids; wait'''"#));
    let run = record(&test.app, &root);
    let mut stream = iced_runtime::task::into_stream(task).unwrap();
    let worker = test.runtime.spawn(async move { while stream.next().await.is_some() {} });
    test.until("the program publishes both pids", |_| std::fs::read_to_string(&pid_file).is_ok_and(|text| text.ends_with('\n')));
    let pids = std::fs::read_to_string(pid_file).unwrap();
    let (parent, child) = pids.trim().split_once(' ').unwrap();
    let alive = |pid| {
        let state = Command::new("ps").args(["-o", "stat=", "-p", pid]).output().unwrap();
        // An orphaned zombie has already stopped executing; init removes its PID.
        state.status.success() && !String::from_utf8_lossy(&state.stdout).trim_start().starts_with('Z')
    };
    assert!(alive(parent) && alive(child));
    let task = {
        let _entered = test.runtime.enter();
        hooks::jam_control(&mut test.app, &root, &run.id, Control::Cancel)
    };
    test.run(task);
    test.until("the program tree is no longer alive", |_| worker.is_finished() && !alive(parent) && !alive(child));
    let run = record(&test.app, &root);
    assert_eq!(run.status, RunStatus::Cancelled);
    assert_eq!(run.nodes[0].state, NodeState::Cancelled);
}

#[test]
fn running_program_is_relaunched_from_the_saved_record() {
    let (mut test, root) = jam();
    let task = apply(&mut test, &root, &single("'echo restarted'"));
    let saved = record(&test.app, &root);
    assert_eq!(saved.nodes[0].state, NodeState::Running);
    drop(task);
    let test = test.reopen_booted();
    let finished = record(&test.app, &root);
    assert_eq!(finished.id, saved.id);
    assert_eq!(finished.status, RunStatus::Finished { outcome: Some("pass".into()) });
    assert_eq!(finished.nodes[0].summary.as_deref(), Some("restarted"));
}
