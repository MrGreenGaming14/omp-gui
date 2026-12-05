use std::borrow::Cow;
use std::collections::{BTreeMap, BTreeSet, HashMap, VecDeque};
use std::fmt::Write as _;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use iced::Task;
use omgui_bus::SessionId;
use omgui_contracts::harness::Prompt;
use omgui_core::attr;
use omgui_jam::{MAIN, USER};
use omgui_jam::board::{CONTENT_MAX, RunEntry};
use omgui_jam::graph::{self, Graph, Loaded, LoadError, Roots};
use omgui_jam::run::{Action, Control, NodeState, Run, RunStatus, Start, approval_key_for};
use omgui_settings::app::InteropSettings;
use omgui_settings::models::agents::{self, AgentDefinition, AgentSource};
use omgui_ui_core::app::{App, Message};
use omgui_ui_session::sessions::{self, Change, StateAccess as _};
use omgui_util::time::now_ms;
use schemars::JsonSchema;
use serde::Deserialize;

use crate::tools::StateAccess as _;
use crate::tools::interop::{self, Delegate, Isolation};

use super::{join_as, opening_prompt, pings};

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct DoneArgs {
    pub outcome: String,
    pub summary: String,
    #[serde(default)]
    pub items: Option<Vec<String>>,
}

pub(super) type Key = (String, String);
type Agents = BTreeMap<String, AgentDefinition>;

struct Binding { key: Key, path: String, main: String, channel: Option<String>, terminal: bool }
struct Active { run: Run, agents: Arc<Agents> }
struct Notice { ask: bool, text: String }

#[derive(Default)]
pub struct Runs {
    active: BTreeMap<Key, Active>,
    sessions: HashMap<String, Binding>,
    pending: VecDeque<(Key, Start)>,
    notices: HashMap<String, VecDeque<Notice>>,
}

pub fn main_of(app: &App, session: &str) -> Option<String> {
    Some(app.tools().jam.runs.sessions.get(session)?.main.clone())
}

pub(super) fn suppress_ping(app: &App, session: &str, channel_add: Option<&str>) -> bool {
    if let Some(binding) = app.tools().jam.runs.sessions.get(session) {
        return binding.terminal || channel_add.is_some_and(|channel| channel == binding.main || binding.channel.as_deref() == Some(channel));
    }
    // Reopened workers from an earlier process no longer belong to a running node.
    let Some(open) = app.sessions().get(session).filter(|open| open.is_local() && open.is_delegated()) else { return false };
    let parent = open.with_journal(|dom| dom.root()?.str_attr(attr::PARENT_SESSION).map(str::to_owned));
    parent.is_some_and(|parent| interop::runner_child(app, &parent, session))
}

pub fn done(app: &mut App, caller: &str, args: DoneArgs) -> Result<String, String> {
    let boards = app.services.boards.clone();
    let runs = &mut app.tools_mut().jam.runs;
    let binding = runs.sessions.get(caller).filter(|binding| !binding.terminal)
        .ok_or("jam_done is only available to a running graph node")?;
    let run = &mut runs.active.get_mut(&binding.key).ok_or("This graph node is no longer running")?.run;
    run.set_clock(now_ms());
    run.done(&binding.path, &args.outcome, &args.summary, args.items.unwrap_or_default())?;
    boards.save_run(&binding.key.0, &run.id, &run.loaded.top().name, &run.to_record()).map_err(|e| e.to_string())?;
    Ok("Outcome recorded. End this turn to complete the node.".into())
}

pub fn start_run(app: &mut App, root: &str, graph: &str, args: BTreeMap<String, String>) -> Result<Task<Message>, String> {
    start_config(app, root, graph, args, false)
}

pub fn start_config(app: &mut App, root: &str, name: &str, args: BTreeMap<String, String>, replace: bool) -> Result<Task<Message>, String> {
    let board = app.services.boards.load(root).map_err(|e| e.to_string())?;
    let previous = board.live_run();
    if let Some(entry) = previous.filter(|_| !replace) { return Err(live_error(entry)); }
    let (roots, agents) = graph_roots(app, root)?;
    let loaded = graph::load(name, &roots, args).map_err(load_errors)?;
    let mut run = prepare_run(app, loaded)?;
    run.config = Some(name.into());
    install_replacement(app, root, previous, run, agents, false)
}

