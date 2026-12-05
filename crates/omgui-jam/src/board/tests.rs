use super::*;
use omgui_util::error::Errc;
use std::sync::{Arc, Barrier};
use tokio::sync::broadcast::error::TryRecvError;

const ROOT: &str = "session-root";
const WORKER: &str = "session-worker";
const OTHER: &str = "session-other";

fn setup() -> (tempfile::TempDir, Boards) {
    let dir = tempfile::tempdir().unwrap();
    let boards = Boards::open(dir.path()).unwrap();
    boards.create(ROOT, "lead", "ask").unwrap();
    boards.join(ROOT, WORKER, "worker").unwrap();
    boards.join(ROOT, OTHER, "other").unwrap();
    (dir, boards)
}

#[test]
fn live_run_finds_older_active_run_and_ignores_terminal_or_invalid_records() {
    let (_dir, boards) = setup();
    use crate::{graph::load_source, run::{Control, Run}};
    let loaded = load_source("[[node]]\nid = 'work'\nprompt = ''", &Default::default(), Default::default()).unwrap();
    let mut active = Run::new("active", loaded.clone(), 1);
    active.start();
    boards.save_run(ROOT, "active", "top", &active.to_record()).unwrap();
    let mut ended = Run::new("ended", loaded, 1);
    ended.control(Control::Cancel, USER);
    boards.save_run(ROOT, "ended", "top", &ended.to_record()).unwrap();
    boards.save_run(ROOT, "broken", "top", "not JSON").unwrap();
    assert_eq!(boards.load(ROOT).unwrap().live_run().unwrap().id, "active");
    active.control(Control::Pause, USER);
    boards.save_run(ROOT, "active", "top", &active.to_record()).unwrap();
    assert_eq!(boards.load(ROOT).unwrap().live_run().unwrap().id, "active");
    active.control(Control::Cancel, USER);
    boards.save_run(ROOT, "active", "top", &active.to_record()).unwrap();
    assert!(boards.load(ROOT).unwrap().live_run().is_none());
}

#[test]
fn board_projects_node_links_from_the_journal() {
    let (dir, boards) = setup();
    boards.channel(ROOT, WORKER, "#workers", &[]).unwrap();
    boards.set_channel_origin(ROOT, "#workers", "stage/work").unwrap();
    boards.set_member_node(ROOT, WORKER, "run-1", "stage/work[0]").unwrap();
    drop(boards);
    let board = Boards::open(dir.path()).unwrap().load(ROOT).unwrap();
    let worker = board.member(WORKER).unwrap();
    assert_eq!(worker.node.as_deref(), Some("stage/work[0]"));
    assert_eq!(worker.run.as_deref(), Some("run-1"));
    assert_eq!(board.channels.iter().find(|channel| channel.name == "#workers").unwrap().origin.as_deref(), Some("stage/work"));
}

