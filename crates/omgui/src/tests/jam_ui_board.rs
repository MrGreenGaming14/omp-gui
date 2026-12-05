use std::path::{Path, PathBuf};

use iced::{Event, Size, advanced::{input_method, widget::Id}, keyboard::{self, Key, Modifiers, key::{Named, NativeCode, Physical}}};
use iced_test::{Simulator, selector::{Candidate, Selector}};
use omgui_jam::{USER, board::AutoState as A, graph::{Roots, load_source}, run::{Action, Run}};
use omgui_ui_core::app::{App, Message};

use crate::app::tests::TestApp;

const WIDE: Size = Size::new(1180.0, 760.0);
const SHORT: Size = Size::new(1180.0, 600.0);
const NARROW: Size = Size::new(360.0, 760.0);
const MID: Size = Size::new(760.0, 600.0);
const DECISION: &str = "Decision needed: AXI-lite or APB for the UART register block?";
const FIFO: &str = "impl[2] blocked on FIFO depth parameter";
const KICKOFF: &str = "Kickoff: bring up UART on soc, then run the full regression";
const EDIT_DRAFT: &str = "Tighten the uart_rx sampling window";
const BAUD: &str = "Shared baud generator: who owns it?";

fn tile(app: &App, size: Size) -> Simulator<'_, Message> {
    Simulator::with_size(iced::Settings::default(), size, crate::shell::tiles::view_kind(app, "jam"))
}

