use std::{path::PathBuf, sync::Arc};

use iced::{Element, Event, Fill, Point, Size, advanced::{input_method, widget::Id}, keyboard::{self, Key, Modifiers, key::{Named, NativeCode, Physical}}, mouse, widget::{column, container}};
use iced_test::Simulator;
use omgui_contracts::harness::{AccessLevel, Capabilities};
use omgui_jam::{graph::{self, Roots}, run::{Control, NodeState, Run, RunStatus}};
use omgui_ui_core::app::{App, Message};
use omgui_ui_kit::{style::{self, Surface}, theme::{SpaceRole as S, sp}};
use omgui_ui_session::{hooks, sessions::StateAccess as _};

use crate::app::tests::TestApp;

const WIDE: Size = Size::new(1180.0, 720.0);
const NARROW: Size = Size::new(360.0, 760.0);
const CLOCK: i64 = 1_800_000_000_000;

fn tile(app: &App, size: Size) -> Simulator<'_, Message> {
    let tile = crate::shell::tiles::view_kind(app, "jam");
    let chip = omgui_ui_jam::chip(app).unwrap_or_else(|| Element::from(iced::widget::Space::new()));
    Simulator::with_size(iced::Settings::default(), size, column![container(tile).height(Fill),
        container(chip).width(Fill).padding([sp(S::Xs), sp(S::M)]).style(style::container(Surface::Side))])
}

fn click(test: &mut TestApp, size: Size, label: &str) {
    let messages = {
        let mut ui = tile(&test.app, size);
        ui.click(label).unwrap_or_else(|e| panic!("{label}: {e:?}"));
        ui.into_messages()
    };
    for message in messages { test.send(message); }
}

fn input(test: &mut TestApp, field: &str, value: &str) {
    let messages = {
        let mut ui = tile(&test.app, WIDE);
        ui.click(Id::from(format!("jam.graph.{field}"))).unwrap();
        ui.simulate([Event::Keyboard(keyboard::Event::ModifiersChanged(Modifiers::CTRL)), Event::Keyboard(keyboard::Event::KeyPressed {
            key: Key::Character("a".into()), modified_key: Key::Character("a".into()),
            physical_key: Physical::Unidentified(NativeCode::Unidentified), location: keyboard::Location::Standard,
            modifiers: Modifiers::CTRL, repeat: false, text: None,
        }), Event::Keyboard(keyboard::Event::ModifiersChanged(Modifiers::empty())),
            Event::InputMethod(input_method::Event::Commit(value.to_owned()))]);
        ui.into_messages()
    };
    for message in messages { test.send(message); }
}
fn key(test: &mut TestApp, key: Key, modifiers: Modifiers) {
    test.send(Message::Key(keyboard::Event::KeyPressed {
        modified_key: key.clone(), key, physical_key: Physical::Unidentified(NativeCode::Unidentified),
        location: keyboard::Location::Standard, modifiers, repeat: false, text: None,
    }));
}

fn capture(test: &TestApp, size: Size, name: &str) {
    if let Some(dir) = std::env::var_os("OMGUI_JAM_GRAPH_PNG") {
        let path = PathBuf::from(dir).join(format!("{name}.png"));
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        assert!(tile(&test.app, size).snapshot(&iced::Theme::Dark).unwrap().matches_image(path).unwrap(), "{name}");
    }
}

fn save(test: &mut TestApp, root: &str, run: &Run) {
    test.app.services.boards.save_run(root, &run.id, "soc_bringup", &run.to_record()).unwrap();
    test.command("jam.runs");
}

fn read_run(test: &TestApp, root: &str) -> Run {
    Run::from_record(&test.app.services.boards.load(root).unwrap().runs.last().unwrap().record).unwrap()
}

fn finish(run: &mut Run, path: &str, outcome: &str, summary: &str, items: &[&str]) {
    run.done(path, outcome, summary, items.iter().map(|s| s.to_string()).collect()).unwrap();
    run.ended(path);
}