#[test]
fn private_threads_are_visible_only_to_members_and_user() {
    let (_dir, boards) = setup();
    assert_eq!(boards.channel(ROOT, ROOT, "#uart/impl", &[WORKER.into(), WORKER.into()]).unwrap(), [ROOT, WORKER]);
    let p = boards.post(ROOT, WORKER, Some("#uart/impl"), "Private", "Need a hand").unwrap();
    let r = boards.reply(ROOT, ROOT, &p, "On it").unwrap();
    let ids = [p.clone(), r.clone()];
    let snapshot = boards.load(ROOT).unwrap();
    assert!(!snapshot.can_see(OTHER, "#uart/impl"));
    assert_eq!(snapshot.channels_for(OTHER).iter().map(|c| c.name.as_str()).collect::<Vec<_>>(), [MAIN]);
    assert!(snapshot.titles(OTHER, None, None).is_empty());
    assert!(snapshot.read(OTHER, &ids).is_empty());
    assert!(snapshot.unread(OTHER).is_empty());
    assert_eq!(snapshot.read(USER, &ids)[0].replies[0].content, "On it");
    assert_eq!(snapshot.read(WORKER, &[r])[0].id, p);
    assert_eq!(boards.post(ROOT, OTHER, Some("#uart/impl"), "Not visible", "").unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(boards.reply(ROOT, OTHER, &p, "Not visible").unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(boards.channel(ROOT, OTHER, "#uart/impl", &[]).unwrap_err().code, Errc::PermissionDenied);
    boards.mark_read(ROOT, OTHER, &ids).unwrap();
    assert_eq!(boards.channel(ROOT, ROOT, "#uart/impl", &[OTHER.into()]).unwrap(), [OTHER]);
    assert_eq!(boards.load(ROOT).unwrap().unread(OTHER).len(), 2);
    assert_eq!(boards.channel(ROOT, ROOT, MAIN, &[]).unwrap_err().code, Errc::InvalidArgument);
}

#[test]
fn titles_show_threads_and_viewer_specific_read_and_mention_flags() {
    let (_dir, boards) = setup();
    let p = boards.post(ROOT, ROOT, None, "Note for @worker.", "Full content").unwrap();
    let second = boards.post(ROOT, ROOT, None, "Another post", "").unwrap();
    let r1 = boards.reply(ROOT, WORKER, &p, "Thanks, (@lead)!").unwrap();
    let r2 = boards.reply(ROOT, OTHER, &p, "FYI [@worker].").unwrap();
    let board = boards.load(ROOT).unwrap();
    let thread = board.post(&r2).unwrap();
    assert_eq!(thread.id, p);
    assert_eq!(thread.replies.iter().map(|r| r.id.as_str()).collect::<Vec<_>>(), [&r1, &r2]);
    let titles = board.titles(WORKER, Some(MAIN), None);
    assert_eq!(titles[0].id, second);
    let row = &titles[1];
    assert_eq!((&row.title[..], &row.author[..], row.replies), ("Note for @worker.", "lead", 2));
    assert_eq!(row.last_reply, Some(thread.replies[1].created));
    assert!(row.unread && row.mentions_me);
    let unread = board.unread(WORKER);
    assert_eq!(unread.iter().map(|row| (row.post.as_str(), row.reply.as_deref(), row.mentions_me)).collect::<Vec<_>>(),
        [(p.as_str(), None, true), (second.as_str(), None, false), (p.as_str(), Some(r2.as_str()), true)]);
    assert_eq!(board.unread(ROOT).iter().map(|row| row.mentions_me).collect::<Vec<_>>(), [true, false]);
    boards.mark_read(ROOT, WORKER, &[p.clone()]).unwrap();
    let current = boards.load(ROOT).unwrap();
    assert!(current.titles(WORKER, None, None)[1].unread);
    boards.mark_read(ROOT, WORKER, &[r2]).unwrap();
    let current = boards.load(ROOT).unwrap();
    assert!(!current.titles(WORKER, None, None)[1].unread);
    assert!(current.titles(WORKER, None, None)[1].mentions_me);
    assert_eq!(current.unread(WORKER)[0].post, second);
    assert_eq!(current.unread(ROOT).len(), 2);
}

#[test]
fn edit_and_delete_enforce_author_and_user_permissions() {
    let (_dir, boards) = setup();
    let p = boards.post(ROOT, ROOT, None, "Original @worker", "First").unwrap();
    let r = boards.reply(ROOT, WORKER, &p, "Original reply").unwrap();
    assert_eq!(boards.edit(ROOT, WORKER, &p, Some("No"), None).unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(boards.edit(ROOT, USER, &r, None, Some("No")).unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(boards.edit(ROOT, WORKER, &r, Some("No title"), None).unwrap_err().code, Errc::InvalidArgument);
    assert_eq!(boards.delete(ROOT, ROOT, &r).unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(boards.delete(ROOT, OTHER, &p).unwrap_err().code, Errc::PermissionDenied);
    boards.edit(ROOT, ROOT, &p, Some("Revised"), Some("Read this, @other.")).unwrap();
    boards.edit(ROOT, WORKER, &r, None, Some("Revised reply")).unwrap();
    let board = boards.load(ROOT).unwrap();
    let post = board.post(&p).unwrap();
    assert_eq!((&post.title[..], &post.content[..], &post.mentions[..]), ("Revised", "Read this, @other.", &["other".to_owned()][..]));
    assert!(post.edited.is_some() && post.replies[0].edited.is_some());
    assert_eq!(post.replies[0].content, "Revised reply");
    boards.delete(ROOT, USER, &r).unwrap();
    assert!(boards.load(ROOT).unwrap().post(&p).unwrap().replies.is_empty());
    let later = boards.reply(ROOT, WORKER, &p, "Still one level").unwrap();
    assert_eq!(boards.reply(ROOT, ROOT, &later, "Cannot nest").unwrap_err().code, Errc::InvalidArgument);
    boards.delete(ROOT, ROOT, &p).unwrap();
    let board = boards.load(ROOT).unwrap();
    assert!(board.post(&p).is_none() && board.post(&later).is_none());
}

#[test]
fn length_limits_distinguish_title_chars_and_content_bytes() {
    let (_dir, boards) = setup();
    for title in ["".into(), "  ".into(), "two\r\nlines".into(), "two\u{2028}lines".into(), "é".repeat(TITLE_MAX + 1)] {
        assert_eq!(boards.post(ROOT, ROOT, None, &title, "").unwrap_err().code, Errc::InvalidArgument);
    }
    let title = "é".repeat(TITLE_MAX);
    let content = "é".repeat(CONTENT_MAX / 2);
    let p = boards.post(ROOT, ROOT, None, &title, &content).unwrap();
    boards.reply(ROOT, ROOT, &p, &content).unwrap();
    let oversized = format!("{content}x");
    assert_eq!(boards.post(ROOT, ROOT, None, &title, &oversized).unwrap_err().code, Errc::InvalidArgument);
    assert_eq!(boards.reply(ROOT, ROOT, &p, &oversized).unwrap_err().code, Errc::InvalidArgument);
    assert_eq!(boards.edit(ROOT, ROOT, &p, None, Some(&oversized)).unwrap_err().code, Errc::InvalidArgument);
    assert_eq!(boards.load(ROOT).unwrap().post(&p).unwrap().content, content);
}

#[test]
fn racing_posts_from_two_handles_are_both_kept_and_announced() {
    let (dir, boards) = setup();
    let other = Boards::open(dir.path()).unwrap();
    let start = Barrier::new(2);
    let mut events = other.subscribe();
    let (first, second) = std::thread::scope(|scope| {
        let first = scope.spawn(|| {
            start.wait();
            boards.post(ROOT, ROOT, None, "One", "First content").unwrap()
        });
        let second = scope.spawn(|| {
            start.wait();
            other.post(ROOT, WORKER, None, "Two", "Second content").unwrap()
        });
        (first.join().unwrap(), second.join().unwrap())
    });
    assert_ne!(first, second);
    let snapshot = other.load(ROOT).unwrap();
    assert_eq!(snapshot.post(&first).unwrap().content, "First content");
    assert_eq!(snapshot.post(&second).unwrap().content, "Second content");
    for post in &snapshot.posts {
        let Event::Posted { root, post: id, .. } = events.try_recv().unwrap() else { panic!("expected a post event") };
        assert_eq!(root, ROOT);
        assert_eq!(id, post.id);
    }
    assert_eq!(events.try_recv(), Err(TryRecvError::Empty));
}

#[test]
fn board_and_runs_reload_from_journal_with_members_and_read_sets() {
    let dir = tempfile::tempdir().unwrap();
    let (post, reply) = {
        let boards = Boards::open(dir.path()).unwrap();
        let mut events = boards.subscribe();
        assert!(boards.create(ROOT, USER, "ask").unwrap());
        assert_eq!(events.try_recv().unwrap(), Event::Created { root: ROOT.into() });
        assert!(!boards.create(ROOT, "other label", "full").unwrap());
        assert_eq!(events.try_recv(), Err(TryRecvError::Empty));
        assert_eq!(boards.join(ROOT, WORKER, USER).unwrap(), "user-3");
        assert_eq!(boards.join(ROOT, WORKER, "another").unwrap(), "user-3");
        boards.status(ROOT, WORKER, Some("Checking"), None).unwrap();
        boards.status(ROOT, WORKER, None, Some(AutoState::Waiting)).unwrap();
        boards.channel(ROOT, ROOT, "#rtl", &[WORKER.into()]).unwrap();
        let post = boards.post(ROOT, WORKER, Some("#rtl"), "Result", "@user, see this").unwrap();
        let reply = boards.reply(ROOT, USER, &post, "Looking now").unwrap();
        boards.mark_read(ROOT, USER, &[post.clone()]).unwrap();
        boards.save_run(ROOT, "run-1", "rtl", r#"{"status":"running"}"#).unwrap();
        assert!(boards.load(ROOT).unwrap().runs[0].layout.is_none());
        boards.save_layout(ROOT, "run-1", r#"{"review":[2.5,1]}"#).unwrap();
        boards.save_run(ROOT, "run-1", "rtl", r#"{"status":"done"}"#).unwrap();
        (post, reply)
    };
    let boards = Boards::open(dir.path()).unwrap();
    assert!(boards.exists(ROOT));
    assert_eq!(boards.roots().unwrap(), [ROOT]);
    let board = boards.load(ROOT).unwrap();
    assert!(Arc::ptr_eq(&board, &boards.load(ROOT).unwrap()));
    assert_eq!(board.root, ROOT);
    assert_eq!(board.label(ROOT), "user-2");
    let worker = board.member(WORKER).unwrap();
    assert_eq!(worker.status.as_deref(), Some("Checking"));
    assert_eq!(worker.state, Some(AutoState::Waiting));
    let thread = board.post(&reply).unwrap();
    assert_eq!((thread.id.as_str(), thread.channel.as_str(), thread.content.as_str()), (post.as_str(), "#rtl", "@user, see this"));
    assert_eq!(thread.replies[0].content, "Looking now");
    assert!(board.unread(USER).is_empty());
    let run = &board.runs[0];
    assert_eq!((run.id.as_str(), run.graph.as_str(), run.record.as_str(), run.layout.as_deref()),
        ("run-1", "rtl", r#"{"status":"done"}"#, Some(r#"{"review":[2.5,1]}"#)));
    assert_eq!(boards.load("absent").unwrap_err().code, Errc::NotFound);
}

#[test]
fn mentions_accept_scoped_labels_and_ignore_punctuation_duplicates_and_addresses() {
    let text = "👋 [@soc/uart[2]@3] and (@lead.), @lead! mail me@host.example; @x_y-z.@2";
    assert_eq!(mentions(text), ["soc/uart[2]@3", "lead", "x_y-z.@2"]);
    assert_eq!(mention_ranges(text).map(|range| &text[range]).collect::<Vec<_>>(),
        ["@soc/uart[2]@3", "@lead", "@lead", "@x_y-z.@2"]);
}

#[test]
fn command_approval_is_idempotent_and_scoped_to_the_board() {
    let (dir, boards) = setup();
    boards.create("separate", "lead", "ask").unwrap();
    let mut events = boards.subscribe();
    let command = r#"["project","argv","test-tool","arg with space"]"#;
    boards.approve_command(ROOT, command).unwrap();
    boards.approve_command(ROOT, command).unwrap();
    assert_eq!(events.try_recv(), Ok(Event::Approved { root: ROOT.into() }));
    assert_eq!(events.try_recv(), Err(TryRecvError::Empty));
    drop(boards);
    let boards = Boards::open(dir.path()).unwrap();
    assert_eq!(boards.load(ROOT).unwrap().approved, [command]);
    assert!(boards.load("separate").unwrap().approved.is_empty());
}