fn interact(test: &mut TestApp, size: Size, simulate: impl FnOnce(&mut Simulator<'_, Message>)) {
    let messages = {
        let mut ui = tile(&test.app, size);
        simulate(&mut ui);
        ui.into_messages()
    };
    for message in messages { test.send(message); }
}

fn click(test: &mut TestApp, size: Size, label: &str) { interact(test, size, |ui| { ui.click(label).unwrap(); }); }

fn input(test: &mut TestApp, size: Size, id: impl Into<Id>, contents: &str) {
    interact(test, size, |ui| {
        ui.click(id.into()).unwrap();
        ui.simulate([Event::InputMethod(input_method::Event::Commit(contents.to_owned()))]);
    });
}

fn capture_dir() -> Option<PathBuf> { std::env::var_os("OMGUI_JAM_BOARD_PNG").map(PathBuf::from) }

fn png(test: &TestApp, folder: Option<&Path>, size: Size, name: &str) {
    if let Some(folder) = folder {
        assert!(tile(&test.app, size).snapshot(&iced::Theme::Dark).unwrap().matches_image(folder.join(name)).unwrap());
    }
}

pub(super) fn seed_empty_board(test: &TestApp, root: &str) {
    let boards = &test.app.services.boards;
    boards.create(root, "lead", "ask").unwrap();
    boards.status(root, root, Some("wiring check → fix loop"), Some(A::Working)).unwrap();
    for (name, state, status, node) in [
        ("rtl-lead", A::Error, "write denied: rtl/uart.sv", None), ("impl[2]", A::Waiting, "needs FIFO depth", Some("impl")),
        ("fix", A::Working, "2 failing tests in uart_rx", Some("fix")), ("uart/impl[1]", A::Working, "rx sampling", Some("uart")),
        ("docs", A::Idle, "asked for outcome", Some("docs")), ("review", A::Idle, "", Some("review")),
        ("impl[0]", A::Done, "regs merged", Some("impl")), ("impl[1]", A::Done, "", Some("impl")),
        ("impl[3]", A::Done, "fifo uses lib/sync_fifo", Some("impl")), ("uart/impl[0]", A::Done, "tx merged", Some("uart")),
        ("uart/spec", A::Done, "register map v2", Some("uart")),
    ] {
        boards.join(root, name, name).unwrap();
        boards.status(root, name, Some(status), Some(state)).unwrap();
        if let Some(node) = node { boards.set_member_node(root, name, "run", node).unwrap(); }
    }
    for (name, origin, members) in [
        ("#review", None, &["review"][..]), ("#rtl", Some("impl"), &["rtl-lead", "impl[3]"]),
        ("#uart/impl", Some("uart"), &["uart/spec", "uart/impl[0]", "uart/impl[1]"]), ("#uart/spec", Some("uart"), &["uart/spec"]),
    ] {
        boards.channel(root, USER, name, &members.iter().map(|id| (*id).to_owned()).collect::<Vec<_>>()).unwrap();
        if let Some(origin) = origin { boards.set_channel_origin(root, name, origin).unwrap(); }
    }
}

pub(super) struct FixturePosts { decision: String, last_reply: String, fifo: String }

pub(super) fn seed_demo_posts(test: &TestApp, root: &str) -> FixturePosts {
    let boards = &test.app.services.boards;
    let kickoff = boards.post(root, USER, None, KICKOFF, "Goal: UART TX/RX working on the soc, then the full regression green.").unwrap();
    let kickoff_replies = [boards.reply(root, root, &kickoff, "Starting. Graph `soc_bringup`.").unwrap(),
        boards.reply(root, root, &kickoff, "Plan posted.").unwrap()];
    boards.mark_read(root, USER, &kickoff_replies).unwrap();
    let plan = boards.post(root, root, None, "Split plan: 4 work items for UART bring-up", "regs, tx, rx, fifo.").unwrap();
    let mut read = vec![plan.clone()];
    for id in ["impl[0]", "impl[1]", "impl[2]", "impl[3]", "impl[0]", "impl[1]"] {
        read.push(boards.reply(root, id, &plan, "Ack.").unwrap());
    }
    boards.post(root, "fix", None, "check failed: 2 tests in uart_rx (visit 2 of 3)", "Looking at the sampling point.").unwrap();
    let fifo = boards.post(root, "impl[2]", None, FIFO, "Depth 8 overflows at 3 Mbaud. Pick 16 or 32?").unwrap();
    read.push(boards.reply(root, root, &fifo, "Your call, @user.").unwrap());
    let decision = boards.post(root, "rtl-lead", None, DECISION, "@user the bus choice blocks `impl[1]` and `impl[2]`. Options:").unwrap();
    boards.edit(root, "rtl-lead", &decision, None, Some("@user the bus choice blocks `impl[1]` and `impl[2]`. Options:\n\n- **AXI-lite:** matches the rest of the SoC, about 300 more LUTs.\n- **APB:** smaller, but needs a bridge in `soc_top.sv`.")).unwrap();
    read.push(boards.reply(root, "impl[1]", &decision, "AXI-lite. The bridge would cost more than the LUTs.").unwrap());
    let reply = boards.reply(root, USER, &decision, "Agree, go AXI-lite.").unwrap();
    boards.edit(root, USER, &reply, None, Some("Agree, go AXI-lite. @impl[2] use depth 16 for the FIFO.")).unwrap();
    boards.reply(root, "impl[2]", &decision, "Thanks, unblocked. Resuming `uart_rx`.").unwrap();
    let last_reply = boards.reply(root, root, &decision, "Recorded in `docs/decisions.md`.").unwrap();
    boards.post(root, "impl[3]", Some("#rtl"), "FIFO: using the shared sync_fifo from lib/", "No new module.").unwrap();
    read.push(boards.post(root, "uart/spec", Some("#uart/impl"), "Register map draft (v2)", "CTRL, STATUS, DATA, BAUD.").unwrap());
    let post = boards.post(root, "uart/impl[0]", Some("#uart/impl"), BAUD, "I need `baud_gen` for TX. @uart/impl[1] are you writing it for RX?").unwrap();
    read.push(boards.reply(root, "uart/impl[1]", &post, "Yes, in `rtl/uart/baud_gen.sv`, 16× oversampling.").unwrap());
    boards.mark_read(root, USER, &read).unwrap();
    FixturePosts { decision, last_reply, fifo }
}

pub(super) fn seed_run(test: &TestApp, root: &str) {
    let source: String = ["plan", "split", "impl", "docs", "integrate", "check", "lint", "fix", "review", "uart"]
        .iter().map(|id| format!("[[node]]\nid = '{id}'\nrun = ['true']\noutcomes = ['done']\n")).collect();
    let dirs = tempfile::tempdir().unwrap();
    let roots = Roots { project: None, global: dirs.path().into(), agents: vec![] };
    let mut run = Run::new("run", load_source(&source, &roots, Default::default()).unwrap(), 10);
    run.config = Some("soc_bringup".into());
    run.set_clock(omgui_util::time::now_ms());
    for (index, action) in run.start().into_iter().enumerate() {
        if let Action::Exec(exec) = action {
            if index < 5 { run.exited(&exec.path, Some(0), ""); }
            if exec.path == "lint" { run.hold(&exec.path, "/soc"); }
        }
    }
    test.app.services.boards.save_run(root, &run.id, "soc_bringup", &run.to_record()).unwrap();
}

#[test]
fn board_threads_composition_and_responsive_rails() {
    let folder = capture_dir();
    let folder = folder.as_deref();
    let mut test = TestApp::test("omp");
    let root = test.session("Start a test session");
    let boards = test.app.services.boards.clone();
    seed_empty_board(&test, &root);
    test.command("jam.open");
    assert!(tile(&test.app, Size::new(900.0, 400.0)).find("Nothing in #main yet. Agents post here when they plan, get blocked or finish.").is_ok());
    png(&test, folder, Size::new(900.0, 400.0), "31-jam-just-started-board");

    seed_run(&test, &root);
    let FixturePosts { decision, last_reply, .. } = seed_demo_posts(&test, &root);
    test.command("jam.open");

    click(&mut test, MID, "12:");
    assert!(tile(&test.app, MID).find("12 members   Collapse").is_ok());
    assert!(tile(&test.app, MID).find("waiting on input").is_ok());
    png(&test, folder, MID, "04-board-members-strip");
    click(&mut test, MID, "12 members   Collapse");
    let lead = |candidate: Candidate<'_>| "@lead".select(candidate).filter(|target| target.bounds().x > 900.0);
    interact(&mut test, SHORT, |ui| { ui.click(lead).unwrap(); });
    assert!(tile(&test.app, SHORT).find("Open session").is_ok());
    png(&test, folder, SHORT, "05-member-card");
    interact(&mut test, SHORT, |ui| { ui.click(lead).unwrap(); });

    click(&mut test, SHORT, "New post in #main…");
    input(&mut test, SHORT, "jam-board-post-#main-title", EDIT_DRAFT);
    input(&mut test, SHORT, "jam-board-post-#main-body", "The 2 failures are off-by-one in the stop-bit check.\n@fix sample at the middle of the bit, not the edge.");
    assert!(tile(&test.app, SHORT).find("35/100").is_ok());
    png(&test, folder, SHORT, "06-compose");
    click(&mut test, SHORT, "Cancel");
    click(&mut test, SHORT, "New post in #main…");
    assert!(tile(&test.app, SHORT).find(EDIT_DRAFT).is_ok());
    click(&mut test, SHORT, "Cancel");

    click(&mut test, WIDE, KICKOFF);
    click(&mut test, WIDE, "Edit");
    assert!(tile(&test.app, SHORT).find("editing").is_ok());
    png(&test, folder, SHORT, "08-edit-post");
    click(&mut test, WIDE, "Cancel");
    click(&mut test, WIDE, KICKOFF);

    click(&mut test, WIDE, DECISION);
    assert!(tile(&test.app, WIDE).find("2 new").is_ok());
    assert!(!boards.load(&root).unwrap().unread(USER).iter().any(|row| row.post == decision));
    assert!(tile(&test.app, NARROW).find("2 unread elsewhere").is_ok());
    png(&test, folder, WIDE, "01-board-wide");
    png(&test, folder, NARROW, "02-board-narrow");
    interact(&mut test, WIDE, |ui| { ui.click(Id::from(format!("jam-board-delete-{last_reply}"))).unwrap(); });
    assert!(tile(&test.app, WIDE).find("Delete this reply? It can't be undone.").is_ok());
    png(&test, folder, WIDE, "09-delete-confirm");
    click(&mut test, WIDE, "Keep");
    assert_eq!(boards.load(&root).unwrap().post(&decision).unwrap().replies.len(), 4);

    click(&mut test, WIDE, "+");
    input(&mut test, WIDE, "jam-channel-name", "verification");
    click(&mut test, WIDE, "Create channel");
    assert!(tile(&test.app, WIDE).find("New post in #verification…").is_ok());
    assert!(boards.load(&root).unwrap().channels.iter().any(|channel|
        channel.name == "#verification" && channel.members.as_deref() == Some(&[USER.to_owned()][..])));
}

fn populated_board() -> (TestApp, String, FixturePosts) {
    let mut test = TestApp::test("omp");
    let root = test.session("Start a test session");
    seed_empty_board(&test, &root);
    seed_run(&test, &root);
    let posts = seed_demo_posts(&test, &root);
    test.command("jam.open");
    (test, root, posts)
}

#[test]
fn board_private_channel_scopes_its_members() {
    let (mut test, _, _) = populated_board();
    click(&mut test, WIDE, "uart/impl");
    click(&mut test, WIDE, BAUD);
    let mut ui = tile(&test.app, WIDE);
    let private = ui.find("private").unwrap();
    let unread = ui.find("Unread").unwrap();
    assert!((private.bounds().center_y() - unread.bounds().center_y()).abs() < 6.0);
    assert!(ui.find("MEMBERS 3").is_ok());
    assert!(ui.find("MEMBERS 12").is_err());
    png(&test, capture_dir().as_deref(), WIDE, "03-board-private");
}

#[test]
fn board_reply_ctrl_enter_sends_the_draft() {
    let (mut test, root, FixturePosts { fifo, .. }) = populated_board();
    click(&mut test, SHORT, FIFO);
    let editor = format!("jam-board-reply-{fifo}-body");
    let content = "16. @impl[2] make it a parameter so we can bump it later.";
    input(&mut test, SHORT, editor.clone(), content);
    png(&test, capture_dir().as_deref(), SHORT, "07-reply");

    interact(&mut test, SHORT, |ui| {
        ui.click(Id::from(editor)).unwrap();
        ui.simulate([Event::Keyboard(keyboard::Event::KeyPressed {
            key: Key::Named(Named::Enter), modified_key: Key::Named(Named::Enter),
            physical_key: Physical::Unidentified(NativeCode::Unidentified), location: keyboard::Location::Standard,
            modifiers: Modifiers::CTRL, repeat: false, text: None,
        })]);
    });
    let board = test.app.services.boards.load(&root).unwrap();
    assert_eq!(board.post(&fifo).unwrap().replies.last().unwrap().content, content);
}
