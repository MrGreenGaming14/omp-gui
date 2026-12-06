pub mod board;
pub mod exec;
pub mod pings;
pub mod runner;

use std::collections::{BTreeMap, HashMap};
use std::fmt::Write as _;
use std::sync::Arc;

use iced::{Subscription, Task};
use omgui_bus::SessionId;
use omgui_contracts::harness::{Answer, Prompt};
use omgui_contracts::tools::{ToolOutput, ToolSpec};
use omgui_core::{Dom, ElementKind, Node, NodeId, TurnStatus, answer, attr};
use omgui_jam::board::{AutoState, Board};
use omgui_ui_core::app::{App, Message};
use omgui_ui_core::watch::{PtrKey, Source, watch};
use omgui_ui_session::{hooks, sessions::{Change, StateAccess as _}};
use schemars::JsonSchema;
use serde::de::DeserializeOwned;
use tokio::sync::mpsc;

use super::{Msg, StateAccess as _, interop::{self, Operation, Reply, Request}};
pub use board::label_slug;
use board::{ChannelArgs, EditArgs, GraphArgs, GraphWriteArgs, PostArgs, ReadArgs, ReplyArgs, StatusArgs, TitlesArgs};

pub struct State {
    pings: pings::Queue,
    exec: exec::Programs,
    pub runs: runner::Runs,
    members: HashMap<String, String>,
    start: mpsc::UnboundedSender<Invocation>,
    starts: Arc<tokio::sync::Mutex<mpsc::UnboundedReceiver<Invocation>>>,
}

impl Default for State {
    fn default() -> Self {
        let (start, starts) = mpsc::unbounded_channel();
        Self { pings: Default::default(), exec: Default::default(), members: HashMap::new(), start, starts: Arc::new(tokio::sync::Mutex::new(starts)), runs: Default::default() }
    }
}

#[derive(Clone, Debug)]
pub struct Invocation { root: String, graph: String, args: BTreeMap<String, String> }

struct Invocations(Arc<tokio::sync::Mutex<mpsc::UnboundedReceiver<Invocation>>>);

impl Source for Invocations {
    type Item = Invocation;
    async fn next(&mut self) -> Option<Invocation> { self.0.lock().await.recv().await }
}

pub(super) fn subscription(app: &App) -> Subscription<Message> {
    let starts = &app.tools().jam.starts;
    let recv = Arc::clone(starts);
    Subscription::batch([
        pings::subscription(app),
        watch(PtrKey(starts), move || Invocations(recv), |request| Some(Message::from(Msg::JamRun(request)))),
    ])
}

pub(super) fn start(app: &mut App, invocation: Invocation) -> Task<Message> {
    let Invocation { root, graph, args } = invocation;
    match runner::start_run(app, &root, &graph, args) {
        Ok(task) => task,
        Err(error) => { app.notify(error); Task::none() }
    }
}

#[derive(Clone, Debug)]
pub enum Op {
    Titles(TitlesArgs), Read(ReadArgs), Post(PostArgs), Edit(EditArgs), Reply(ReplyArgs),
    Status(StatusArgs), Channel(ChannelArgs), Done(runner::DoneArgs),
    Graph(GraphArgs), GraphWrite(GraphWriteArgs),
}

pub fn specs(send: &mpsc::Sender<Request>) -> Vec<ToolSpec> {
    vec![
        spec(send, "board_titles", "Skim visible posts by title, author, reply count, unread and mention flags, plus all member status lines. Optionally filter posts by channel or since (Unix milliseconds). No post or reply content is returned.", Op::Titles),
        spec(send, "board_read", "Open visible threads by post or reply ID, including full post content and every reply. Marks the returned items read.", Op::Read),
        spec(send, "board_post", "Publish a one-line title and Markdown content to the jam board. Omit channel to post to your main channel. Mention another member by @label to ping them.", Op::Post),
        spec(send, "board_edit", "Edit the title or Markdown content of a post you authored, or the content of a reply you authored. Pass only the fields you want to change.", Op::Edit),
        spec(send, "board_reply", "Add a Markdown reply to a thread by post ID. Pings the post author and any @labels you mention.", Op::Reply),
        spec(send, "board_status", "Set your one-line status so other members can skim what you are doing. Use empty text to clear it.", Op::Status),
        spec(send, "board_channel", "Create a private channel or add members to one you can see. Use a #channel name and supply members as @labels from board_titles.", Op::Channel),
        spec(send, "jam_done", "Report your graph node's outcome and summary before ending your turn. Choose one of the outcomes in your opening prompt. Supply items if the graph needs a list for fan-out.", Op::Done),
        spec(send, "jam_graph", "Read a jam run's top-level graph as TOML, plus node states, outcomes, visits, and any programs waiting for user approval. Omit run to read the latest run.", Op::Graph),
        spec(send, "jam_graph_write", "Lead only: apply a complete graph in TOML. Pass a run ID to revise that run. Omit run to start a new one only when no run is live. The paused flag only affects new runs. Use jam_graph to read back your graph and node states.", Op::GraphWrite),
    ]
}