pub fn start_source(app: &mut App, root: &str, source: &str, args: BTreeMap<String, String>, paused: bool, replace: bool) -> Result<Task<Message>, String> {
    let board = app.services.boards.load(root).map_err(|e| e.to_string())?;
    let previous = board.live_run();
    if let Some(entry) = previous.filter(|_| !replace) { return Err(live_error(entry)); }
    let (roots, agents) = graph_roots(app, root)?;
    let loaded = graph::load_source(source, &roots, args).map_err(load_errors)?;
    let run = prepare_run(app, loaded)?;
    install_replacement(app, root, previous, run, agents, paused)
}

fn live_error(entry: &RunEntry) -> String {
    format!("Jam run {} ({}) is already live. Finish or cancel it before starting another run.", entry.graph, entry.id)
}

fn install_replacement(app: &mut App, root: &str, previous: Option<&RunEntry>, mut run: Run, agents: Agents, paused: bool) -> Result<Task<Message>, String> {
    let mut stop = Task::none();
    if let Some(entry) = previous {
        let key = (root.to_owned(), entry.id.clone());
        let old = match self::run(app, &key) {
            Some(run) => Cow::Borrowed(run),
            None => Cow::Owned(Run::from_record(&entry.record)?),
        };
        let mut old = old.into_owned();
        old.set_clock(now_ms());
        let actions = old.control(Control::Cancel, USER);
        save(app, root, &old)?;
        if let Some(active) = app.tools_mut().jam.runs.active.get_mut(&key) {
            active.run = old;
        } else {
            app.tools_mut().jam.runs.active.insert(key.clone(), Active { run: old, agents: Arc::default() });
        }
        stop = apply(app, &key, actions);
    }
    let actions = start_prepared(&mut run, paused, USER);
    if let Err(error) = save(app, root, &run) {
        if previous.is_none() { return Err(error); }
        app.notify(format!("Can't save replacement jam run: {error}"));
        return Ok(stop);
    }
    let key = (root.to_owned(), run.id.clone());
    Ok(Task::batch([stop, install_run(app, key, run, agents, actions)]))
}

/// Apply from the user-facing tile. Omitting the run ID creates a new run.
pub fn apply_graph(app: &mut App, root: &str, run: Option<&str>, source: &str, paused: bool) -> Result<(String, Task<Message>), String> {
    apply_graph_inner(app, root, run, source, paused, USER).map(|(id, _, task)| (id, task))
}

pub(super) fn write_graph(app: &mut App, root: &str, run: Option<&str>, source: &str, paused: bool) -> Result<(String, Task<Message>), String> {
    apply_graph_inner(app, root, run, source, paused, root).map(|(_, text, task)| (text, task))
}

