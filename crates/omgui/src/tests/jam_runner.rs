use std::path::PathBuf;
use std::sync::Arc;

use omgui_contracts::harness::{AccessLevel, Answer, Capabilities};
use omgui_contracts::tools::{CallCtx, ToolOutput};
use omgui_core::{ElementKind, NodeId, TurnStatus, attr};
use omgui_jam::USER;
use omgui_jam::run::{Control, NodeState, Run, RunStatus};
use omgui_ui_core::app::App;
use omgui_ui_session::{hooks, sessions::{self, StateAccess as _}};
use omgui_ui_tools::tools::StateAccess as _;
use serde_json::{Value, json};

use crate::app::tests::TestApp;

fn jam() -> (TestApp, String) {
    let mut test = TestApp::test("omp");
    let root = test.session("Lead the project");
    test.harness = test.harness.clone().capabilities(Capabilities::builder().host_tools().build())
        .with_delegation_access(&[AccessLevel::ReadOnly]).with_question();
    let executable = test.dir.path().join("no-omp");
    test.app.services.harnesses.add_adapter(Arc::new(test.harness.clone()), "omp", true, None, Some(executable));
    (test, root)
}

fn fixture(file: PathBuf, text: &str) -> PathBuf {
    std::fs::create_dir_all(file.parent().unwrap()).unwrap();
    std::fs::write(&file, text).unwrap();
    file
}

fn project_file(test: &TestApp, root: &str, name: &str, text: &str) -> PathBuf {
    let cwd = test.app.sessions().get(root).unwrap().cwd().unwrap();
    fixture(cwd.join(".omp").join(name), text)
}

fn record(app: &App, root: &str) -> Run {
    let board = app.services.boards.load(root).unwrap();
    Run::from_record(&board.runs.last().unwrap().record).unwrap()
}

fn node_session(app: &App, root: &str, label: &str) -> Option<String> {
    Some(app.services.boards.load(root).ok()?.by_label(label)?.id.clone())
}

fn decision(app: &App, child: &str, turns: usize) -> Option<NodeId> {
    let dom = &app.sessions().get(child)?.dom;
    let turn = sessions::turns(dom).nth(turns - 1)?;
    if turn.str_attr(attr::STATUS) != Some(TurnStatus::Waiting.as_str()) { return None; }
    dom.children_of_kind(turn.id, ElementKind::Decision).next().map(|decision| decision.id)
}

fn wait_node(test: &mut TestApp, root: &str, label: &str) -> String {
    test.until(&format!("{label} has an open turn"), |app| {
        node_session(app, root, label).is_some_and(|id| decision(app, &id, 1).is_some())
    });
    node_session(&test.app, root, label).unwrap()
}

fn tool(test: &mut TestApp, child: &str, name: &str, args: Value) -> ToolOutput {
    let spec = test.app.tools().interop.tools(test.app.services.config.clone()).into_iter().find(|tool| tool.name == name).unwrap();
    let caller = CallCtx { session_id: child.into(), ..Default::default() };
    let called = test.runtime.spawn((spec.run)(caller, args));
    test.until(&format!("{name} replies"), |_| called.is_finished());
    test.runtime.block_on(called).unwrap().unwrap()
}

fn done(test: &mut TestApp, child: &str, outcome: &str, summary: &str, items: &[&str]) {
    let result = tool(test, child, "jam_done", json!({ "outcome": outcome, "summary": summary, "items": items }));
    assert!(!result.is_error, "{}", result.joined_text());
}

// Answering the scripted harness's question releases exactly one real journaled turn.
fn end(test: &mut TestApp, child: &str, turns: usize) {
    let decision = decision(&test.app, child, turns).expect("an open scripted question");
    let harness = test.app.sessions().get(child).unwrap().harness.clone().unwrap();
    test.runtime.block_on(harness.answer(decision, Answer { values: vec!["Red".into()], by: "user".into(), reason: None })).unwrap();
}

fn finish(test: &mut TestApp, child: &str, outcome: &str, summary: &str, items: &[&str]) {
    done(test, child, outcome, summary, items);
    end(test, child, 1);
}

fn result(test: &mut TestApp, root: &str, text: &str) {
    test.until(&format!("the board reports {text}"), |app| {
        app.services.boards.load(root).is_ok_and(|board| board.posts.iter().any(|post| post.content.starts_with(text)))
    });
}

