use std::collections::HashSet;
use std::fmt::Write as _;

use omgui_core::{Dom, attr};
use omgui_jam::{MAIN, board::Board, graph, run::{NodeState, Run}};
use omgui_ui_core::app::App;
use omgui_ui_session::sessions::StateAccess as _;
use schemars::JsonSchema;
use serde::Deserialize;

use super::{Op, interop, runner};

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct TitlesArgs { channel: Option<String>, since: Option<i64> }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct ReadArgs { ids: Vec<String> }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct PostArgs { title: String, content: String, channel: Option<String> }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct EditArgs { id: String, title: Option<String>, content: Option<String> }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct ReplyArgs { post_id: String, content: String }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct StatusArgs { text: String }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct ChannelArgs { name: String, members: Vec<String> }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct GraphArgs { run: Option<String> }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct GraphWriteArgs { pub(super) toml: String, pub(super) run: Option<String>, #[serde(default)] pub(super) paused: bool }

pub(super) fn handle(app: &App, root: &str, caller: &str, op: Op) -> Result<String, String> {
    let boards = &app.services.boards;
    let err = |error: omgui_util::error::Error| error.to_string();
    Ok(match op {
        Op::Titles(args) => {
            let board = boards.load(root).map_err(err)?;
            let mapped = args.channel.as_deref().and_then(|channel| mapped_main(app, caller, channel));
            titles(&board, caller, mapped.as_deref().or(args.channel.as_deref()), args.since)
        }
        Op::Read(args) => {
            let board = boards.load(root).map_err(err)?;
            let threads = board.read(caller, &args.ids);
            if threads.is_empty() { return Ok("No visible threads found.".into()); }
            let mut text = String::new();
            let mut ids = Vec::new();
            for post in threads {
                if !ids.is_empty() { text.push_str("\n\n"); }
                let _ = write!(text, "{} {} @{}: {}\n\n{}", post.channel, post.id, board.label(&post.author), post.title, post.content);
                ids.push(post.id.clone());
                for reply in &post.replies {
                    let _ = write!(text, "\n\n{} (reply to {}) @{}:\n\n{}", reply.id, post.id, board.label(&reply.author), reply.content);
                    ids.push(reply.id.clone());
                }
            }
            boards.mark_read(root, caller, &ids).map_err(err)?;
            text
        }
        Op::Post(args) => {
            let mapped = mapped_main(app, caller, args.channel.as_deref().unwrap_or(MAIN));
            let channel = mapped.as_deref().or(args.channel.as_deref()).unwrap_or(MAIN);
            let id = boards.post(root, caller, Some(channel), &args.title, &args.content).map_err(err)?;
            format!("Posted {id} in {channel}.")
        }
        Op::Edit(args) => {
            boards.edit(root, caller, &args.id, args.title.as_deref(), args.content.as_deref()).map_err(err)?;
            format!("Edited {}.", args.id)
        }
        Op::Reply(args) => {
            let id = boards.reply(root, caller, &args.post_id, &args.content).map_err(err)?;
            format!("Posted {id} in thread {}.", args.post_id)
        }
        Op::Status(args) => {
            boards.status(root, caller, Some(&args.text), None).map_err(err)?;
            "Updated your status.".into()
        }
        Op::Channel(args) => {
            let board = boards.load(root).map_err(err)?;
            let members = args.members.iter().map(|name| {
                name.strip_prefix('@').and_then(|label| board.by_label(label)).map(|member| member.id.clone())
                    .ok_or_else(|| format!("Unknown member label {name:?}. Use @labels from board_titles."))
            }).collect::<Result<Vec<_>, _>>()?;
            boards.channel(root, caller, &args.name, &members).map_err(err)?;
            format!("Channel {} is ready.", args.name)
        }
        Op::Graph(args) => {
            let board = boards.load(root).map_err(err)?;
            graph_text(&board, args.run.as_deref())?
        }
        Op::Done(_) | Op::GraphWrite(_) => unreachable!("the runner handles jam_done and jam_graph_write"),
    })
}

fn graph_text(board: &Board, id: Option<&str>) -> Result<String, String> {
    let entry = match id {
        Some(id) => board.runs.iter().find(|entry| entry.id == id).ok_or_else(|| format!("No jam run with ID {id:?}."))?,
        None => match board.runs.last() {
            Some(entry) => entry,
            None => return Ok("No jam runs yet. The lead can start one with jam_graph_write(toml); the user can also create one in the Jam tile.".into()),
        },
    };
    let run = Run::from_record(&entry.record)?;
    let graph = run.loaded.top();
    let mut text = format!("Run {} ({:?})\n\n```toml\n{}```\n\nNode states:", entry.id, run.status, graph::to_toml(graph));
    let mut visited = HashSet::new();
    for node in &run.nodes {
        let _ = write!(text, "\n- {}: {:?}; visit {}; outcome: {}", node.path, node.state, node.visit, node.outcome.as_deref().unwrap_or("none"));
        if node.state == NodeState::Held && let Some(exec) = run.held_exec(&node.path) {
            text.push_str("; waiting for user approval");
            if let Some(argv) = &exec.argv { let _ = write!(text, "; argv: {argv:?}"); }
            if let Some(shell) = &exec.shell { let _ = write!(text, "; shell: {shell:?}"); }
        }
        if node.instance.is_empty() { visited.insert(node.node.as_str()); }
    }
    for node in &graph.nodes {
        if !visited.contains(node.id.as_str()) {
            let _ = write!(text, "\n- {}: Waiting; visit 0; outcome: none", node.id);
        }
    }
    if graph.nodes.is_empty() && run.nodes.is_empty() { text.push_str(" none"); }
    Ok(text)
}

fn mapped_main(app: &App, caller: &str, channel: &str) -> Option<String> {
    (channel == MAIN).then(|| runner::main_of(app, caller)).flatten()
}

fn titles(board: &Board, caller: &str, channel: Option<&str>, since: Option<i64>) -> String {
    let mut text = String::from("Visible channels:");
    for channel in board.channels_for(caller) { let _ = write!(text, " {}", channel.name); }
    text.push_str("\n\nMember status:");
    for member in &board.members {
        let _ = write!(text, "\n- @{}", member.label);
        if let Some(state) = member.state { let _ = write!(text, " [{}]", state.as_str()); }
        if let Some(status) = &member.status { let _ = write!(text, ": {status}"); }
    }
    text.push_str("\n\nPost titles:");
    let rows = board.titles(caller, channel, since);
    if rows.is_empty() { text.push_str(" none"); }
    for row in rows {
        let _ = write!(text, "\n- {} {} @{}: {} (replies: {}, created: {}, unread: {}, mentions you: {}",
            row.channel, row.id, row.author, row.title, row.replies, row.created, row.unread, row.mentions_me);
        if let Some(last) = row.last_reply { let _ = write!(text, ", last reply: {last}"); }
        text.push(')');
    }
    text
}

pub(super) fn join(app: &mut App, root: &str, caller: &str) -> Result<(), String> {
    let board = app.services.boards.load(root).map_err(|error| error.to_string())?;
    if board.member(caller).is_some() {
        super::remember(app, root, caller);
        return Ok(());
    }
    let name = if caller == root { "lead".to_owned() } else { member_slug(app, caller) };
    super::join_as(app, root, caller, &name)
}

fn member_slug(app: &App, caller: &str) -> String {
    let Some(session) = app.sessions().get(caller) else { return "agent".into() };
    let Some((parent, title)) = session.with_journal(|dom| dom.root().map(|node| {
        (node.str_attr(attr::PARENT_SESSION).map(str::to_owned), node.str_attr(attr::TITLE).map(label_slug))
    })) else { return "agent".into() };
    let role = parent.and_then(|parent| {
        let from_parent = |dom: &Dom| interop::task_job(dom, caller).and_then(|job| job.str_attr(attr::AGENT)).map(label_slug);
        match app.sessions().get(&parent) {
            Some(session) => session.with_journal(from_parent),
            None => from_parent(app.services.library.load(&parent).ok()?.as_ref()),
        }
    });
    role.or(title).unwrap_or_else(|| "agent".into())
}

pub fn label_slug(text: &str) -> String {
    let mut label = String::new();
    let mut separator = false;
    for byte in text.bytes() {
        if byte.is_ascii_alphanumeric() {
            if separator && !label.is_empty() { label.push('-'); }
            label.push(char::from(byte.to_ascii_lowercase()));
            separator = false;
        } else { separator = true; }
    }
    if label.is_empty() { label.push_str("agent"); }
    label
}

#[cfg(test)]
mod tests {
    use super::label_slug;

    #[test]
    fn slug_makes_titles_and_roles_mentionable() {
        assert_eq!(label_slug("  Review: Build / API #2  "), "review-build-api-2");
        assert_eq!(label_slug("  @QC__review--notes!"), "qc-review-notes");
        assert_eq!(label_slug("🎸 ..."), "agent");
    }
}