fn apply_graph_inner(app: &mut App, root: &str, id: Option<&str>, source: &str, paused: bool, author: &str) -> Result<(String, String, Task<Message>), String> {
    let board = app.services.boards.load(root).map_err(|e| e.to_string())?;
    let by = board.label(author);
    let live_entry = board.live_run();
    if id.is_none() && let Some(entry) = live_entry { return Err(live_error(entry)); }
    let runs = &app.tools().jam.runs.active;
    let mut key = (root.to_owned(), String::new());
    let entry = match id {
        Some(id) => Some(board.runs.iter().find(|entry| entry.id == id).ok_or_else(|| format!("No jam run with ID {id:?}."))?),
        None => None,
    };
    let (roots, agents) = graph_roots(app, root)?;
    let (run, actions, mut changes, approvals) = if let Some(entry) = entry {
        key.1.clone_from(&entry.id);
        let current = match runs.get(&key) {
            Some(active) => Cow::Borrowed(&active.run),
            None => Cow::Owned(Run::from_record(&entry.record)?),
        };
        let loaded = graph::load_source(source, &roots, current.loaded.args.clone()).map_err(load_errors)?;
        let changes = node_changes(Some(current.loaded.top()), loaded.top());
        let approvals = graph_approval_keys(app, root, author, Some(current.loaded.top()), loaded.top())?;
        let mut run = current.into_owned();
        run.set_clock(now_ms());
        let actions = run.reconfigure_by(loaded, by)?;
        if live(&run) && let Some(entry) = live_entry.filter(|entry| entry.id != run.id) {
            return Err(live_error(entry));
        }
        (run, actions, changes, approvals)
    } else {
        let loaded = graph::load_source(source, &roots, BTreeMap::new()).map_err(load_errors)?;
        let approvals = graph_approval_keys(app, root, author, None, loaded.top())?;
        let mut run = prepare_run(app, loaded)?;
        let actions = start_prepared(&mut run, paused, by);
        let changes = node_changes(None, run.loaded.top());
        key.1.clone_from(&run.id);
        (run, actions, changes, approvals)
    };
    for command in approvals {
        app.services.boards.approve_command(root, &command).map_err(|e| e.to_string())?;
    }
    append_action_changes(&mut changes, &actions);
    let id = run.id.clone();
    let text = format!("Graph {id} changed by @{by}: {changes}");
    save(app, root, &run)?;
    let result = app.services.boards.post(root, author, Some(MAIN), "Jam graph changed", &text[..text.floor_char_boundary(CONTENT_MAX.min(text.len()))]);
    app.report("Can't post jam graph change", result);
    let task = install_run(app, key, run, agents, actions);
    Ok((id, text, task))
}

fn graph_approval_keys(app: &App, root: &str, author: &str, old: Option<&Graph>, new: &Graph) -> Result<Vec<String>, String> {
    if author != USER { return Ok(Vec::new()); }
    let mut commands = graph::changed_literal_programs(old, new).peekable();
    if commands.peek().is_none() { return Ok(Vec::new()); }
    let cwd = root_cwd(app, root)?;
    let cwd = cwd.to_string_lossy();
    Ok(commands.map(|program| approval_key_for(program.argv.as_deref(), program.shell.as_deref(), &cwd, &[])).collect())
}

fn graph_roots(app: &App, root: &str) -> Result<(Roots, Agents), String> {
    let cwd = root_cwd(app, root)?;
    let agents = agent_definitions(app, &cwd);
    Ok((config_roots(app, &cwd, agents.keys().cloned().collect()), agents))
}

fn config_roots(app: &App, cwd: &Path, agents: Vec<String>) -> Roots {
    Roots { project: Some(cwd.join(".omp/jams")), global: app.services.dirs.jams.clone(), agents }
}

pub fn configs(app: &App, root: &str) -> Vec<graph::ConfigInfo> {
    let global = app.services.dirs.jams.clone();
    let roots = root_cwd(app, root).map_or(Roots { project: None, global, agents: Default::default() },
        |cwd| config_roots(app, &cwd, Default::default()));
    graph::list_configs(&roots)
}

pub fn save_config(app: &App, root: &str, name: &str, source: &str, global: bool) -> Result<(), String> {
    use std::io::Write as _;

    if name.trim().is_empty() || matches!(name, "." | "..") || name.contains(['/', '\\', ':', '\0']) {
        return Err("Enter a valid jam config name without a path.".into());
    }
    let dir = if global { app.services.dirs.jams.clone() } else { root_cwd(app, root)?.join(".omp/jams") };
    std::fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    let path = dir.join(format!("{name}.toml"));
    let mut file = std::fs::File::create_new(&path).map_err(|e| format!("{}: {e}", path.display()))?;
    file.write_all(source.as_bytes()).map_err(|e| format!("{}: {e}", path.display()))
}

pub fn validate_graph(app: &App, root: &str, run: &Run, source: &str) -> Vec<LoadError> {
    let (roots, _) = match graph_roots(app, root) {
        Ok(roots) => roots,
        Err(message) => return vec![LoadError { file: PathBuf::from("session graph"), line: 0, message, node: None, edge: None }],
    };
    graph::load_source(source, &roots, run.loaded.args.clone()).err().unwrap_or_default()
}

fn load_errors(errors: Vec<LoadError>) -> String {
    errors.iter().map(ToString::to_string).collect::<Vec<_>>().join("\n")
}

