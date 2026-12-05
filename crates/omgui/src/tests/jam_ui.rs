use std::path::PathBuf;

use iced::{Element, Fill, Size, keyboard::{self, Key, Modifiers, key::{Named, NativeCode, Physical}}, widget::{column, container}};
use iced_test::Simulator;
use omgui_jam::{USER, graph, run::{Run, RunStatus}};
use omgui_ui_core::app::{App, Message};
use omgui_ui_kit::{style::{self, Surface}, theme::{SpaceRole as S, sp}};
use omgui_ui_session::{hooks, sessions::{self, StateAccess as _}};

use crate::app::tests::TestApp;

fn surface(app: &App, size: Size) -> Simulator<'_, Message> {
    let tile = crate::shell::tiles::view_kind(app, "jam");
    let composer = container(omgui_ui_jam::chip(app).unwrap_or_else(|| Element::from(iced::widget::Space::new())))
        .padding([sp(S::Xs), sp(S::M)]).width(Fill).style(style::container(Surface::Side));
    Simulator::with_size(iced::Settings::default(), size, column![container(tile).height(Fill), composer])
}

fn click(test: &mut TestApp, label: &str) {
    click_at(test, label, Size::new(1180.0, 760.0));
}

fn click_at(test: &mut TestApp, label: &str, size: Size) {
    let messages = {
        let mut ui = surface(&test.app, size);
        ui.click(label).unwrap();
        ui.into_messages()
    };
    for message in messages { test.send(message); }
}

fn capture(test: &TestApp, name: &str, w: f32, h: f32) {
    if let Some(dir) = std::env::var_os("OMGUI_JAM_SHELL_PNG") {
        let path = PathBuf::from(dir).join(format!("{name}.png"));
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        assert!(surface(&test.app, Size::new(w, h)).snapshot(&iced::Theme::Dark).unwrap().matches_image(path).unwrap());
    }
}

fn key(test: &mut TestApp, key: Key, modifiers: Modifiers) {
    test.send(Message::Key(keyboard::Event::KeyPressed {
        modified_key: key.clone(), key, physical_key: Physical::Unidentified(NativeCode::Unidentified),
        location: keyboard::Location::Standard, modifiers, repeat: false, text: None,
    }));
}

fn record(app: &App, root: &str) -> Run {
    let board = app.services.boards.load(root).unwrap();
    Run::from_record(&board.runs.last().unwrap().record).unwrap()
}

fn config(description: &str, node: &str) -> String {
    format!("description = {description:?}\n[[node]]\nid = {node:?}\nrun = [\"echo\", \"hello\"]\noutcomes = [\"pass\", \"fail\"]\n")
}

fn saved_configs(test: &TestApp, root: &str) {
    for (name, desc, node, global) in [
        ("soc_bringup", "UART bring-up: plan, fan-out impl, tests, lint, review", "lint", false),
        ("uart_core", "One peripheral: spec, impl, sim", "sim", false),
        ("doc_sweep", "Update docs for changed modules", "docs", false),
        ("smoke", "Build and run the smoke tests", "smoke", true),
    ] {
        hooks::jam_save_config(&test.app, root, name, &config(desc, node), global).unwrap();
    }
}

#[test]
fn jam_shell_config_replacement_and_cancel_wait_for_confirmation() {
    let mut test = TestApp::test("omp");
    let root = test.session("Start a test session");
    let boards = test.app.services.boards.clone();
    super::jam_ui_board::seed_empty_board(&test, &root);
    super::jam_ui_board::seed_demo_posts(&test, &root);
    saved_configs(&test, &root);
    let loaded = graph::load_source(&config("Earlier work", "check"), &graph::Roots {
        project: None, global: test.app.services.dirs.jams.clone(), agents: Default::default(),
    }, Default::default()).unwrap();
    for (i, status) in [RunStatus::Finished { outcome: Some("approved".into()) }, RunStatus::Failed, RunStatus::Cancelled].into_iter().enumerate() {
        let mut prior = Run::new(format!("earlier-{i}"), loaded.clone(), 1);
        prior.status = status;
        prior.started = 1_800_000_000_000 + i as i64 * 600_000;
        boards.save_run(&root, &prior.id, "soc_bringup", &prior.to_record()).unwrap();
    }
    let live = super::jam_ui_graph::demo_run(&mut test, &root).id;

    click(&mut test, "⋯");
    capture(&test, "26-more-menu", 1180.0, 420.0);
    key(&mut test, Key::Named(Named::Escape), Modifiers::empty());
    click(&mut test, "Cancel run");
    capture(&test, "19-graph-cancel-confirm", 1180.0, 400.0);
    assert_eq!(record(&test.app, &root).status, RunStatus::Running);
    click(&mut test, "Keep running");
    assert_eq!(record(&test.app, &root).status, RunStatus::Running);

    click(&mut test, "soc_bringup ⌄");
    capture(&test, "24-config-picker", 1180.0, 420.0);
    click(&mut test, "doc_sweep");
    capture(&test, "25-config-confirm", 1180.0, 300.0);
    assert_eq!(record(&test.app, &root).id, live);
    click(&mut test, "Keep current");
    assert_eq!(record(&test.app, &root).id, live);
    click(&mut test, "soc_bringup ⌄");
    click(&mut test, "doc_sweep");
    click(&mut test, "Start");
    let new = record(&test.app, &root);
    assert_ne!(new.id, live);
    assert_eq!(new.config.as_deref(), Some("doc_sweep"));
    let snapshot = boards.load(&root).unwrap();
    let replaced = snapshot.runs.iter().find(|entry| entry.id == live).unwrap();
    assert_eq!(Run::from_record(&replaced.record).unwrap().status, RunStatus::Cancelled);
    assert_eq!(snapshot.live_run().unwrap().id, new.id);
    click(&mut test, "Cancel run");
    click(&mut test, "Cancel run");
    assert_eq!(record(&test.app, &root).status, RunStatus::Cancelled);

    let (pane, _) = test.app.shell.tiles.find("jam").unwrap();
    click(&mut test, "⋯");
    click(&mut test, "Open board in new tile");
    let (board, _) = test.app.shell.tiles.find("jam.board").expect("the new Board tile");
    assert_ne!(board, pane);
}

