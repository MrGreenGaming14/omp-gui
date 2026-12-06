use std::collections::{HashMap, HashSet};
use std::fmt::Write as _;
use std::sync::Arc;

use iced::{Subscription, Task};
use omgui_bus::SessionId;
use omgui_contracts::harness::Prompt;
use omgui_jam::{USER, board::{Board, Event, Unread}};
use omgui_ui_core::{app::{App, Message}, watch::watch};
use omgui_ui_session::sessions::{self, StateAccess as _};

use super::{Msg, interop, root_of, runner};
use crate::tools::StateAccess as _;

#[derive(Default)]
pub(super) struct Queue(HashMap<String, Pending>);

struct Pending { root: String, pings: Vec<Arc<String>>, capacity_blocked: bool }

pub(super) fn subscription(app: &App) -> Subscription<Message> {
    let boards = app.services.boards.clone();
    watch("tools.jam.board", move || boards.subscribe(), |event| event.ok().map(|event| Message::from(Msg::JamBoard(event))))
}

pub(in crate::tools) fn event(app: &mut App, event: Event) -> Task<Message> {
    let (root, author, channel, mentions, post, reply, direct) = match event {
        Event::Posted { root, post, channel, author, mentions } if !mentions.is_empty() => (root, author, channel, mentions, Some(post), None, Vec::new()),
        Event::Replied { root, post, reply, channel, author, post_author, mentions } => (root, author, channel, mentions, Some(post), Some(reply), vec![post_author]),
        Event::Channel { root, name, by, added } => (root, by, name, Vec::new(), None, None, added),
        _ => return Task::none(),
    };
    let Ok(board) = app.services.boards.load(&root) else { return Task::none() };
    let mut seen = HashSet::new();
    let channel_add = post.is_none().then_some(channel.as_str());
    let targets: Vec<_> = direct.iter().map(String::as_str).chain(mentions.iter().filter_map(|label| board.by_label(label).map(|member| member.id.as_str())))
        .filter(|&id| id != USER && id != author && board.can_see(id, &channel) && seen.insert(id)
            && !runner::suppress_ping(app, id, channel_add)).collect();
    if targets.is_empty() { return Task::none(); }
    let label = board.label(&author);
    let notice = if let Some(post) = post {
        let Some(thread) = board.post(&post) else { return Task::none() };
        if let Some(reply) = reply {
            format!("{channel} {post}/{reply} @{} replied: {}", label, thread.title)
        } else {
            format!("{channel} {post} @{} mentioned you: {}", label, thread.title)
        }
    } else { format!("@{label} added you to {channel}.") };
    let notice = Arc::new(notice);
    let queue = &mut app.tools_mut().jam.pings.0;
    for &id in &targets {
        let pending = queue.entry(id.to_owned()).or_insert_with(|| Pending { root: root.clone(), pings: Vec::new(), capacity_blocked: false });
        if pending.root != root {
            pending.root.clone_from(&root);
            pending.capacity_blocked = false;
            pending.pings.clear();
        }
        pending.pings.push(Arc::clone(&notice));
    }
    Task::batch(targets.into_iter().map(|id| release(app, &SessionId::from(id))))
}

pub(super) fn discard(app: &mut App, member: &str) { app.tools_mut().jam.pings.0.remove(member); }

pub(super) fn release(app: &mut App, id: &SessionId) -> Task<Message> {
    let member = id.as_str();
    let Some(pending) = app.tools().jam.pings.0.get(member) else { return Task::none() };
    if runner::suppress_ping(app, member, None) {
        discard(app, member);
        return Task::none();
    }
    let Some(session) = app.sessions().get(member) else { return Task::none() };
    if session.live_harness().is_none() || session.busy() || session.with_journal(sessions::dom_busy) { return Task::none(); }
    if root_of(app, member).as_deref() != Some(pending.root.as_str()) {
        discard(app, member);
        return Task::none();
    }
    let sender = match sessions::reserve_notice(app, id) {
        Ok(sender) => sender,
        Err(wait) => return wait,
    };
    let reserved = interop::reserve_turn(app, member).is_ok();
    let queue = &mut app.tools_mut().jam.pings.0;
    if !reserved {
        queue.get_mut(member).expect("pending pings").capacity_blocked = true;
        return Task::none();
    }
    let pending = queue.remove(member).expect("pending pings");
    let mut text = String::from("Jam board pings:");
    for ping in pending.pings { let _ = write!(text, "\n- {ping}"); }
    let context = notice_context(app, member);
    sessions::send_notice(app, id.clone(), Prompt { text, context, by: "jam".into(), ..Default::default() }, sender)
}

pub(in crate::tools) fn release_blocked(app: &mut App, skip: &SessionId) -> Task<Message> {
    let blocked: Vec<_> = app.tools().jam.pings.0.iter().filter(|(member, pending)| pending.capacity_blocked && member.as_str() != skip.as_str())
        .map(|(member, _)| SessionId::from(member.as_str())).collect();
    Task::batch(blocked.into_iter().map(|id| release(app, &id)))
}

/// The unread digest a delegated member's notice carries as context. Root notices get it from before_send.
pub fn notice_context(app: &mut App, member: &str) -> Vec<omgui_contracts::harness::ContextBlock> {
    if !app.sessions().get(member).is_some_and(|session| session.is_delegated()) { return Vec::new(); }
    let Some(root) = root_of(app, member) else { return Vec::new() };
    if super::board::join(app, &root, member).is_err() { return Vec::new(); }
    app.services.boards.load(&root).map(|board| vec![omgui_contracts::harness::ContextBlock::Note(unread_digest(&board, member))]).unwrap_or_default()
}

pub(super) fn unread_digest(board: &Board, member: &str) -> String {
    digest(&board.unread(member))
}

fn digest(unread: &[Unread]) -> String {
    const MAX: usize = 10;
    let mut text = format!("Jam board: {} unread", unread.len());
    for item in unread.iter().take(MAX) {
        let _ = write!(text, "\n- {} {}", item.channel, item.post);
        if let Some(reply) = &item.reply { let _ = write!(text, "/{reply}"); }
        let _ = write!(text, " @{}: {}", item.author, item.title);
        if item.mentions_me { text.push_str(" [mentions you]"); }
    }
    if unread.len() > MAX { let _ = write!(text, "\n+{} more", unread.len() - MAX); }
    text
}

#[cfg(test)]
mod tests {
    use super::{Unread, digest};

    #[test]
    fn formats_unread_threads_and_caps_the_digest() {
        assert_eq!(digest(&[]), "Jam board: 0 unread");

        let unread: Vec<_> = (0..12).map(|i| Unread { post: format!("p{i}"), reply: (i == 1).then(|| "r14".into()),
            channel: "#main".into(), title: format!("Title {i}"), author: "lead".into(), mentions_me: i == 1, created: i }).collect();
        let text = digest(&unread);
        assert!(text.starts_with("Jam board: 12 unread\n- #main p0 @lead: Title 0\n- #main p1/r14 @lead: Title 1 [mentions you]"));
        assert!(text.ends_with("\n- #main p9 @lead: Title 9\n+2 more"));
        assert!(!text.contains("Title 10"));
    }
}