fn prepare_run(app: &App, loaded: Loaded) -> Result<Run, String> {
    let policy = app.services.config.load().map_err(|e| e.to_string())?.interop;
    if !policy.inject("omp") || !policy.target("omp") { return Err("Jam runs require omp interop and delegation to be enabled.".into()); }
    if policy.max_live == 0 { return Err("Jam runs require at least one live delegation slot.".into()); }
    Ok(Run::new(sessions::new_session_id(), loaded, policy.max_live.try_into().unwrap_or(u32::MAX)))
}

fn start_prepared(run: &mut Run, paused: bool, by: &str) -> Vec<Action> {
    run.set_clock(now_ms());
    run.set_initial_author(by);
    if paused { run.control(Control::Pause, by); }
    run.set_clock(now_ms());
    run.start()
}

fn live(run: &Run) -> bool { matches!(run.status, RunStatus::Running | RunStatus::Paused) }

fn install_run(app: &mut App, key: Key, run: Run, agents: Agents, actions: Vec<Action>) -> Task<Message> {
    if actions.is_empty() && !live(&run) { return Task::none(); }
    app.tools_mut().jam.runs.active.insert(key.clone(), Active { run, agents: Arc::new(agents) });
    let effects = apply(app, &key, actions);
    Task::batch([effects, drive(app)])
}

fn node_changes(old: Option<&Graph>, new: &Graph) -> String {
    let old: BTreeSet<_> = old.into_iter().flat_map(|graph| &graph.nodes).map(|node| node.id.as_str()).collect();
    let new: BTreeSet<_> = new.nodes.iter().map(|node| node.id.as_str()).collect();
    let mut summary = String::new();
    for (prefix, ids) in [('+', new.difference(&old)), ('−', old.difference(&new))] {
        for id in ids {
            if !summary.is_empty() { summary.push(' '); }
            let _ = write!(summary, "{prefix}{id}");
        }
    }
    summary
}

fn append_action_changes(summary: &mut String, actions: &[Action]) {
    enum Kind { Start, Schedule, Stop }
    for (label, kind) in [("started", Kind::Start), ("scheduled programs", Kind::Schedule), ("stopped", Kind::Stop)] {
        let mut paths = actions.iter().filter_map(|action| match (&kind, action) {
            (Kind::Start, Action::Start(start)) => Some(start.path.as_str()),
            (Kind::Schedule, Action::Exec(exec)) => Some(exec.path.as_str()),
            (Kind::Stop, Action::Stop { path, .. } | Action::Kill { path }) => Some(path.as_str()),
            _ => None,
        });
        if let Some(path) = paths.next() {
            if !summary.is_empty() { summary.push_str("; "); }
            let _ = write!(summary, "{label} {path}");
            for path in paths { let _ = write!(summary, ", {path}"); }
        }
    }
    if summary.is_empty() { summary.push_str("no nodes added, removed, started, or stopped"); }
}

pub fn user_control(app: &mut App, root: &str, run: &str, control: Control) -> Task<Message> {
    let key = (root.into(), run.into());
    let effect = advance(app, &key, |run| run.control(control, USER));
    Task::batch([effect, drive(app)])
}

pub fn changed(app: &mut App, change: &Change) -> Task<Message> {
    let (id, closed) = match change {
        Change::TurnEnded { session, .. } => (session.as_str(), false),
        Change::Closed(session) => (session.as_str(), true),
        Change::Loaded(session) => {
            interop::recover_graph_jobs(app, session.as_str());
            return Task::none();
        }
        _ => return Task::none(),
    };
    let awaiting_ask = has_queued_ask(app, id);
    let effect = node_event(app, id, |run, path| {
        let reported = run.nodes.iter().any(|node| node.path == path && node.outcome.is_some());
        if !reported {
            if closed { return run.failed(path); }
            if awaiting_ask { return Vec::new(); }
        }
        run.ended(path)
    });
    Task::batch([effect, drive(app)])
}

pub fn launch_settled(app: &mut App, id: &SessionId, started: bool) -> Task<Message> {
    if started { drive(app) } else { send_failed(app, id.as_str()) }
}