pub(super) fn demo_run(test: &mut TestApp, root: &str) -> Run {
    hooks::jam_save_config(&test.app, root, "uart_core", CHILD, true).unwrap();
    let loaded = graph::load_source(SOC, &Roots { project: None, global: test.app.services.dirs.jams.clone(), agents: vec![] }, Default::default()).unwrap();
    let mut initial = loaded.clone();
    let top = initial.graphs.get_mut(&initial.root).unwrap();
    top.nodes.retain(|node| node.id != "lint");
    for node in &mut top.nodes { node.after.retain(|id| id != "lint"); }
    top.edges.retain(|edge| edge.from != "lint" && edge.to != "lint");
    let mut run = Run::new("3", initial, 12);
    run.config = Some("soc_bringup".into());
    run.set_clock(CLOCK);
    run.set_initial_author("lead");
    run.start();
    finish(&mut run, "plan", "ready", "", &[]);
    run.started("docs", "demo-docs");
    run.ended("docs");
    finish(&mut run, "uart/spec", "ready", "", &["regs", "rx"]);
    finish(&mut run, "uart/impl[0]", "done", "Registers ready", &[]);
    run.started("uart/impl[1]", "demo-uart-rx");
    finish(&mut run, "split", "ready", "", &["regs", "tx", "rx", "fifo"]);
    for i in 0..4 {
        let id = format!("impl[{i}]");
        run.started(&id, &format!("demo-{id}"));
        finish(&mut run, &id, "done", "", &[]);
    }
    finish(&mut run, "integrate", "done", "", &[]);
    run.set_clock(CLOCK + 60_000);
    run.reconfigure_by(loaded, "lead").unwrap();
    run.hold("lint", "/home/you/soc");
    let output = "running 9 tests\ntest tx::send ... ok\ntest tx::flush ... ok\ntest rx::poll ... ok\ntest regs::reset ... ok\ntest regs::write ... ok\ntest rx::parity_even ... ok\ntest rx::parity_odd ... ok\ntest rx::stop_bit ... FAILED\ntest rx::framing ... FAILED\n2 tests failed";
    for visit in ["", "@2"] {
        let check = format!("check{visit}");
        run.program_approved(&check, "user");
        run.program_dispatched(&check, "/home/you/soc");
        run.set_clock(CLOCK + 60_000);
        run.exited(&check, Some(1), output);
        if visit.is_empty() { finish(&mut run, "fix", "done", "Fixed parity; stop-bit tests still fail.", &[]); }
    }
    run.started("fix@2", "demo-fix");
    let boards = test.app.services.boards.clone();
    for (id, label, node) in [("demo-docs", "docs", "docs"), ("demo-fix", "fix", "fix@2"), ("demo-impl[0]", "impl", "impl[0]")] {
        boards.join(root, id, label).unwrap();
        boards.set_member_node(root, id, &run.id, node).unwrap();
    }
    boards.channel(root, "user", "#rtl", &["demo-impl[0]".into()]).unwrap();
    boards.set_channel_origin(root, "#rtl", "impl").unwrap();
    save(test, root, &run);
    boards.save_layout(root, &run.id, r#"{"plan":[0,1.5],"split":[0.95,0.65],"impl":[1.9,0.65],"integrate":[2.85,0.65],"docs":[0.95,2.35],"uart":[0.95,3.85],"lint":[3.8,1.5],"check":[3.8,0],"fix":[4.75,0],"review":[4.75,2.2]}"#).unwrap();
    test.command("jam.runs");
    run
}

fn select_in_canvas(test: &mut TestApp, label: &str) {
    click(test, WIDE, "Outline");
    click(test, WIDE, label);
    click(test, WIDE, "Canvas");
}

#[test]
fn graph_wide_and_narrow_show_one_review_and_the_selected_run_details() {
    let mut test = TestApp::test("omp");
    let root = test.session("Run integration checks");
    test.app.services.boards.create(&root, "lead", "ask").unwrap();
    let run = demo_run(&mut test, &root);
    capture(&test, NARROW, "27-graph-narrow");
    click(&mut test, NARROW, "Review");
    capture(&test, NARROW, "28-graph-narrow-detail");
    let mut narrow = tile(&test.app, NARROW);
    assert!(narrow.find("Run this command?").is_ok());
    assert!(narrow.find("Review").is_err());
    assert!(narrow.find("/home/you/soc").is_ok());
    drop(narrow);
    click(&mut test, NARROW, "‹ Outline");
    capture(&test, WIDE, "10-graph-wide");
    select_in_canvas(&mut test, "fix");
    capture(&test, WIDE, "11-graph-agent-node");
    select_in_canvas(&mut test, "check");
    capture(&test, WIDE, "12-graph-program-node");
    assert!(tile(&test.app, WIDE).find("Exit → outcome").is_ok());
    click(&mut test, WIDE, "Review");
    capture(&test, WIDE, "13-graph-held-approval");
    assert!(tile(&test.app, WIDE).find("Approve and run").is_ok());
    let clock = omgui_ui_kit::text::format_clock(CLOCK + 60_000).unwrap();
    let (minute, _) = clock.split_whitespace().next_back().unwrap().rsplit_once(':').unwrap();
    assert!(tile(&test.app, WIDE).find(format!("@lead in a live edit at {minute}").as_str()).is_ok());
    key(&mut test, Key::Character("a".into()), Modifiers::empty());
    assert_eq!(read_run(&test, &root).nodes.iter().find(|node| node.path == "lint").unwrap().state, NodeState::Held);
    select_in_canvas(&mut test, "▾ impl[×4]");
    capture(&test, WIDE, "14-graph-fanout-node");
    select_in_canvas(&mut test, "▸ uart");
    click(&mut test, WIDE, "Expand instance");
    capture(&test, Size::new(1180.0, 760.0), "15-graph-instance-expanded");
    click(&mut test, WIDE, "Collapse instance");
    click(&mut test, WIDE, "×");
    click(&mut test, WIDE, "Outline");
    capture(&test, WIDE, "16-graph-outline");
    click(&mut test, WIDE, "Canvas");

    click(&mut test, WIDE, "Edit graph");
    click(&mut test, WIDE, "+ Program");
    input(&mut test, "Id", "perf");
    input(&mut test, "Command", "make perf");
    click(&mut test, WIDE, "Outline");
    click(&mut test, WIDE, "docs");
    click(&mut test, WIDE, "Delete");
    click(&mut test, WIDE, "check");
    click(&mut test, WIDE, "Connect");
    click(&mut test, WIDE, "perf");
    click(&mut test, WIDE, "Canvas");
    capture(&test, WIDE, "17-graph-edit");
    assert!(tile(&test.app, WIDE).find("On which outcome of check?").is_ok());
    assert!(tile(&test.app, WIDE).find("1 problem block Apply").is_ok());
    let cwd = test.app.sessions().get(&root).unwrap().cwd_attr().unwrap();
    let mut draft = tile(&test.app, WIDE);
    assert!(draft.find(format!("Applying approves make perf in {cwd}.").as_str()).is_ok());
    assert!(draft.find(format!("Applying approves make lint RTL=uart STRICT=1 in {cwd}.").as_str()).is_err());
    drop(draft);
    click(&mut test, WIDE, "pass");
    select_in_canvas(&mut test, "perf");
    capture(&test, WIDE, "18-graph-edit-valid");
    click(&mut test, WIDE, "Discard");

    click(&mut test, Size::new(1180.0, 400.0), "Cancel run");
    capture(&test, Size::new(1180.0, 400.0), "19-graph-cancel-confirm-detail");
    click(&mut test, WIDE, "Keep running");
    let mut paused = run.clone();
    paused.release("lint");
    paused.program_dispatched("lint", "/home/you/soc");
    paused.exited("lint", Some(0), "No warnings");
    paused.control(Control::Pause, "user");
    save(&mut test, &root, &paused);
    capture(&test, Size::new(1180.0, 640.0), "20-run-paused");
    let mut failed = paused.clone();
    failed.status = RunStatus::Failed;
    failed.failure = Some("check hit max visits (3 of 3) on fix → check. Last exit 1.".into());
    failed.nodes.iter_mut().find(|node| node.path == "check@2").unwrap().state = NodeState::Failed;
    save(&mut test, &root, &failed);
    capture(&test, Size::new(1180.0, 640.0), "21-run-failed");
    assert!(tile(&test.app, WIDE).find("Show check").is_ok());
    let mut finished = run.clone();
    finished.status = RunStatus::Finished { outcome: Some("approved".into()) };
    finished.ended = Some(CLOCK + 120_000);
    for node in &mut finished.nodes { node.state = NodeState::Done; }
    save(&mut test, &root, &finished);
    capture(&test, Size::new(1180.0, 640.0), "22-run-finished");
    assert!(tile(&test.app, WIDE).find("Edit graph").is_err());
    let mut cancelled = run;
    cancelled.control(Control::Cancel, "user");
    save(&mut test, &root, &cancelled);
    capture(&test, Size::new(1180.0, 640.0), "23-run-cancelled");
}

#[test]
fn connecting_a_draft_preserves_the_running_agent_and_only_applies_after_an_outcome() {
    let mut test = TestApp::test("omp");
    let root = test.session("Start a test session");
    test.harness = test.harness.clone().capabilities(Capabilities::builder().host_tools().build())
        .with_delegation_access(&[AccessLevel::ReadOnly]).with_question();
    test.app.services.harnesses.add_adapter(Arc::new(test.harness.clone()), "omp", true, None, Some(test.dir.path().join("no-omp")));
    test.app.services.boards.create(&root, "lead", "ask").unwrap();
    let source = "[[node]]\nid = 'first'\nprompt = 'Begin'\noutcomes = ['ok']\n";
    let task = hooks::jam_graph_apply(&mut test.app, &root, None, source, false).unwrap();
    test.run(task);
    test.until("first agent started", |app| app.services.boards.load(&root).unwrap().live_run()
        .and_then(|entry| Run::from_record(&entry.record).ok())
        .is_some_and(|run| run.nodes.iter().any(|node| node.path == "first" && node.session.is_some() && node.state == NodeState::Running)));
    let original = read_run(&test, &root);
    test.command("jam.runs");
    key(&mut test, Key::Named(Named::Tab), Modifiers::empty());
    key(&mut test, Key::Named(Named::Enter), Modifiers::empty());
    assert!(tile(&test.app, WIDE).find("Open session").is_ok());
    let drag = {
        let mut ui = tile(&test.app, WIDE);
        let bounds = ui.find(Id::from("jam.graph.canvas")).unwrap().visible_bounds().unwrap();
        let start = Point::new(bounds.x + sp(S::Xl) * 2.0, bounds.y + sp(S::Xl) * 3.0);
        ui.point_at(start);
        ui.simulate([Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left))]);
        let position = Point::new(start.x + sp(S::Xl), start.y + sp(S::M));
        ui.point_at(position);
        ui.simulate([Event::Mouse(mouse::Event::CursorMoved { position }), Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left))]);
        ui.into_messages()
    };
    for message in drag { test.send(message); }
    let board = test.app.services.boards.load(&root).unwrap();
    let saved = board.live_run().unwrap().layout.as_deref().unwrap();
    let positions: std::collections::BTreeMap<String, (f32, f32)> = serde_json::from_str(saved).unwrap();
    assert!(positions.get("first").is_some_and(|&(x, y)| x > 0.0 && y > 0.0));
    click(&mut test, WIDE, "Edit graph");
    click(&mut test, WIDE, "Outline");
    click(&mut test, WIDE, "+ Agent");
    click(&mut test, WIDE, "first");
    click(&mut test, WIDE, "Connect");
    click(&mut test, WIDE, "node-1");
    assert!(tile(&test.app, WIDE).find("On which outcome of first?").is_ok());
    key(&mut test, Key::Character("s".into()), Modifiers::CTRL);
    assert!(read_run(&test, &root).loaded.top().edges.is_empty());
    click(&mut test, WIDE, "ok");
    click(&mut test, WIDE, "Apply  Ctrl+S");
    let changed = read_run(&test, &root);
    assert_eq!(changed.nodes[0], original.nodes[0]);
    assert_eq!(changed.loaded.top().edges[0].to, "node-1");
    assert_eq!(changed.loaded.top().edges[0].on, "ok");
}

