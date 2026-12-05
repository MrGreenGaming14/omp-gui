//! Pure scheduler for saved agent graphs.

use crate::graph::{Graph, Loaded, NodeKind};
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, VecDeque};

mod program;
pub use program::{Exec, PendingExec, approval_key, approval_key_for};
mod reconfigure;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum Control { Pause, Resume, Cancel }

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum NodeState { Waiting, Running, Asked, Held, Done, Failed, Cancelled }

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum RunStatus { Running, Paused, Finished { outcome: Option<String> }, Failed, Cancelled }

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Activity {
    pub at: i64,
    pub path: Option<String>,
    pub text: String,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Visit {
    pub n: u32,
    pub started: i64,
    pub ended: Option<i64>,
    pub outcome: Option<String>,
    pub exit: Option<i32>,
    pub output: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct NodeRun {
    pub path: String,
    pub node: String,
    pub instance: String,
    pub item: Option<String>,
    pub visit: u32,
    pub state: NodeState,
    pub outcome: Option<String>,
    pub summary: Option<String>,
    pub items: Vec<String>,
    pub session: Option<String>,
    #[serde(default)]
    pub visits: Vec<Visit>,
    #[serde(default)]
    pub added_by: Option<String>,
    #[serde(default)]
    pub added_at: Option<i64>,
    #[serde(default)]
    pub pending: Option<PendingExec>,
    #[serde(default)]
    pub invocation: Option<PendingExec>,
    #[serde(default)]
    pub approval: Option<String>,
    #[serde(default)]
    pub approval_at: Option<i64>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Start {
    pub path: String,
    pub label: String,
    pub agent: Option<String>,
    pub prompt: String,
    pub harness: String,
    pub model: Option<String>,
    pub access: String,
    pub isolation: String,
    pub main: String,
    pub channel: Option<String>,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Action {
    Start(Start),
    Exec(Exec),
    Ask { path: String, session: String },
    Stop { path: String, session: String },
    Kill { path: String },
    Finished(RunStatus),
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Run {
    pub id: String,
    pub loaded: Loaded,
    pub status: RunStatus,
    pub max_live: u32,
    pub nodes: Vec<NodeRun>,
    #[serde(default)]
    pub config: Option<String>,
    #[serde(default)]
    pub started: i64,
    #[serde(default)]
    pub ended: Option<i64>,
    #[serde(default)]
    pub paused: Option<(i64, String)>,
    #[serde(default)]
    pub cancelled_by: Option<String>,
    #[serde(default)]
    pub failure: Option<String>,
    #[serde(default)]
    pub activity: VecDeque<Activity>,
    #[serde(default)]
    clock: i64,
    #[serde(default)]
    initial_author: Option<String>,
    scopes: Vec<Scope>,
    groups: Vec<Group>,
    queue: VecDeque<Job>,
    settled: VecDeque<usize>,
    agents: BTreeMap<usize, Agent>,
    #[serde(default)]
    programs: BTreeMap<usize, program::LiveProgram>,
    terminal: Option<String>,
    #[serde(default)]
    terminal_failure: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
struct Scope {
    graph: String,
    prefix: String,
    main: String,
    args: BTreeMap<String, String>,
    parent: Option<(usize, usize)>, // (logical instance row, its group)
    closed: bool,
    live: u32,
    progress: Vec<Progress>,
    edge_visits: Vec<u32>,
    triggers: VecDeque<Trigger>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(untagged)]
enum Trigger {
    Edge { edge: usize },
    LegacyTarget(usize), // wave 1 records stored only the destination
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
struct Progress {
    visit: u32,
    latest: Option<usize>,
    unfinished: usize,
    #[serde(default)]
    added_by: Option<String>,
    #[serde(default)]
    added_at: Option<i64>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
struct Group {
    scope: usize,
    node: Option<usize>,
    visit: u32,
    remaining: usize,
    rows: Vec<usize>, // in item order, regardless of completion order
    summary: String,
    items: Vec<String>,
    #[serde(default)]
    outcome: Option<String>,
    #[serde(default)]
    outcomes: Option<Vec<String>>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
struct Job {
    group: usize,
    slot: Option<usize>,
    item: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
struct Agent {
    group: usize,
    start: Start,
    restart: bool,
}

impl Run {
    pub fn new(id: impl Into<String>, loaded: Loaded, max_live: u32) -> Self {
        Self {
            id: id.into(), loaded, status: RunStatus::Running, max_live, nodes: Vec::new(),
            config: None, started: 0, ended: None, paused: None, cancelled_by: None, failure: None,
            activity: VecDeque::new(), clock: 0, initial_author: None, terminal_failure: None,
            scopes: Vec::new(), groups: Vec::new(), queue: VecDeque::new(),
            settled: VecDeque::new(), agents: BTreeMap::new(), programs: BTreeMap::new(), terminal: None,
        }
    }

    pub fn set_clock(&mut self, now_ms: i64) { self.clock = now_ms; }
    pub fn set_initial_author(&mut self, by: &str) { self.initial_author = Some(by.into()); }

    fn log(&mut self, row: Option<usize>, text: String) {
        if self.activity.len() >= 200 { self.activity.pop_front(); }
        self.activity.push_back(Activity { at: self.clock, path: row.map(|row| self.nodes[row].path.clone()), text });
    }

    pub fn start(&mut self) -> Vec<Action> {
        if self.active() && self.scopes.is_empty() {
            self.started = self.clock;
            self.log(None, "Run started".into());
            self.open(self.loaded.root.clone(), String::new(), "#main".into(), self.loaded.args.clone(), None);
        }
        self.pump()
    }

    pub fn started(&mut self, path: &str, session: &str) {
        if let Some(row) = self.agent_row(path) {
            self.nodes[row].session = Some(session.into());
        }
    }

    pub fn outcomes(&self, path: &str) -> Option<&[String]> {
        self.agent_row(path).map(|row| self.agent_outcomes(row))
    }

    fn agent_outcomes(&self, row: usize) -> &[String] {
        let group = &self.groups[self.agents[&row].group];
        group.outcomes.as_deref().unwrap_or_else(|| &self.graph(group.scope).nodes[group.node.unwrap()].outcomes)
    }

    pub fn done(&mut self, path: &str, outcome: &str, summary: &str, items: Vec<String>) -> Result<(), String> {
        let row = self.agent_row(path).ok_or_else(|| format!("{path} is not a running agent node"))?;
        let allowed = self.agent_outcomes(row);
        if !allowed.iter().any(|value| value == outcome) {
            return Err(format!("Invalid outcome {outcome:?} for {path}; use one of: {}", allowed.join(", ")));
        }
        let node = &mut self.nodes[row];
        node.outcome = Some(outcome.into());
        node.summary = Some(summary.into());
        node.items = items;
        Ok(())
    }

    pub fn ended(&mut self, path: &str) -> Vec<Action> {
        let Some(row) = self.agent_row(path) else { return Vec::new() };
        let node = &mut self.nodes[row];
        if node.outcome.is_some() {
            return self.finish_agent(row, NodeState::Done);
        }
        if node.state == NodeState::Running {
            let Some(session) = node.session.clone() else { return Vec::new() };
            node.state = NodeState::Asked;
            self.log(Some(row), format!("{path} asked for an outcome"));
            return vec![Action::Ask { path: path.into(), session }];
        }
        self.fail_agent(row)
    }

    pub fn failed(&mut self, path: &str) -> Vec<Action> {
        let Some(row) = self.agent_row(path) else { return Vec::new() };
        self.fail_agent(row)
    }

    fn fail_agent(&mut self, row: usize) -> Vec<Action> {
        let node = &mut self.nodes[row];
        node.outcome = Some("failed".into());
        node.summary = None;
        node.items.clear();
        self.finish_agent(row, NodeState::Failed)
    }

    fn finish_agent(&mut self, row: usize, state: NodeState) -> Vec<Action> {
        let group = self.agents.remove(&row).unwrap().group;
        self.count_live(self.groups[group].scope, false);
        self.complete(row, group, state);
        self.pump()
    }

    pub fn control(&mut self, control: Control, by: &str) -> Vec<Action> {
        match control {
            Control::Pause if self.status == RunStatus::Running => {
                self.status = RunStatus::Paused;
                self.paused = Some((self.clock, by.into()));
                self.log(None, format!("Run paused by {by}"));
            }
            Control::Resume if self.status == RunStatus::Paused => {
                self.status = RunStatus::Running;
                self.paused = None;
                self.log(None, format!("Run resumed by {by}"));
                return self.start();
            }
            Control::Cancel if self.active() => {
                let mut actions = Vec::new();
                self.retire(0, &mut actions);
                self.queue.clear();
                self.status = RunStatus::Cancelled;
                self.paused = None;
                self.ended = Some(self.clock);
                self.cancelled_by = Some(by.into());
                self.log(None, format!("Run cancelled by {by}"));
                actions.push(Action::Finished(self.status.clone()));
                return actions;
            }
            _ => {}
        }
        Vec::new()
    }

    pub fn restarted(&mut self) -> Vec<Action> {
        if !self.active() { return Vec::new() }
        for (&row, agent) in &mut self.agents {
            self.nodes[row].session = None;
            self.nodes[row].state = NodeState::Running;
            agent.restart = true;
        }
        for (&row, program) in &mut self.programs {
            program.restart = self.nodes[row].state == NodeState::Running;
        }
        self.start()
    }

    pub fn path_of(&self, session: &str) -> Option<&str> {
        self.nodes.iter().rev().find(|node| node.session.as_deref() == Some(session)).map(|node| node.path.as_str())
    }

    pub fn channel_origin(&self, path: &str, channel: &str) -> Option<&str> {
        if channel == crate::MAIN { return None; }
        let (row, group) = self.live_rows().find(|&(row, _)| self.nodes[row].path == path)?;
        let mut scope = self.groups[group].scope;
        if self.scopes[scope].main != channel { return Some(self.nodes[row].path.as_str()); }
        while let Some((instance, group)) = self.scopes[scope].parent {
            scope = self.groups[group].scope;
            if self.scopes[scope].main != channel { return Some(self.nodes[instance].path.as_str()); }
        }
        None
    }

    pub fn to_record(&self) -> String {
        serde_json::to_string(self).expect("run consists of JSON-serializable values")
    }

    pub fn from_record(text: &str) -> Result<Self, String> {
        serde_json::from_str(text).map_err(|err| err.to_string())
    }

    fn active(&self) -> bool { matches!(self.status, RunStatus::Running | RunStatus::Paused) }

    fn agent_row(&self, path: &str) -> Option<usize> {
        self.agents.iter().find_map(|(&row, agent)| (!agent.restart && self.nodes[row].path == path).then_some(row))
    }

    fn graph(&self, scope: usize) -> &Graph { self.loaded.graph(&self.scopes[scope].graph) }

    fn parent(&self, scope: usize) -> Option<usize> {
        self.scopes[scope].parent.map(|(_, group)| self.groups[group].scope)
    }

    fn lineage(&self, scope: usize) -> impl Iterator<Item = usize> + '_ {
        std::iter::successors(Some(scope), |&id| self.parent(id))
    }

    fn count_live(&mut self, mut scope: usize, add: bool) {
        loop {
            if add { self.scopes[scope].live += 1 } else { self.scopes[scope].live -= 1 }
            let Some(parent) = self.parent(scope) else { break };
            scope = parent;
        }
    }

    fn open(&mut self, graph: String, prefix: String, main: String, args: BTreeMap<String, String>, parent: Option<(usize, usize)>) {
        let model = self.loaded.graph(&graph);
        let progress = model.nodes.iter().map(|_| Progress {
            added_by: parent.map_or_else(|| self.initial_author.clone(), |(row, _)| self.nodes[row].added_by.clone()),
            added_at: parent.and_then(|(row, _)| self.nodes[row].added_at),
            ..Progress::default()
        }).collect();
        let scope = self.scopes.len();
        self.scopes.push(Scope {
            progress, edge_visits: vec![0; model.edges.len()],
            graph, prefix, main, args, parent, closed: false, live: 0, triggers: VecDeque::new(),
        });
        self.activate(scope);
    }

    fn dependency(&self, scope: usize, node: &str) -> Option<usize> {
        let index = self.graph(scope).nodes.iter().position(|value| value.id == node)?;
        let progress = &self.scopes[scope].progress[index];
        if progress.unfinished == 0 { progress.latest } else { None }
    }

    fn output(&self, scope: usize, node: &str) -> Option<(&str, &[String])> {
        let index = self.graph(scope).nodes.iter().position(|value| value.id == node)?;
        let group = &self.groups[self.scopes[scope].progress[index].latest?];
        (group.remaining == 0).then_some((group.summary.as_str(), group.items.as_slice()))
    }

    fn ready(&self, scope: usize, node: usize, automatic: bool) -> bool {
        let model = &self.graph(scope).nodes[node];
        let last = self.scopes[scope].progress[node].latest;
        let mut fresh = last.is_none();
        for dependency in model.after.iter().map(String::as_str).chain(model.for_each.as_deref().and_then(item_source)) {
            let Some(group) = self.dependency(scope, dependency) else { return false };
            fresh |= last.is_some_and(|last| group > last);
        }
        !automatic || fresh
    }

    fn activate_new(&mut self, scope: usize) { self.activate_with(scope, false); }

    fn activate(&mut self, scope: usize) {
        self.activate_with(scope, true);
    }

    fn activate_with(&mut self, scope: usize, revisit: bool) {
        if self.scopes[scope].closed { return }
        for _ in 0..self.scopes[scope].triggers.len() {
            let trigger = self.scopes[scope].triggers.pop_front().unwrap();
            let node = match trigger {
                Trigger::LegacyTarget(node) => node,
                Trigger::Edge { edge } => {
                    let graph = self.graph(scope);
                    graph.nodes.iter().position(|node| node.id == graph.edges[edge].to).unwrap()
                }
            };
            if self.ready(scope, node, false) {
                self.enqueue(scope, node);
            } else {
                self.scopes[scope].triggers.push_back(trigger);
            }
        }
        for node in 0..self.graph(scope).nodes.len() {
            if !revisit && self.scopes[scope].progress[node].latest.is_some() { continue }
            let graph = self.graph(scope);
            if !graph.edges.iter().any(|edge| edge.to == graph.nodes[node].id) && self.ready(scope, node, true) {
                self.enqueue(scope, node);
            }
        }
    }

    fn enqueue(&mut self, scope: usize, node: usize) {
        let group = self.groups.len();
        let items = self.graph(scope).nodes[node].for_each.as_deref().and_then(item_source)
            .map(|source| self.output(scope, source).unwrap().1.to_vec());
        let remaining = items.as_ref().map_or(1, Vec::len);
        let progress = &mut self.scopes[scope].progress[node];
        progress.visit += 1;
        progress.latest = Some(group);
        progress.unfinished += 1;
        self.groups.push(Group {
            scope, node: Some(node), visit: progress.visit, remaining, rows: Vec::with_capacity(remaining),
            summary: String::new(), items: Vec::new(), outcome: None, outcomes: None,
        });
        if let Some(items) = items {
            self.queue.extend(items.into_iter().enumerate().map(|(slot, item)| Job { group, slot: Some(slot), item: Some(item) }));
        } else {
            self.queue.push_back(Job { group, slot: None, item: None });
        }
        if remaining == 0 { self.settled.push_back(group); }
    }

    fn launch(&mut self, job: Job) -> Option<Action> {
        let group = &self.groups[job.group];
        let scope = group.scope;
        let context = &self.scopes[scope];
        let model = &self.graph(scope).nodes[group.node.unwrap()];
        let mut path = qualify(&context.prefix, &model.id);
        use std::fmt::Write as _;
        if let Some(slot) = job.slot { let _ = write!(path, "[{slot}]"); }
        if group.visit > 1 { let _ = write!(path, "@{}", group.visit); }
        let channel = model.channel.as_deref().map(|name| {
            if name == "#main" { context.main.clone() }
            else { format!("#{}", qualify(&context.prefix, name.trim_start_matches('#'))) }
        });
        let expand = |template| render_with(template, &context.args, job.item.as_deref(), &|node| self.output(scope, node));
        let row = self.nodes.len();
        let node = NodeRun {
            path: path.clone(), node: model.id.clone(), instance: context.prefix.clone(), item: job.item.clone(),
            visit: group.visit, state: NodeState::Running, outcome: None, summary: None, items: Vec::new(), session: None,
            visits: vec![Visit { n: group.visit, started: self.clock, ended: None, outcome: None, exit: None, output: None }],
            added_by: context.progress[group.node.unwrap()].added_by.clone(), added_at: context.progress[group.node.unwrap()].added_at,
            pending: None, invocation: None, approval: None, approval_at: None,
        };
        match &model.kind {
            NodeKind::Agent(agent) => {
                let start = Start {
                    label: path.clone(), path, agent: agent.agent.clone(), prompt: expand(&agent.prompt),
                    harness: agent.harness.clone().unwrap_or_else(|| "omp".into()), model: agent.model.clone(),
                    access: agent.access.clone().unwrap_or_else(|| "read-only".into()),
                    isolation: agent.isolation.clone().unwrap_or_else(|| "shared".into()), main: context.main.clone(), channel,
                };
                self.begin_node(node);
                self.groups[job.group].rows.push(row);
                self.agents.insert(row, Agent { group: job.group, start: start.clone(), restart: false });
                self.count_live(scope, true);
                Some(Action::Start(start))
            }
            NodeKind::Program(program) => {
                let exec = Exec {
                    label: path.clone(), argv: program.argv.as_ref().map(|argv| argv.iter().map(|arg| expand(arg)).collect()),
                    shell: program.shell.clone(), env: self.program_env(scope, &path, job.item.as_deref()), path,
                    timeout_ms: program.timeout_ms.unwrap_or(600_000), main: context.main.clone(), channel,
                };
                let live = program::LiveProgram { group: job.group, exec: exec.clone(), exit: program.exit.clone(), restart: false };
                self.begin_node(node);
                self.groups[job.group].rows.push(row);
                self.programs.insert(row, live);
                self.count_live(scope, true);
                Some(Action::Exec(exec))
            }
            NodeKind::Graph { graph, args } => {
                let args = args.iter().map(|(key, template)| (key.clone(), expand(template))).collect();
                let graph = graph.clone();
                let main = channel.unwrap_or_else(|| context.main.clone());
                self.begin_node(node);
                self.groups[job.group].rows.push(row);
                self.open(graph, path, main, args, Some((row, job.group)));
                None
            }
        }
    }

    fn begin_node(&mut self, node: NodeRun) {
        let text = format!("{} started, visit {}", node.path, node.visit);
        let row = self.nodes.len();
        self.nodes.push(node);
        self.log(Some(row), text);
    }

    fn finish_node(&mut self, row: usize, state: NodeState) {
        let node = &mut self.nodes[row];
        node.state = state;
        node.pending = None;
        let outcome = node.outcome.clone();
        let visit = node.current_visit();
        visit.ended = Some(self.clock);
        let exit = visit.exit.map_or_else(String::new, |code| format!(" (exit {code})"));
        visit.outcome = outcome;
        let status = match state {
            NodeState::Cancelled => "cancelled",
            NodeState::Failed => "failed",
            _ => "finished",
        };
        let text = format!("{} → {}{exit}, visit {}", node.path,
            node.outcome.as_deref().filter(|_| state != NodeState::Cancelled).unwrap_or(status), node.visit);
        self.log(Some(row), text);
    }

    fn complete(&mut self, row: usize, group: usize, state: NodeState) {
        self.finish_node(row, state);
        self.groups[group].remaining -= 1;
        if self.groups[group].remaining == 0 { self.settled.push_back(group); }
    }

    fn group_outcome(&self, group: &Group, outcomes: &[String]) -> Option<String> {
        let outcomes = group.outcomes.as_deref().unwrap_or(outcomes);
        group.rows.iter().filter_map(|&row| self.nodes[row].outcome.as_deref()).max_by_key(|value| {
            outcomes.iter().position(|allowed| allowed == value).unwrap_or(usize::MAX)
        }).map(str::to_owned)
    }

    fn trigger(&mut self, scope: usize, edge: usize) -> bool {
        let limit = self.graph(scope).edges[edge].max_visits;
        let state = &mut self.scopes[scope];
        let visits = &mut state.edge_visits[edge];
        if limit.is_some_and(|limit| *visits >= limit) { return false }
        *visits = visits.saturating_add(1);
        state.triggers.push_back(Trigger::Edge { edge });
        true
    }

    fn settle(&mut self, id: usize, actions: &mut Vec<Action>) {
        let Group { scope, node: Some(node), ref rows, .. } = self.groups[id] else { return };
        if self.scopes[scope].closed { return }
        let outcome = self.group_outcome(&self.groups[id], &self.graph(scope).nodes[node].outcomes);
        let mut summaries = rows.iter().filter_map(|&row| self.nodes[row].summary.as_deref());
        let mut summary = summaries.next().unwrap_or_default().to_owned();
        for value in summaries {
            summary.push('\n');
            summary.push_str(value);
        }
        let items = rows.iter().flat_map(|&row| self.nodes[row].items.iter().cloned()).collect();
        self.groups[id].summary = summary;
        self.groups[id].items = items;
        self.groups[id].outcome.clone_from(&outcome);
        self.scopes[scope].progress[node].unfinished -= 1;
        if let Some(outcome) = outcome {
            let mut fired = false;
            for index in 0..self.graph(scope).edges.len() {
                let graph = self.graph(scope);
                let edge = &graph.edges[index];
                if edge.from != graph.nodes[node].id || edge.on != outcome { continue }
                fired |= self.trigger(scope, index);
            }
            if !fired {
                if let Some((row, parent_group)) = self.scopes[scope].parent {
                    if self.graph(scope).interface.as_ref().is_some_and(|i| i.outcomes.contains(&outcome)) {
                        self.retire(scope, actions);
                        self.nodes[row].outcome = Some(outcome);
                        self.nodes[row].summary = Some(std::mem::take(&mut self.groups[id].summary));
                        self.nodes[row].items = std::mem::take(&mut self.groups[id].items);
                        self.complete(row, parent_group, NodeState::Done);
                        return;
                    }
                } else {
                    self.terminal = Some(outcome);
                    self.terminal_failure = self.groups[id].rows.iter().rev().find_map(|&row| {
                        let node = &self.nodes[row];
                        (node.state == NodeState::Failed && node.outcome == self.terminal)
                            .then(|| {
                                let reason = node.summary.as_deref().and_then(|text| text.lines().rev().find(|line| !line.trim().is_empty()));
                                reason.map_or_else(|| format!("{} failed", node.path), |reason| {
                                    let end = reason.floor_char_boundary(reason.len().min(240));
                                    format!("{}: {}", node.path, &reason[..end])
                                })
                            })
                    });
                }
            }
        }
        self.activate(scope);
    }

    fn retire(&mut self, scope: usize, actions: &mut Vec<Action>) {
        let descendant = |run: &Self, id| run.lineage(id).any(|ancestor| ancestor == scope);
        let live = self.live_rows().filter_map(|(row, group)| descendant(self, self.groups[group].scope).then_some(row)).collect::<Vec<_>>();
        for row in live {
            self.stop(row, actions);
        }
        for id in scope..self.scopes.len() {
            if self.scopes[id].closed || !descendant(self, id) { continue }
            self.scopes[id].closed = true;
            self.scopes[id].triggers.clear();
            if id != scope {
                let (row, _) = self.scopes[id].parent.unwrap();
                self.finish_node(row, NodeState::Cancelled);
            }
        }
        self.queue.retain(|job| !self.scopes[self.groups[job.group].scope].closed);
    }

    fn live_rows(&self) -> impl Iterator<Item = (usize, usize)> + '_ {
        self.agents.iter().map(|(&row, agent)| (row, agent.group))
            .chain(self.programs.iter().map(|(&row, program)| (row, program.group)))
    }

    fn stop(&mut self, row: usize, actions: &mut Vec<Action>) {
        let group = match self.agents.remove(&row) {
            Some(agent) => agent.group,
            None => {
                let program = self.programs.remove(&row).unwrap();
                actions.push(Action::Kill { path: program.exec.path });
                program.group
            }
        };
        self.count_live(self.groups[group].scope, false);
        self.finish_node(row, NodeState::Cancelled);
        let node = &self.nodes[row];
        if let Some(session) = &node.session {
            actions.push(Action::Stop { path: node.path.clone(), session: session.clone() });
        }
    }

    fn can_launch(&self, job: &Job) -> bool {
        let group = &self.groups[job.group];
        if matches!(self.graph(group.scope).nodes[group.node.unwrap()].kind, NodeKind::Graph { .. }) { return true }
        self.scopes[0].live < self.max_live && self.lineage(group.scope).all(|id| {
            self.graph(id).concurrency.is_none_or(|limit| self.scopes[id].live < limit)
        })
    }

    fn pump(&mut self) -> Vec<Action> {
        let mut actions = Vec::new();
        if !self.active() || self.scopes.is_empty() { return actions }
        if self.status == RunStatus::Running {
            for agent in self.agents.values_mut().filter(|agent| agent.restart) {
                agent.restart = false;
                actions.push(Action::Start(agent.start.clone()));
            }
            for (&row, program) in self.programs.iter_mut().filter(|(_, program)| program.restart) {
                if self.nodes[row].pending.is_some() {
                    self.nodes[row].current_visit().started = self.clock;
                }
                program.restart = false;
                actions.push(Action::Exec(program.exec.clone()));
            }
        }
        loop {
            while let Some(group) = self.settled.pop_front() { self.settle(group, &mut actions); }
            let running = self.status == RunStatus::Running;
            if running {
                if let Some(index) = self.queue.iter().position(|job| self.can_launch(job)) {
                    let job = self.queue.remove(index).unwrap();
                    if let Some(action) = self.launch(job) { actions.push(action); }
                    continue;
                }
            }
            // A child with no remaining work cannot produce an interface result.
            let stalled = (1..self.scopes.len()).rev().find(|&id| {
                let scope = &self.scopes[id];
                !scope.closed && scope.live == 0 && ((running && self.scopes[0].live == 0) || !self.queue.iter().any(|job| {
                    self.lineage(self.groups[job.group].scope).any(|ancestor| ancestor == id)
                }))
            });
            if let Some(id) = stalled {
                let (row, group) = self.scopes[id].parent.unwrap();
                self.retire(id, &mut actions);
                self.nodes[row].outcome = Some("failed".into());
                self.complete(row, group, NodeState::Failed);
                continue;
            }
            if running && self.scopes[0].live == 0 {
                self.queue.clear();
                self.failure = self.terminal_failure.take();
                let outcome = self.terminal.take();
                self.status = if self.failure.is_some() { RunStatus::Failed } else { RunStatus::Finished { outcome } };
                self.ended = Some(self.clock);
                self.log(None, self.failure.clone().unwrap_or_else(|| "Run finished".into()));
                actions.push(Action::Finished(self.status.clone()));
            }
            break;
        }
        actions
    }
}

impl NodeRun {
    fn current_visit(&mut self) -> &mut Visit {
        if self.visits.is_empty() {
            self.visits.push(Visit { n: self.visit, started: 0, ended: None, outcome: None, exit: None, output: None });
        }
        self.visits.last_mut().unwrap()
    }
}

fn item_source(reference: &str) -> Option<&str> { reference.strip_suffix(".items") }

fn qualify(prefix: &str, name: &str) -> String {
    if prefix.is_empty() { name.to_owned() } else { format!("{prefix}/{name}") }
}

pub fn render(template: &str, args: &BTreeMap<String, String>, item: Option<&str>, outputs: &dyn Fn(&str) -> Option<(String, Vec<String>)>) -> String {
    render_with(template, args, item, outputs)
}

fn render_with<S: AsRef<str>, I: AsRef<[String]>>(
    mut template: &str, args: &BTreeMap<String, String>, item: Option<&str>,
    outputs: &dyn Fn(&str) -> Option<(S, I)>,
) -> String {
    let mut result = String::with_capacity(template.len());
    while let Some((before, rest)) = template.split_once("{{") {
        let Some((token, after)) = rest.split_once("}}") else { break };
        result.push_str(before);
        let key = token.trim();
        if key == "item" {
            result.push_str(item.unwrap_or_default());
        } else if let Some(arg) = key.strip_prefix("args.") {
            if let Some(value) = args.get(arg) { result.push_str(value); }
        } else if let Some(node) = key.strip_suffix(".summary") {
            if let Some((summary, _)) = outputs(node) { result.push_str(summary.as_ref()); }
        } else if let Some(node) = item_source(key) {
            if let Some((_, items)) = outputs(node) {
                for (index, item) in items.as_ref().iter().enumerate() {
                    if index != 0 { result.push('\n'); }
                    result.push_str(item);
                }
            }
        } else {
            result.push_str("{{");
            result.push_str(token);
            result.push_str("}}");
        }
        template = after;
    }
    result.push_str(template);
    result
}

#[cfg(test)]
mod tests;