pub fn send_failed(app: &mut App, id: &str) -> Task<Message> {
    let effect = if has_queued_ask(app, id) { Task::none() } else { node_event(app, id, Run::failed) };
    Task::batch([effect, drive(app)])
}

pub(super) fn release_held(app: &mut App, root: &str) -> Task<Message> {
    let keys: Vec<_> = app.tools().jam.runs.active.iter()
        .filter(|(key, active)| key.0 == root && active.run.nodes.iter().any(|node| node.state == NodeState::Held))
        .map(|(key, _)| key.clone()).collect();
    Task::batch(keys.iter().map(|key| advance(app, key, release_held_programs)))
}

fn release_held_programs(run: &mut Run) -> Vec<Action> {
    let paths: Vec<_> = run.nodes.iter().filter(|node| node.state == NodeState::Held).map(|node| node.path.clone()).collect();
    paths.iter().flat_map(|path| run.release(path)).collect()
}

pub fn boot(app: &mut App) -> Task<Message> {
    let boards = app.services.boards.clone();
    let roots = boards.roots();
    let Some(roots) = app.report("Can't list saved jam runs", roots) else { return Task::none() };
    let mut tasks = Vec::new();
    for root in roots {
        let Some(board) = app.report("Can't read saved jam runs", boards.load(&root)) else { continue };
        let mut agents = None;
        for entry in &board.runs {
            let run = Run::from_record(&entry.record);
            let Some(run) = app.report("Can't restore jam run", run) else { continue };
            if !matches!(run.status, RunStatus::Running | RunStatus::Paused) { continue; }
            let agents = agents.get_or_insert_with(|| Arc::new(root_cwd(app, &root)
                .map(|cwd| agent_definitions(app, &cwd)).unwrap_or_default()));
            let key = (root.clone(), run.id.clone());
            app.tools_mut().jam.runs.active.insert(key.clone(), Active { run, agents: Arc::clone(agents) });
            tasks.push(advance(app, &key, |run| {
                let mut actions = run.restarted();
                if board.permissions.as_deref() == Some("full") { actions.extend(release_held_programs(run)); }
                actions
            }));
        }
    }
    tasks.push(drive(app));
    Task::batch(tasks)
}

pub(super) fn run<'a>(app: &'a App, key: &Key) -> Option<&'a Run> {
    Some(&app.tools().jam.runs.active.get(key)?.run)
}

pub(super) fn root_cwd(app: &App, root: &str) -> Result<PathBuf, String> {
    interop::session_tools::with_local_dom(app, root, |dom| {
        dom.root()?.str_attr(attr::CWD).filter(|cwd| !cwd.is_empty()).map(PathBuf::from)
    }).flatten().ok_or_else(|| "The jam's root session has no working directory.".to_owned())
}

fn agent_definitions(app: &App, cwd: &Path) -> Agents {
    let user = std::env::var_os("PI_CODING_AGENT_DIR").filter(|dir| !dir.is_empty()).map(PathBuf::from)
        .unwrap_or_else(|| app.services.home.join(".omp/agent"));
    let (files, _) = agents::list(&user, Some(cwd));
    let mut result = BTreeMap::new();
    for file in files.into_iter().filter(|file| file.enabled) {
        let Some(name) = file.path.file_stem().and_then(|name| name.to_str()) else { continue };
        if file.source == AgentSource::Project || !result.contains_key(name) {
            result.insert(name.to_owned(), file.definition);
        }
    }
    result
}

fn save(app: &App, root: &str, run: &Run) -> Result<(), String> {
    app.services.boards.save_run(root, &run.id, &run.loaded.top().name, &run.to_record()).map_err(|e| e.to_string())
}

pub(super) fn report_step(app: &mut App, key: &Key) {
    let result = save(app, &key.0, &app.tools().jam.runs.active[key].run);
    app.report("Can't save jam run", result);
}

pub(super) fn advance(app: &mut App, key: &Key, step: impl FnOnce(&mut Run) -> Vec<Action>) -> Task<Message> {
    let Some(active) = app.tools_mut().jam.runs.active.get_mut(key) else { return Task::none() };
    active.run.set_clock(now_ms());
    let actions = step(&mut active.run);
    report_step(app, key);
    apply(app, key, actions)
}