fn spec<A: DeserializeOwned + JsonSchema + Send + 'static>(send: &mpsc::Sender<Request>, name: &'static str, description: &'static str, op: fn(A) -> Op) -> ToolSpec {
    let send = send.clone();
    ToolSpec::typed(name, description, move |ctx, args| {
        let send = send.clone();
        async move { Ok(match interop::submit(send, ctx.session_id, Operation::Jam(op(args))).await {
            Some(Reply::Jam(Ok(result))) => ToolOutput::text(result), // lint:allow agent tool output
            Some(Reply::Jam(Err(error))) => ToolOutput::error(error),
            _ => interop::problem("interop_busy"),
        }) }
    }).read_only()
}

pub fn handle(app: &mut App, caller: &str, op: Op) -> (Result<String, String>, Task<Message>) {
    let mut task = Task::none();
    let result = (|| {
        let root = root_of(app, caller).ok_or("This session is not in a jam. The user can start one by sending jammin.\n\n0 unread")?;
        board::join(app, &root, caller)?;
        let mut result = match op {
            Op::Done(args) => runner::done(app, caller, args),
            Op::GraphWrite(_) if caller != root => Err("Only the jam lead can change the graph. Use jam_graph to read it.".into()),
            Op::GraphWrite(args) => runner::write_graph(app, &root, args.run.as_deref(), &args.toml, args.paused).map(|(text, effects)| {
                task = effects;
                text
            }),
            op => board::handle(app, &root, caller, op),
        };
        let snapshot = app.services.boards.load(&root).map_err(|error| error.to_string())?;
        let text = match &mut result { Ok(text) | Err(text) => text };
        let _ = write!(text, "\n\n{} unread", snapshot.unread(caller).len());
        result
    })();
    (result, task)
}

pub fn root_of(app: &App, session: &str) -> Option<String> {
    let root = interop::ancestors(app, session).ok()?.pop()?;
    app.services.boards.exists(&root).then_some(root)
}

pub fn join_as(app: &mut App, root: &str, caller: &str, label: &str) -> Result<(), String> {
    app.services.boards.join(root, caller, label).map_err(|error| error.to_string())?;
    remember(app, root, caller);
    Ok(())
}

fn remember(app: &mut App, root: &str, caller: &str) {
    let members = &mut app.tools_mut().jam.members;
    if !members.get(caller).is_some_and(|known| known == root) {
        members.insert(caller.to_owned(), root.to_owned());
    }
}

const INSTRUCTIONS: &str = "This session is in a jam. Skim with board_titles before asking anyone; it lists visible threads, channels and member status. Use board_read to open threads, board_post to share progress or decisions, board_edit to revise your posts, and board_reply to continue a thread. Use @labels to ping members, board_channel for private channels, and board_status to keep your status current. Use jam_graph to inspect a run's graph and progress. If you are running a graph node, call jam_done before ending your turn.";

const LEAD_GRAPH_INSTRUCTIONS: &str = "\
You are the jam lead. You can design a graph for this task and start it with jam_graph_write(toml). \
In TOML, use a [[node]] table per step with a unique id and a list of outcomes. For an agent node, set prompt and optionally agent (an installed agent name). \
Optional fields for any node: after (list of node IDs that must finish first), for_each (\"node.items\" to start one worker per item), and channel (a private board channel). \
Use [[edge]] tables with from, on (an outcome of the source), and to; set max_visits on loop edges. \
Agent nodes call jam_done with their outcome and summary (plus items if needed for fan-out). \
Read the current graph and its run ID with jam_graph, and send revised whole TOML with jam_graph_write and that run ID to change the graph while it runs.\n\n\
A program node runs a deterministic check instead of an agent. Set run to an argv array (each element can use graph templates), or to a shell string (no templates; read values from environment variables). \
Use exit = { \"0\" = \"pass\", \"*\" = \"fail\" } to map exit codes to declared outcomes. By default, zero maps to the first outcome; nonzero to the second, or failed if there is no second. \
Set timeout_ms to override the ten-minute limit. A timeout reports failed. \
Programs run in the lead session's working directory with JAM_RUN, JAM_NODE, JAM_ITEM, JAM_ARG_<NAME>, and JAM_OUT_<NODE>_SUMMARY / JAM_OUT_<NODE>_ITEMS (upper-snake names, items joined by newlines). \
A JSON object on the last non-empty stdout line can override the exit mapping with a declared outcome, plus an optional summary string and items array of strings. \
Each new command waits for the user's approval before it runs.";