#[test]
fn jam_shell_chip_prioritizes_approval_but_menu_can_open_the_mention() {
    let mut test = TestApp::test("omp");
    let root = test.session("Start a test session");
    let boards = test.app.services.boards.clone();
    super::jam_ui_board::seed_empty_board(&test, &root);
    super::jam_ui_board::seed_demo_posts(&test, &root);
    super::jam_ui_board::seed_run(&test, &root);
    let snapshot = boards.load(&root).unwrap();
    let fifo = snapshot.posts.iter().find(|post| post.author == "impl[2]" && post.channel == "#main").unwrap();
    boards.reply(&root, &root, &fifo.id, "@user Can you confirm the FIFO size?").unwrap();
    let first = boards.load(&root).unwrap().unread(USER).into_iter().find(|item| item.mentions_me).unwrap();
    test.command("jam.open");

    click(&mut test, "⌄");
    capture(&test, "29-jam-chip-menu", 1180.0, 760.0);
    click(&mut test, "Next mention");
    assert!(surface(&test.app, Size::new(1180.0, 760.0)).find("Reply").is_ok());
    let unread = boards.load(&root).unwrap().unread(USER);
    assert!(unread.iter().all(|item| item.post != first.post), "the chip opened and read the first mentioned thread");
    assert!(unread.iter().any(|item| item.mentions_me), "another mention remains");
    click(&mut test, "approve 1");
    assert_eq!(boards.load(&root).unwrap().unread(USER), unread, "the chip opened Graph instead of reading another mention");
    assert!(surface(&test.app, Size::new(1180.0, 760.0)).find("Approve and run").is_ok());
}

#[test]
fn jam_shell_empty_action_drafts_jammin_without_sending() {
    let mut test = TestApp::test("omp");
    let root = test.session("Start a test session");
    test.command("jam.open");
    capture(&test, "30-no-jam", 900.0, 360.0);
    click(&mut test, "Put “jammin” in the composer");
    assert_eq!(hooks::draft_text(&test.app, test.app.sessions().active.as_ref()), "jammin");
    assert_eq!(test.harness.seen().prompts, ["Start a test session"]);
    assert!(!test.app.services.boards.exists(&root));

    super::jam_ui_board::seed_empty_board(&test, &root);
    test.command("jam.open");
    capture(&test, "31-jam-just-started-shell", 900.0, 400.0);
    key(&mut test, Key::Character("2".into()), Modifiers::CTRL);
    assert!(surface(&test.app, Size::new(900.0, 400.0)).find("No graph runs").is_ok());
}

#[test]
fn jam_shell_permissions_picker_updates_board_mode() {
    let mut test = TestApp::test("fake");
    let root = test.session("hello");
    let boards = test.app.services.boards.clone();
    boards.create(&root, "lead", "ask").unwrap();
    test.command("jam.open");
    let narrow = Size::new(420.0, 320.0);
    capture(&test, "perm-wide", 1180.0, 320.0);
    capture(&test, "perm-narrow", narrow.width, narrow.height);
    click_at(&mut test, "Ask first", narrow);
    capture(&test, "perm-wide-menu", 1180.0, 320.0);
    capture(&test, "perm-narrow-menu", narrow.width, narrow.height);
    click_at(&mut test, "Full access", narrow);
    assert_eq!(boards.load(&root).unwrap().permissions.as_deref(), Some("full"));
    let mut ui = surface(&test.app, narrow);
    assert!(ui.find("Full access").is_ok());
    assert!(ui.find("Auto agents").is_err());
}

#[test]
fn jam_shell_escape_only_intercepts_when_the_jam_tile_is_focused() {
    let mut test = TestApp::test("fake");
    let root = test.session("hello");
    test.prompt("ask");
    test.until("the approval waits", |app| app.sessions().active().and_then(|s| sessions::turn_status(&s.dom)) == Some("Waiting"));
    test.app.services.boards.create(&root, "lead", "ask").unwrap();
    test.command("jam.open");
    key(&mut test, Key::Named(Named::Escape), Modifiers::empty());
    assert_eq!(test.harness.seen().interrupts, 0);

    let chat = omgui_ui_core::shell::open_tab(&mut test.app, "chat");
    test.run(chat);
    key(&mut test, Key::Named(Named::Escape), Modifiers::empty());
    key(&mut test, Key::Named(Named::Escape), Modifiers::empty());
    assert_eq!(test.harness.seen().interrupts, 1);
}