fn node_event(app: &mut App, session: &str, step: impl FnOnce(&mut Run, &str) -> Vec<Action>) -> Task<Message> {
    let runs = &app.tools().jam.runs;
    let Some(binding) = runs.sessions.get(session).filter(|binding| !binding.terminal) else { return Task::none() };
    if runs.active.get(&binding.key).and_then(|active| active.run.outcomes(&binding.path)).is_none() { return Task::none(); }
    let (key, path) = (binding.key.clone(), binding.path.clone());
    let effect = advance(app, &key, |run| step(run, &path));
    if !app.tools().jam.runs.active.get(&key).is_some_and(|active| active.run.outcomes(&path).is_some()) {
        retire_binding(app, session);
    }
    effect
}

fn retire_binding(app: &mut App, session: &str) {
    if let Some(binding) = app.tools_mut().jam.runs.sessions.get_mut(session) { binding.terminal = true; }
    remove_ask(app, session);
    pings::discard(app, session);
}

fn remove_ask(app: &mut App, session: &str) {
    let notices = &mut app.tools_mut().jam.runs.notices;
    if let Some(queue) = notices.get_mut(session) {
        queue.retain(|notice| !notice.ask);
        if queue.is_empty() { notices.remove(session); }
    }
}

fn apply(app: &mut App, key: &Key, actions: Vec<Action>) -> Task<Message> {
    let mut tasks = Vec::new();
    for action in actions {
        match action {
            Action::Start(start) => app.tools_mut().jam.runs.pending.push_back((key.clone(), start)),
            Action::Ask { path, session } => {
                let run = &app.tools().jam.runs.active[key].run;
                if let Some(outcomes) = run.outcomes(&path) {
                    let text = format!("This node ended its turn without reporting an outcome. Call jam_done with outcome one of [{}] and a summary, then end this turn.", outcomes.join(", "));
                    enqueue_notice(app, &session, Notice { ask: true, text });
                    tasks.extend(release(app, &SessionId::from(session.as_str())));
                }
            }
            Action::Stop { session, .. } => {
                retire_binding(app, &session);
                tasks.push(sessions::interrupt_and_close(app, &session));
            }
            Action::Exec(exec) => tasks.push(super::exec::start(app, key, exec)),
            Action::Kill { path } => super::exec::kill(app, key, path),
            Action::Finished(status) => {
                let runs = &mut app.tools_mut().jam.runs;
                let run = runs.active.remove(key).unwrap().run;
                runs.pending.retain(|(owner, _)| owner != key);
                let (text, summary) = summary(&run, status);
                let result = app.services.boards.post(&key.0, &key.0, Some(MAIN), "Jam run result", &summary);
                app.report("Can't post jam run result", result);
                enqueue_notice(app, &key.0, Notice { ask: false, text });
                tasks.extend(release(app, &SessionId::from(key.0.as_str())));
            }
        }
    }
    Task::batch(tasks)
}

fn enqueue_notice(app: &mut App, session: &str, notice: Notice) {
    app.tools_mut().jam.runs.notices.entry(session.to_owned()).or_default().push_back(notice);
}

pub(in crate::tools) fn has_queued_ask(app: &App, id: &str) -> bool {
    app.tools().jam.runs.notices.get(id).is_some_and(|queue| queue.iter().any(|notice| notice.ask))
}

pub fn release(app: &mut App, id: &SessionId) -> Option<Task<Message>> {
    let queue = app.tools().jam.runs.notices.get(id.as_str())?;
    let session = app.sessions().get(id.as_str())?;
    if session.live_harness().is_none() || session.busy() || session.with_journal(sessions::dom_busy) { return None; }
    let ask = queue.front()?.ask;
    let delegated = session.is_delegated();
    let send = match sessions::reserve_notice(app, id) {
        Ok(send) => send,
        Err(wait) => return Some(wait),
    };
    if ask && interop::reserve_turn(app, id.as_str()).is_err() { return None; }
    let queues = &mut app.tools_mut().jam.runs.notices;
    let queue = queues.get_mut(id.as_str()).unwrap();
    let mut text = queue.pop_front().unwrap().text;
    if queue.is_empty() { queues.remove(id.as_str()); }
    if delegated { pings::append_notice(app, id.as_str(), &mut text); }
    Some(sessions::send_notice(app, id.clone(), Prompt { text, by: "jam".into(), ..Default::default() }, send))
}