pub fn first_prompt(app: &App, parent: &str) -> Option<String> {
    let root = root_of(app, parent)?;
    opening_prompt(app, &root, "")
}

pub fn opening_prompt(app: &App, root: &str, viewer: &str) -> Option<String> {
    let board = app.services.boards.load(root).ok()?;
    Some(introduction(&board, viewer))
}

fn introduction(board: &Board, viewer: &str) -> String {
    let mut text = INSTRUCTIONS.to_owned();
    text.push_str("\n\nVisible channels:");
    for channel in board.channels_for(viewer) { let _ = write!(text, " {}", channel.name); }
    let mut titles = board.posts.iter().rev().filter(|post| board.can_see(viewer, &post.channel)).take(20).peekable();
    if titles.peek().is_some() { text.push_str("\n\nCurrent board titles:"); }
    for row in titles {
        let _ = write!(text, "\n- {} {} @{}: {}", row.channel, row.id, board.label(&row.author), row.title);
    }
    text
}

fn keyword(text: &str) -> bool {
    text.split(|ch: char| !ch.is_alphanumeric() && ch != '_').any(|word| word.eq_ignore_ascii_case("jammin"))
}

fn invocation(text: &str) -> Option<(String, BTreeMap<String, String>)> {
    let text = text.trim_start();
    let prefix = text.get(.."jammin".len())?;
    if prefix == "jammin" { return omgui_jam::graph::parse_invocation(text); }
    if !prefix.eq_ignore_ascii_case("jammin") || !text[prefix.len()..].starts_with(char::is_whitespace) { return None; }
    omgui_jam::graph::parse_invocation(&format!("jammin{}", &text[prefix.len()..]))
}

pub fn before_send(app: &mut App, session: &SessionId, prompt: &mut Prompt) {
    let mut first = false;
    let mut design_graph = false;
    let id = session.as_str();
    let root = if (prompt.by.is_empty() || prompt.by == "user") && keyword(&prompt.text) {
        let Ok(mut lineage) = interop::ancestors(app, id) else { return };
        let Some(root) = lineage.pop() else { return };
        let config = app.read_config("jam defaults").unwrap_or_default();
        let mode = match config.jam.permissions.as_str() { mode @ ("tools" | "full") => mode, _ => "ask" };
        match app.services.boards.create(&root, "lead", mode) {
            Ok(created) => first = created,
            Err(error) => { app.notify(format!("Can't attach the jam board: {error}")); return; }
        }
        if let Some((graph, args)) = invocation(&prompt.text) {
            let _ = app.tools().jam.start.send(Invocation { root: root.clone(), graph, args });
        } else {
            design_graph = true;
        }
        root
    } else {
        let Some(root) = root_of(app, id) else { return };
        root
    };
    if root != id { return; }
    if let Ok(board) = app.services.boards.load(&root) {
        use omgui_contracts::harness::ContextBlock;
        if first { prompt.context.push(ContextBlock::Note(introduction(&board, id))); }
        if design_graph { prompt.context.push(ContextBlock::Instruction { instruction: LEAD_GRAPH_INSTRUCTIONS.to_owned() }); }
        prompt.context.push(ContextBlock::Note(pings::unread_digest(&board, id)));
    }
}

pub fn set_permissions(app: &mut App, root: &str, mode: &str) -> Task<Message> {
    let saved = app.services.boards.set_permissions(root, mode);
    if app.report("Can't save jam permissions", saved).is_none() { return Task::none(); }
    let _ = app.edit_config("jam default", |config| config.jam.permissions = mode.to_owned());
    permissions_changed(app, root, mode)
}

fn app_approval(dom: &Dom, decision: &Node) -> bool {
    if !decision.is_waiting_approval() { return false; }
    let parent = dom.get(decision.parent);
    let named = decision.int_attr(attr::CALL).and_then(|id| dom.get(NodeId(u64::try_from(id).ok()?)))
        .filter(|call| call.kind == ElementKind::Call && call.parent == decision.parent);
    let Some(tool) = named.or(parent).filter(|call| call.kind == ElementKind::Call)
        .and_then(|call| call.str_attr(attr::TOOL)) else { return false };
    matches!(tool.strip_prefix("mcp__loa__").unwrap_or(tool),
        "delegate" | "task_cancel" | "task_answer" | "task_question" | "session_send" | "session_interrupt"
        | "board_post" | "board_edit" | "board_reply" | "board_status" | "board_channel" | "jam_done" | "jam_graph_write")
}