const CHILD: &str = r#"
[interface]
outcomes = ['pass', 'fail']
[[node]]
id = 'spec'
prompt = 'Specify the peripheral'
outcomes = ['ready']
[[node]]
id = 'impl'
prompt = 'Implement {{item}}'
outcomes = ['done']
for_each = 'spec.items'
[[node]]
id = 'sim'
run = 'make sim'
outcomes = ['pass', 'fail']
after = ['impl']
[[node]]
id = 'fix'
prompt = 'Fix the simulation'
outcomes = ['fail']
[[edge]]
from = 'spec'
on = 'ready'
to = 'impl'
[[edge]]
from = 'sim'
on = 'fail'
to = 'fix'
"#;

const SOC: &str = r#"
description = 'UART bring-up: plan, fan-out impl, tests, lint, review'
[[node]]
id = 'plan'
prompt = 'Design the integration'
outcomes = ['ready']
[[node]]
id = 'split'
prompt = 'Identify worker tasks'
outcomes = ['ready']
[[node]]
id = 'impl'
prompt = 'Implement {{item}}'
outcomes = ['done']
for_each = 'split.items'
channel = '#rtl'
[[node]]
id = 'integrate'
prompt = 'Integrate the workers'
outcomes = ['done']
after = ['impl']
[[node]]
id = 'docs'
prompt = 'Update the UART docs'
outcomes = ['done']
[[node]]
id = 'uart'
graph = 'uart_core'
outcomes = ['pass', 'fail']
[[node]]
id = 'lint'
run = 'make lint RTL=uart STRICT=1'
outcomes = ['pass', 'fail']
[[node]]
id = 'check'
run = 'cargo test -p uart --features sim'
outcomes = ['pass', 'fail']
[[node]]
id = 'fix'
prompt = 'Tests failed. Output summary: {{check.summary}}'
outcomes = ['done', 'blocked']
[[node]]
id = 'review'
prompt = 'Review the integration'
outcomes = ['approved']
after = ['check', 'lint', 'uart']
[[edge]]
from = 'plan'
on = 'ready'
to = 'split'
[[edge]]
from = 'plan'
on = 'ready'
to = 'docs'
[[edge]]
from = 'plan'
on = 'ready'
to = 'uart'
[[edge]]
from = 'split'
on = 'ready'
to = 'impl'
[[edge]]
from = 'impl'
on = 'done'
to = 'integrate'
[[edge]]
from = 'integrate'
on = 'done'
to = 'check'
[[edge]]
from = 'integrate'
on = 'done'
to = 'lint'
[[edge]]
from = 'check'
on = 'pass'
to = 'review'
[[edge]]
from = 'lint'
on = 'pass'
to = 'review'
[[edge]]
from = 'uart'
on = 'pass'
to = 'review'
[[edge]]
from = 'check'
on = 'fail'
to = 'fix'
[[edge]]
from = 'fix'
on = 'done'
to = 'check'
max_visits = 3
"#;