pub(super) fn drive(app: &mut App) -> Task<Message> {
    let mut tasks = Vec::new();
    let waiting: Vec<_> = app.tools().jam.runs.notices.iter().filter(|(_, queue)| queue.front().is_some_and(|notice| notice.ask))
        .map(|(session, _)| SessionId::from(session.as_str())).collect();
    tasks.extend(waiting.iter().filter_map(|id| release(app, id)));
    while app.sessions().starting.is_none() {
        let runs = &mut app.tools_mut().jam.runs;
        runs.pending.retain(|(key, start)| runs.active.get(key).is_some_and(|active| active.run.outcomes(&start.path).is_some()));
        let Some(index) = runs.pending.iter().position(|(key, _)| runs.active[key].run.status == RunStatus::Running) else { break };
        let (key, start) = runs.pending.remove(index).unwrap();
        let policy = app.services.config.load().map(|config| config.interop).map_err(|_| "interop_disabled");
        match policy.and_then(|policy| launch(app, &key, &start, &policy)) {
            Ok((session, task)) => {
                let runs = &mut app.tools_mut().jam.runs;
                let run = &mut runs.active.get_mut(&key).unwrap().run;
                run.set_clock(now_ms());
                run.started(&start.path, &session);
                runs.sessions.insert(session, Binding {
                    key: key.clone(), path: start.path, main: start.main, channel: start.channel, terminal: false,
                });
                report_step(app, &key);
                tasks.push(task);
            }
            Err("session_starting" | "too_many_children") => {
                app.tools_mut().jam.runs.pending.insert(index, (key, start));
                break;
            }
            Err(error) => {
                app.notify(format!("Can't start jam node {}: {error}", start.path));
                tasks.push(advance(app, &key, |run| run.failed(&start.path)));
            }
        }
    }
    Task::batch(tasks)
}

fn launch(app: &mut App, key: &Key, start: &Start, policy: &InteropSettings) -> Result<(String, Task<Message>), &'static str> {
    let active = &app.tools().jam.runs.active[key];
    let definition = start.agent.as_ref().map(|name| active.agents.get(name).ok_or("agent_definition_unavailable")).transpose()?;
    let outcomes = active.run.outcomes(&start.path).unwrap();
    let (task, model) = opening(start, definition, outcomes);
    let isolation = match start.isolation.as_str() {
        "shared" => Isolation::Shared,
        "worktree" => Isolation::Worktree,
        _ => return Err("unknown_isolation"),
    };
    let args = Delegate { task, model, isolation, harness: start.harness.clone(), access: Some(start.access.clone()),
        title: Some(start.label.clone()), role: start.agent.clone(), effort: None, mode: Default::default(),
        answer_by: Default::default(), timeout_ms: None, request_id: None };
    let root = &key.0;
    interop::start_run_node(app, root, &args, policy, |app, session| {
        if let Err(error) = enroll(app, key, session, start) {
            app.notify(error);
            return Err("board_membership_unavailable");
        }
        let mut prompt = args.task.clone();
        interop::append_jam_prompt(&mut prompt, opening_prompt(app, root, session));
        Ok(prompt)
    })
}

fn enroll(app: &mut App, key: &Key, session: &str, start: &Start) -> Result<(), String> {
    let (root, run) = key;
    join_as(app, root, session, &start.label)?;
    let boards = &app.services.boards;
    boards.set_member_node(root, session, run, &start.path).map_err(|e| e.to_string())?;
    let members = [session.to_owned()];
    enroll_channels(app, key, &start.path, &start.main, start.channel.as_deref(), &members)
}