fn allow_once(app: &mut App, session: SessionId, decision: NodeId) -> Task<Message> {
    hooks::answer(app, session, decision, Answer { values: vec![answer::ALLOW_ONCE.into()], by: "jam".into(), ..Default::default() })
}

fn permissions_changed(app: &mut App, root: &str, mode: &str) -> Task<Message> {
    if !matches!(mode, "tools" | "full") { return Task::none(); }
    let Ok(board) = app.services.boards.load(root) else { return Task::none(); };
    let mut tasks = Vec::new();
    for member in &board.members {
        let Some(open) = app.sessions().get(&member.id).filter(|open| open.is_local() && open.harness.is_some()) else { continue };
        let decisions = open.with_journal(|dom| dom.iter()
            .filter(|node| app_approval(dom, node) && hooks::decision_open(app, open, node.id))
            .map(|node| node.id).collect::<Vec<_>>());
        tasks.extend(decisions.into_iter().map(|decision| allow_once(app, SessionId::from(member.id.as_str()), decision)));
    }
    if mode == "full" { tasks.push(runner::release_held(app, root)); }
    Task::batch(tasks)
}

pub fn changed(app: &mut App, change: &Change) -> Task<Message> {
    let status = match change {
        Change::TurnStarted { session, .. } => Some((session, AutoState::Working)),
        Change::TurnEnded { session, status: TurnStatus::Error, .. } => Some((session, AutoState::Error)),
        Change::TurnEnded { session, .. } => Some((session, AutoState::Idle)),
        Change::DecisionWaiting { session, .. } => Some((session, AutoState::Waiting)),
        Change::Closed(session) => Some((session, AutoState::Done)),
        Change::Loaded(session) => {
            let caller = session.as_str();
            if let Some(root) = root_of(app, caller)
                && app.services.boards.load(&root).is_ok_and(|board| board.member(caller).is_some())
            {
                remember(app, &root, caller);
            }
            None
        }
        _ => None,
    };
    let mut approval = Task::none();
    if let Some((id, state)) = status {
        let caller = id.as_str();
        let root = if matches!(change, Change::Closed(_)) {
            let cached = app.tools_mut().jam.members.remove(caller);
            root_of(app, caller).or(cached).or_else(|| app.services.boards.exists(caller).then(|| caller.to_owned()))
        } else { root_of(app, caller) };
        if let Some(root) = root
            && let Ok(board) = app.services.boards.load(&root)
            && board.member(caller).is_some()
        {
            let _ = app.services.boards.status(&root, caller, None, Some(state));
            if let Change::DecisionWaiting { decision, .. } = change
                && matches!(board.permissions.as_deref(), Some("tools" | "full"))
                && let Some(open) = app.sessions().get(caller).filter(|open| open.is_local() && open.harness.is_some())
                && hooks::decision_open(app, open, *decision)
                && open.with_journal(|dom| dom.get(*decision).is_some_and(|node| app_approval(dom, node)))
            {
                approval = allow_once(app, id.clone(), *decision);
            }
        }
    }
    let runner = runner::changed(app, change);
    if let Change::Closed(id) = change { return Task::batch([runner, pings::release_blocked(app, id)]); }
    Task::batch([runner, approval])
}

pub fn release(app: &mut App, id: &SessionId) -> Task<Message> { pings::release(app, id) }

#[cfg(test)]
mod tests {
    use super::{invocation, keyword};

    #[test]
    fn detects_only_the_whole_keyword() {
        for text in ["jammin", "Please JAMMIN!", "(JamMin) now", "jammin\nnext"] { assert!(keyword(text), "{text}"); }
        for text in ["jamming", "prejammin", "jammin_thing", "jammin42", "éjammin", ""] { assert!(!keyword(text), "{text}"); }
    }

    #[test]
    fn accepts_uppercase_invocations_without_lowercasing_arguments() {
        let (graph, args) = invocation("  JAMMIN Deploy Path=\"Some File\"").unwrap();
        assert_eq!(graph, "Deploy");
        assert_eq!(args["Path"], "Some File");
        assert!(invocation("Please jammin").is_none());
    }
}