#[test]
fn invocation_starts_a_read_only_child_with_the_agent_and_board_prompt() {
    let (mut test, root) = jam();
    project_file(&test, &root, "agents/planner.md", "---\nname: planner\ndescription: Plans verification\nmodel: test/planner\n---\nDraft the verification checklist.");
    project_file(&test, &root, "jams/check.toml", r#"
args = { block = 'required' }
[[node]]
id = 'plan'
agent = 'planner'
prompt = 'Plan checks for {{args.block}}.'
outcomes = ['ready', 'blocked']
"#);
    test.prompt("jammin");
    test.until("the board is open", |app| app.services.boards.exists(&root));
    test.app.services.boards.post(&root, USER, None, "Acceptance notes", "Private details not in the opening prompt").unwrap();
    test.prompt("jammin check block=uart");
    let child = wait_node(&mut test, &root, "plan");
    let seen = test.harness.seen();
    let config = seen.configs.iter().find(|config| config.session_id == child).unwrap();
    assert_eq!(config.delegated_access, Some(AccessLevel::ReadOnly));
    assert_eq!(config.model.as_deref(), Some("test/planner"));
    assert!(config.host_tools.iter().any(|tool| tool.name == "jam_done" && tool.read_only));
    let prompt = seen.prompts.iter().find(|prompt| prompt.starts_with("Draft the verification checklist.")).unwrap();
    assert!(prompt.contains("Plan checks for uart."));
    assert!(prompt.contains("jam_done with outcome one of [ready, blocked]"));
    assert!(prompt.contains("Skim with board_titles"));
    assert!(prompt.contains("Acceptance notes"));
    assert!(!prompt.contains("Private details not in the opening prompt"));

    let job = test.app.sessions().get(&root).unwrap().with_journal(|dom| {
        let job = dom.children_of_kind(dom.root().unwrap().id, ElementKind::Job)
            .find(|job| job.str_attr(attr::SESSION) == Some(&child)).unwrap();
        assert_eq!(job.str_attr(attr::KIND), Some("subagent"));
        assert_eq!(job.str_attr(attr::HARNESS), Some("omp"));
        assert_eq!(job.str_attr(attr::TITLE), Some("plan"));
        job.id
    });
    test.app.sessions().get(&child).unwrap().with_journal(|dom| {
        let session = dom.root().unwrap();
        assert_eq!(session.str_attr(attr::PARENT_SESSION), Some(root.as_str()));
        assert_eq!(session.int_attr(attr::PARENT_CALL), i64::try_from(job.0).ok());
    });
}

#[test]
fn invalid_graphs_report_the_source_line_without_starting_a_child() {
    for (body, line, error) in [
        ("from = 'a'\non = 'ok'\nto = 'missing'\n", 8, "unknown node \"missing\""),
        ("from = 'a'\non = 'ok'\nto = 'a'\n", 5, "requires max_visits"),
    ] {
        let (mut test, root) = jam();
        let graph = format!("[[node]]\nid = 'a'\nprompt = 'Start'\noutcomes = ['ok']\n[[edge]]\n{body}");
        let file = project_file(&test, &root, "jams/invalid.toml", &graph);
        test.prompt("jammin invalid");
        test.until("the load diagnostic is displayed", |app| app.shell.notice.as_ref().is_some_and(|text| text.contains(error)));
        let notice = test.app.shell.notice.as_deref().unwrap();
        assert!(notice.contains(&format!("{}:{line}:", file.display())), "{notice}");
        assert!(test.app.services.boards.load(&root).unwrap().runs.is_empty());
        assert_eq!(test.harness.seen().configs.len(), 1, "only the root session was started");
    }
}

#[test]
fn outcome_edges_wait_for_the_turn_to_end_and_choose_only_one_branch() {
    for (outcome, branch, other) in [("ready", "build", "review"), ("blocked", "review", "build")] {
        let (mut test, root) = jam();
        fixture(test.app.services.dirs.jams.join("branch.toml"), r#"
[[node]]
id = 'choose'
prompt = 'Choose a route.'
outcomes = ['ready', 'blocked']
[[node]]
id = 'build'
prompt = 'Build it.'
outcomes = ['complete']
[[node]]
id = 'review'
prompt = 'Review the blockage.'
outcomes = ['complete']
[[edge]]
from = 'choose'
on = 'ready'
to = 'build'
[[edge]]
from = 'choose'
on = 'blocked'
to = 'review'
"#);
        test.prompt("jammin branch");
        let choose = wait_node(&mut test, &root, "choose");
        done(&mut test, &choose, outcome, "Selected a route", &[]);
        assert!(node_session(&test.app, &root, branch).is_none(), "jam_done alone must not start the edge target");
        end(&mut test, &choose, 1);
        let next = wait_node(&mut test, &root, branch);
        finish(&mut test, &next, "complete", "Finished the chosen route", &[]);
        result(&mut test, &root, "Run branch finished: complete");
        assert!(node_session(&test.app, &root, other).is_none());
    }
}

#[test]
fn fanout_respects_concurrency_joins_and_loop_limits() {
    let (mut test, root) = jam();
    project_file(&test, &root, "jams/work.toml", r#"
concurrency = 2
[[node]]
id = 'plan'
prompt = 'Identify work items.'
outcomes = ['ready']
[[node]]
id = 'watch'
prompt = 'Watch the run.'
outcomes = ['ok']
[[node]]
id = 'impl'
for_each = 'plan.items'
prompt = 'Implement {{item}}.'
outcomes = ['done']
[[node]]
id = 'review'
after = ['impl']
prompt = 'Review all work.'
outcomes = ['changes']
[[edge]]
from = 'plan'
on = 'ready'
to = 'impl'
[[edge]]
from = 'review'
on = 'changes'
to = 'impl'
max_visits = 1
"#);
    test.prompt("jammin work");
    let plan = wait_node(&mut test, &root, "plan");
    let watch = wait_node(&mut test, &root, "watch");
    finish(&mut test, &plan, "ready", "Two work items", &["receiver", "transmitter"]);
    let first = wait_node(&mut test, &root, "impl[0]");
    assert!(test.harness.seen().prompts.iter().any(|text| text.starts_with("Implement receiver.")));
    assert!(node_session(&test.app, &root, "impl[1]").is_none(), "watch and the first worker fill both slots");
    finish(&mut test, &first, "done", "Receiver done", &[]);
    let second = wait_node(&mut test, &root, "impl[1]");
    assert!(test.harness.seen().prompts.iter().any(|text| text.starts_with("Implement transmitter.")));
    finish(&mut test, &watch, "ok", "Nothing else to report", &[]);
    test.until("watch finished", |app| record(app, &root).nodes.iter()
        .any(|node| node.path == "watch" && node.state == NodeState::Done));
    assert!(node_session(&test.app, &root, "review").is_none(), "the join still has an unfinished worker");
    finish(&mut test, &second, "done", "Transmitter done", &[]);
    let review = wait_node(&mut test, &root, "review");
    finish(&mut test, &review, "changes", "Try another pass", &[]);

    let first = wait_node(&mut test, &root, "impl[0]@2");
    let second = wait_node(&mut test, &root, "impl[1]@2");
    finish(&mut test, &second, "done", "Transmitter revised", &[]);
    finish(&mut test, &first, "done", "Receiver revised", &[]);
    let review = wait_node(&mut test, &root, "review@2");
    finish(&mut test, &review, "changes", "Would keep iterating", &[]);
    result(&mut test, &root, "Run work finished: changes");
    let seen = test.harness.seen();
    assert_eq!(seen.prompts.iter().filter(|text| text.starts_with("Implement ")).count(), 4);
    assert_eq!(seen.prompts.iter().filter(|text| text.starts_with("Review all work.")).count(), 2);
}

#[test]
fn a_node_missing_jam_done_is_prompted_once_then_failed() {
    let (mut test, root) = jam();
    project_file(&test, &root, "jams/omission.toml", r#"
[[node]]
id = 'omit'
prompt = 'Report an outcome.'
outcomes = ['ok']
"#);
    test.prompt("jammin omission");
    let child = wait_node(&mut test, &root, "omit");
    end(&mut test, &child, 1);
    test.until("the outcome reminder opens a second turn", |app| decision(app, &child, 2).is_some());
    let harness = test.harness.clone();
    let reminders = || harness.seen().prompts.iter().filter(|text| text.contains("ended its turn without reporting an outcome")).count();
    assert_eq!(reminders(), 1);
    end(&mut test, &child, 2);
    result(&mut test, &root, "Run omission failed");
    assert_eq!(reminders(), 1);
    assert_eq!(record(&test.app, &root).status, RunStatus::Failed);
    assert_eq!(record(&test.app, &root).nodes[0].state, NodeState::Failed);
}

#[test]
fn graph_instances_scope_channels_and_export_outcomes_and_outputs() {
    let (mut test, root) = jam();
    fixture(test.app.services.dirs.jams.join("child.toml"), r#"
[interface]
args = { block = 'required' }
outcomes = ['approve']
items = 'Reviewed files'
[[node]]
id = 'impl'
channel = '#impl'
prompt = 'Implement {{args.block}}.'
outcomes = ['approve']
"#);
    project_file(&test, &root, "jams/nested.toml", r#"
[[node]]
id = 'uart'
graph = 'child'
args = { block = 'uart' }
channel = '#uart-contract'
[[node]]
id = 'dma'
graph = 'child'
args = { block = 'dma' }
channel = '#dma-contract'
[[node]]
id = 'integrate'
after = ['dma']
prompt = 'Integrate {{uart.summary}} and {{dma.summary}} using {{uart.items}}.'
outcomes = ['ok']
[[edge]]
from = 'uart'
on = 'approve'
to = 'integrate'
"#);
    test.prompt("jammin nested");
    let uart = wait_node(&mut test, &root, "uart/impl");
    let dma = wait_node(&mut test, &root, "dma/impl");
    for (label, own, other) in [("uart", &uart, &dma), ("dma", &dma, &uart)] {
        let seen = test.harness.seen();
        let prompt = seen.prompts.iter().find(|text| text.starts_with(&format!("Implement {label}."))).unwrap();
        assert!(prompt.lines().any(|line| line.starts_with("Visible channels:") && line.contains(&format!("#{label}/impl"))));
        assert!(prompt.contains(&format!("For this node, #main is #{label}-contract.")));
        let board = test.app.services.boards.load(&root).unwrap();
        let member = board.member(own).unwrap();
        assert_eq!(member.node.as_deref(), Some(format!("{label}/impl").as_str()));
        assert_eq!(member.run.as_deref(), Some(board.live_run().unwrap().id.as_str()));
        let scoped = format!("#{label}/impl");
        assert_eq!(board.channels.iter().find(|channel| channel.name == scoped).unwrap().origin.as_deref(), member.node.as_deref());
        let posted = tool(&mut test, own, "board_post", json!({"title": label, "content": "Notes", "channel": scoped}));
        assert!(!posted.is_error, "{}", posted.joined_text());
        let hidden = tool(&mut test, other, "board_post", json!({"title": label, "content": "Notes", "channel": scoped}));
        assert!(hidden.is_error, "another instance cannot post in {scoped}");
        let posted = tool(&mut test, own, "board_post", json!({"title": "Contract", "content": "Interface notes"}));
        assert!(!posted.is_error, "{}", posted.joined_text());
        assert!(posted.joined_text().contains(&format!("in #{label}-contract.")));
    }
    finish(&mut test, &uart, "approve", "UART passed", &["uart.txt"]);
    finish(&mut test, &dma, "approve", "DMA passed", &[]);
    let parent = wait_node(&mut test, &root, "integrate");
    assert!(test.harness.seen().prompts.iter().any(|text| text.starts_with("Integrate UART passed and DMA passed using uart.txt.")));
    finish(&mut test, &parent, "ok", "Integrated", &[]);
    result(&mut test, &root, "Run nested finished: ok");
}

fn control_run(test: &mut TestApp, root: &str, control: Control) {
    let run = record(&test.app, root);
    let task = {
        let _entered = test.runtime.enter();
        hooks::jam_control(&mut test.app, root, &run.id, control)
    };
    test.run(task);
}

const CHAIN: &str = r#"
[[node]]
id = 'first'
prompt = 'First step.'
outcomes = ['ok']
[[node]]
id = 'next'
prompt = 'Next step.'
outcomes = ['ok']
[[edge]]
from = 'first'
on = 'ok'
to = 'next'
"#;

#[test]
fn pause_prevents_starts_resume_continues_and_cancel_interrupts_live_nodes() {
    let (mut test, root) = jam();
    let graph = format!("{CHAIN}\n[[node]]\nid = 'also'\nprompt = 'Concurrent step.'\noutcomes = ['ok']\nafter = ['first']\n");
    project_file(&test, &root, "jams/control.toml", &graph);
    test.prompt("jammin control");
    let first = wait_node(&mut test, &root, "first");
    control_run(&mut test, &root, Control::Pause);
    assert_eq!(record(&test.app, &root).status, RunStatus::Paused);
    finish(&mut test, &first, "ok", "First done", &[]);
    test.until("the first step ends while paused", |app| record(app, &root).nodes[0].state == NodeState::Done);
    assert!(node_session(&test.app, &root, "next").is_none());
    assert!(node_session(&test.app, &root, "also").is_none());
    assert_eq!(test.harness.seen().interrupts, 0, "pause does not interrupt ongoing work");
    control_run(&mut test, &root, Control::Resume);
    let next = wait_node(&mut test, &root, "next");
    let also = wait_node(&mut test, &root, "also");
    control_run(&mut test, &root, Control::Cancel);
    test.until("both live nodes close", |app| app.sessions().get(&next).is_none() && app.sessions().get(&also).is_none());
    assert_eq!(test.harness.seen().interrupts, 2);
    result(&mut test, &root, "Run control cancelled");
}

#[test]
fn restart_continues_an_unfinished_run_without_replaying_finished_nodes() {
    let (mut test, root) = jam();
    project_file(&test, &root, "jams/restart.toml", CHAIN);
    test.prompt("jammin restart");
    let first = wait_node(&mut test, &root, "first");
    finish(&mut test, &first, "ok", "First done", &[]);
    let unfinished = wait_node(&mut test, &root, "next");
    let before = record(&test.app, &root);
    let mut test = test.reopen_booted();
    test.until("the unfinished step restarts in a new session", |app| {
        let run = record(app, &root);
        run.nodes[1].session.as_deref().is_some_and(|id| id != unfinished && decision(app, id, 1).is_some())
    });
    let after = record(&test.app, &root);
    assert_eq!(before.id, after.id);
    assert_eq!(before.nodes[0], after.nodes[0]);
    let seen = test.harness.seen();
    assert_eq!(seen.prompts.iter().filter(|text| text.starts_with("First step.")).count(), 1);
    assert_eq!(seen.prompts.iter().filter(|text| text.starts_with("Next step.")).count(), 2);
    let restarted = after.nodes[1].session.as_deref().unwrap();
    finish(&mut test, restarted, "ok", "Second done after restart", &[]);
    result(&mut test, &root, "Run restart finished: ok");
}

#[test]
fn a_graph_can_finish_and_update_its_jobs_after_the_lead_closes() {
    let (mut test, root) = jam();
    project_file(&test, &root, "jams/background.toml", CHAIN);
    test.prompt("jammin background");
    let first = wait_node(&mut test, &root, "first");
    let close = sessions::close(&mut test.app, &root, false);
    test.run(close);
    assert!(test.app.sessions().get(&root).is_none());
    assert_eq!(test.harness.seen().interrupts, 0, "closing the lead does not stop workers");

    finish(&mut test, &first, "ok", "First done without the lead", &[]);
    let next = wait_node(&mut test, &root, "next");
    finish(&mut test, &next, "ok", "Second done without the lead", &[]);
    result(&mut test, &root, "Run background finished: ok");
    let board = test.app.services.boards.load(&root).unwrap();
    let summary = board.posts.iter().find(|post| post.content.starts_with("Run background finished: ok")).unwrap();
    assert!(summary.content.contains("First done without the lead"));
    assert!(summary.content.contains("Second done without the lead"));

    let dom = test.app.services.library.load(&root).unwrap();
    for child in [&first, &next] {
        let job = dom.children_of_kind(dom.root().unwrap().id, ElementKind::Job)
            .find(|job| job.str_attr(attr::SESSION) == Some(child)).unwrap();
        assert_eq!(job.str_attr(attr::STATUS), Some("done"));
    }
}