pub(super) fn enroll_channels(app: &App, key: &Key, path: &str, main: &str, channel: Option<&str>, members: &[String]) -> Result<(), String> {
    let root = &key.0;
    let boards = &app.services.boards;
    let run = run(app, key).expect("enrollment has an active run");
    for name in [Some(main), channel.filter(|name| *name != main)].into_iter().flatten().filter(|name| *name != MAIN) {
        boards.channel(root, root, name, members).map_err(|e| e.to_string())?;
        if let Some(origin) = run.channel_origin(path, name) {
            boards.set_channel_origin(root, name, origin).map_err(|e| e.to_string())?;
        }
    }
    Ok(())
}

fn opening(start: &Start, definition: Option<&AgentDefinition>, outcomes: &[String]) -> (String, Option<String>) {
    let mut prompt = String::new();
    if let Some(body) = definition.map(|definition| definition.body().trim()).filter(|body| !body.is_empty()) {
        prompt.push_str(body);
        prompt.push_str("\n\n");
    }
    prompt.push_str(&start.prompt);
    if start.main != MAIN { prompt.push_str(&format!("\n\nFor this node, #main is {}.", start.main)); }
    prompt.push_str(&format!("\n\nFinish by calling jam_done with outcome one of [{}] and a summary.", outcomes.join(", ")));
    let model = start.model.clone().or_else(|| definition.and_then(AgentDefinition::model)
        .and_then(|model| model.entries().iter().find(|name| !name.trim().is_empty()).cloned()));
    (prompt, model)
}

fn summary(run: &Run, status: RunStatus) -> (String, String) {
    let graph = &run.loaded.top().name;
    let text = match status {
        RunStatus::Finished { outcome } => format!("Run {graph} finished: {}", outcome.as_deref().unwrap_or("no outcome")),
        RunStatus::Cancelled => format!("Run {graph} cancelled"),
        _ => format!("Run {graph} failed"),
    };
    let mut summary = String::new();
    append_summary(&mut summary, &text);
    for node in &run.nodes {
        let Some(outcome) = node.outcome.as_deref() else { continue };
        for part in ["\n\n", &node.path, ": ", outcome, "\n", node.summary.as_deref().unwrap_or("")] {
            append_summary(&mut summary, part);
        }
        if summary.len() >= CONTENT_MAX.saturating_sub(3) { break; }
    }
    (text, summary)
}

fn append_summary(summary: &mut String, text: &str) {
    let limit = text.len().min(CONTENT_MAX - summary.len());
    summary.push_str(&text[..text.floor_char_boundary(limit)]);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reports_graph_membership_changes_and_stopped_worker_paths() {
        let graph = |ids: &[&str]| {
            let source = ids.iter().map(|id| format!("[[node]]\nid = {id:?}\nprompt = \"work\"\noutcomes = [\"done\"]\n")).collect::<String>();
            graph::parse(Path::new("graph.toml"), &source).unwrap()
        };
        let mut changes = node_changes(Some(&graph(&["retained", "old"])), &graph(&["z", "retained", "a"]));
        let actions = [Action::Stop { path: "old[1]@2".into(), session: "worker".into() }];
        append_action_changes(&mut changes, &actions);
        assert_eq!(changes, "+a +z −old; stopped old[1]@2");
    }

    #[test]
    fn opening_keeps_agent_body_and_outcomes_and_prefers_node_model() {
        let definition = agents::parse("---\nname: reviewer\nmodel: [default/model, fallback/model]\n---\nReview for correctness.\n").unwrap();
        let mut start = Start {
            path: "chip/review".into(), label: "chip/review".into(), agent: Some("reviewer".into()),
            prompt: "Inspect this change.".into(), harness: "omp".into(), model: None, access: "read-only".into(),
            isolation: "shared".into(), main: "#chip".into(), channel: None,
        };
        let outcomes = ["approve".into(), "changes".into()];
        let (prompt, model) = opening(&start, Some(&definition), &outcomes);
        assert_eq!(prompt, "Review for correctness.\n\nInspect this change.\n\nFor this node, #main is #chip.\n\nFinish by calling jam_done with outcome one of [approve, changes] and a summary.");
        assert_eq!(model.as_deref(), Some("default/model"));
        start.model = Some("chosen/model".into());
        assert_eq!(opening(&start, Some(&definition), &outcomes).1.as_deref(), Some("chosen/model"));
    }
}
