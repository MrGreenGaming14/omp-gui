use std::borrow::Cow;
use std::collections::{BTreeMap, HashMap};
use std::fmt;

use iced::widget::{column, row, text_editor};
use iced::{Element, Fill};
use omgui_jam::graph::{AgentNode, Edge, Graph, Node, NodeKind, ProgramNode};
use omgui_ui_kit::style::{self, ButtonKind as B, Tone};
use omgui_ui_kit::theme::{SpaceRole as S, TextRole as T, sp, text_size, tokens};
use omgui_ui_kit::widgets as w;

use super::graph::{Msg, message};

#[derive(Clone, Debug)]
pub(crate) enum Edit {
    Select(String), EditEdge(usize), Close, Begin, Add(Kind), Connect, Delete,
    Advanced, CommandKind(CommandKind), Program(ProgramField, String),
    Node(Field, String), Prompt(text_editor::Action), Edge(Port, String), Apply, Discard,
}

#[derive(Clone, Copy, Debug)]
pub(crate) enum Field { Id, Agent, Outcomes, ForEach, After, Channel }


#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Kind { Agent, Program }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum CommandKind { Argv, Shell }

#[derive(Clone, Copy, Debug)]
pub(crate) enum ProgramField { Argv, Shell, Exit, Timeout }

impl fmt::Display for CommandKind {
    fn fmt(&self, out: &mut fmt::Formatter<'_>) -> fmt::Result {
        out.write_str(match self { Self::Argv => "Argument list", Self::Shell => "Shell command" })
    }
}
#[derive(Clone, Copy, Debug)]
pub(crate) enum Port { On, MaxVisits }

#[derive(Default)]
pub(crate) struct Editor {
    draft: Option<Graph>,
    selection: Option<Selection>,
    programs: HashMap<usize, ProgramForm>,
    advanced: bool,
    pub connect: Option<String>,
    pub conflict: bool,
}

enum Selection { Node(NodeForm), Edge(usize) }

struct NodeForm {
    index: usize,
    outcomes: String,
    after: String,
    prompt: text_editor::Content,
}

struct ProgramForm {
    argv: String,
    exit: String,
    timeout: String,
}

impl ProgramForm {
    fn new(program: &ProgramNode) -> Self {
        Self {
            argv: program.argv.as_ref().map_or(String::new(), |argv| serde_json::to_string(argv).unwrap()),
            exit: if program.exit.is_empty() { String::new() } else { serde_json::to_string(&program.exit).unwrap() },
            timeout: program.timeout_ms.map(|n| n.to_string()).unwrap_or_default(),
        }
    }

    fn update(&mut self, program: &mut ProgramNode, field: ProgramField, value: String) {
        match field {
            ProgramField::Argv => {
                self.argv = value;
                if let Ok(argv) = serde_json::from_str(&self.argv) { program.argv = Some(argv); }
            }
            ProgramField::Shell => program.shell = Some(value),
            ProgramField::Exit => {
                self.exit = value;
                if self.exit.trim().is_empty() { program.exit.clear(); }
                else if let Ok(exit) = serde_json::from_str(&self.exit) { program.exit = exit; }
            }
            ProgramField::Timeout => {
                self.timeout = value;
                if self.timeout.trim().is_empty() { program.timeout_ms = None; }
                else if let Ok(timeout) = self.timeout.trim().parse() { program.timeout_ms = Some(timeout); }
            }
        }
    }

    fn error(&self, program: &ProgramNode) -> Option<&'static str> {
        if program.shell.is_none() && serde_json::from_str::<Vec<String>>(&self.argv).is_err() {
            return Some("Arguments must be a JSON list of strings, for example [\"cargo\", \"check\"].");
        }
        if !self.exit.trim().is_empty() && serde_json::from_str::<BTreeMap<String, String>>(&self.exit).is_err() {
            return Some("Exit map must be a JSON object, for example {\"0\":\"pass\",\"*\":\"fail\"}.");
        }
        if !self.timeout.trim().is_empty() && self.timeout.trim().parse::<u64>().is_err() {
            return Some("Timeout must be a whole number of milliseconds.");
        }
        None
    }
}

impl NodeForm {
    fn new(index: usize, node: &Node) -> Self {
        let prompt = match &node.kind { NodeKind::Agent(agent) => &agent.prompt, _ => "" };
        Self { index, outcomes: node.outcomes.join(", "), after: node.after.join(", "), prompt: text_editor::Content::with_text(prompt) }
    }
}

impl Editor {
    pub(crate) fn graph<'a>(&'a self, saved: &'a Graph) -> &'a Graph { self.draft.as_ref().unwrap_or(saved) }
    pub fn editing(&self) -> bool { self.draft.is_some() }
    pub fn changes(&self, saved: &Graph) -> usize {
        let Some(draft) = &self.draft else { return 0 };
        let mut edges = HashMap::<_, (usize, usize)>::new();
        let ids: std::collections::HashSet<_> = draft.nodes.iter().map(|node| &node.id).collect();
        for edge in saved.edges.iter().filter(|edge| !draft.edges.contains(edge)) {
            if !ids.contains(&edge.from) || !ids.contains(&edge.to) { continue; }
            edges.entry((&edge.from, &edge.to)).or_default().0 += 1;
        }
        for edge in draft.edges.iter().filter(|edge| !saved.edges.contains(edge)) {
            edges.entry((&edge.from, &edge.to)).or_default().1 += 1;
        }
        saved.nodes.iter().filter(|node| !draft.nodes.contains(node)).count()
            + draft.nodes.iter().filter(|node| !saved.nodes.iter().any(|old| old.id == node.id)).count()
            + edges.values().map(|&(removed, added)| removed.max(added)).sum::<usize>()
    }

    pub fn program_error<'a>(&self, graph: &'a Graph) -> impl Iterator<Item = (&'a str, &'static str)> {
        let errors = graph.nodes.iter().enumerate().filter_map(|(index, node)| {
            let NodeKind::Program(program) = &node.kind else { return None };
            let error = self.programs.get(&index).and_then(|form| form.error(program)).or_else(|| {
                (program.shell.as_deref().is_some_and(|shell| shell.trim().is_empty())
                    || program.argv.as_ref().is_some_and(|argv| argv.is_empty())).then_some("Enter a command.")
            })?;
            Some((node.id.as_str(), error))
        }).collect::<Vec<_>>();
        errors.into_iter()
    }
    pub(crate) fn selected(&self) -> Option<usize> {
        match &self.selection { Some(Selection::Node(form)) => Some(form.index), _ => None }
    }

    pub fn edge(&self) -> Option<usize> {
        match self.selection { Some(Selection::Edge(index)) => Some(index), _ => None }
    }

    pub fn selected_id<'a>(&self, graph: &'a Graph) -> Option<&'a str> {
        graph.nodes.get(self.selected()?).map(|node| node.id.as_str())
    }

    pub(crate) fn graph_changed(&mut self) {
        if self.editing() { self.conflict = true; }
        else { self.selection = None; }
    }

    // Report edits that change automatic placement (rather than just a label or form focus).
    pub(crate) fn edit(&mut self, saved: &Graph, edit: Edit) -> bool {
        match edit {
            Edit::Begin => { self.draft.get_or_insert_with(|| saved.clone()); false }
            Edit::Advanced => { self.advanced = !self.advanced; false }
            Edit::Connect => {
                if self.editing() { self.connect = self.selected_id(self.graph(saved)).map(str::to_owned); }
                false
            }
            Edit::Select(id) => {
                let Some(index) = self.graph(saved).nodes.iter().position(|node| node.id == id) else {
                    self.selection = None;
                    return false;
                };
                if let Some(from) = self.connect.take() {
                    let graph = self.draft.as_mut().unwrap();
                    self.selection = Some(Selection::Edge(graph.edges.len()));
                    graph.edges.push(Edge { max_visits: (from == id).then_some(1), from, to: id, on: String::new() });
                    return true;
                }
                self.advanced = false;
                let form = NodeForm::new(index, &self.graph(saved).nodes[index]);
                self.selection = Some(Selection::Node(form));
                false
            }
            Edit::EditEdge(index) => {
                if index < self.graph(saved).edges.len() { self.selection = Some(Selection::Edge(index)); }
                false
            }
            Edit::Close => { self.selection = None; false }
            Edit::Discard => { *self = Self::default(); true }
            Edit::Apply => unreachable!(),
            edit => {
                let Some(graph) = &mut self.draft else { return false };
                let limit = match &edit {
                    Edit::Edge(Port::MaxVisits, value) if !value.trim().is_empty() => match value.trim().parse() {
                        Ok(n) => Some(n),
                        Err(_) => return false,
                    },
                    _ => None,
                };
                if let Edit::Prompt(action) = &edit {
                    if !action.is_edit() {
                        if let Some(Selection::Node(form)) = &mut self.selection { form.prompt.perform(action.clone()); }
                        return false;
                    }
                }
                if matches!(&edit, Edit::Node(Field::Id, id) if self.selection.as_ref().is_some_and(|sel| {
                    matches!(sel, Selection::Node(form) if graph.nodes.iter().enumerate().any(|(i, node)| i != form.index && node.id == id.trim()))
                })) { return false; }
                match (edit, &mut self.selection) {
                    (Edit::Add(kind), _) => {
                        let index = graph.nodes.len();
                        let node = new_node(graph, kind);
                        self.selection = Some(Selection::Node(NodeForm::new(index, &node)));
                        graph.nodes.push(node);
                        true
                    }
                    (Edit::Delete, Some(Selection::Node(form))) => {
                        let id = graph.nodes.remove(form.index).id;
                        graph.edges.retain(|edge| edge.from != id && edge.to != id);
                        for node in &mut graph.nodes {
                            node.after.retain(|dep| dep != &id);
                            if node.for_each.as_deref().and_then(|value| value.strip_suffix(".items")) == Some(&id) { node.for_each = None; }
                        }
                        self.programs = std::mem::take(&mut self.programs).into_iter()
                            .filter_map(|(i, value)| (i != form.index).then(|| (i - usize::from(i > form.index), value))).collect();
                        self.selection = None;
                        true
                    }
                    (Edit::Delete, Some(Selection::Edge(index))) => {
                        graph.edges.remove(*index);
                        self.selection = None;
                        true
                    }
                    (Edit::Node(Field::Id, value), Some(Selection::Node(form))) => {
                        rename(graph, form.index, value.trim());
                        form.after = graph.nodes[form.index].after.join(", ");
                        true
                    }
                    (Edit::Node(field, value), Some(Selection::Node(form))) => {
                        let node = &mut graph.nodes[form.index];
                        match field {
                            Field::Id => unreachable!(),
                            Field::Agent => if let NodeKind::Agent(agent) = &mut node.kind { agent.agent = optional(value); },
                            Field::Outcomes => { node.outcomes = list(&value); form.outcomes = value; }
                            Field::ForEach => node.for_each = optional(value),
                            Field::After => { node.after = list(&value); form.after = value; return true; }
                            Field::Channel => node.channel = optional(value),
                        }
                        false
                    }
                    (Edit::CommandKind(kind), Some(Selection::Node(form))) => {
                        if let NodeKind::Program(program) = &mut graph.nodes[form.index].kind {
                            let fields = self.programs.entry(form.index).or_insert_with(|| ProgramForm::new(program));
                            match kind {
                                CommandKind::Argv => {
                                    program.shell = None;
                                    program.argv = Some(serde_json::from_str(&fields.argv).unwrap_or_default());
                                    if fields.argv.is_empty() { fields.argv = "[]".into(); }
                                }
                                CommandKind::Shell => { program.argv = None; program.shell = Some(String::new()); }
                            }
                        }
                        false
                    }
                    (Edit::Program(field, value), Some(Selection::Node(form))) => {
                        if let NodeKind::Program(program) = &mut graph.nodes[form.index].kind {
                            self.programs.entry(form.index).or_insert_with(|| ProgramForm::new(program)).update(program, field, value);
                        }
                        false
                    }
                    (Edit::Prompt(action), Some(Selection::Node(form))) => {
                        form.prompt.perform(action);
                        if let NodeKind::Agent(agent) = &mut graph.nodes[form.index].kind { agent.prompt = form.prompt.text(); }
                        false
                    }
                    (Edit::Edge(port, value), Some(Selection::Edge(index))) => {
                        let edge = &mut graph.edges[*index];
                        match port {
                            Port::On => { edge.on = value; return false; }
                            Port::MaxVisits => edge.max_visits = limit,
                        }
                        true
                    }
                    _ => false,
                }
            }
        }
    }

    pub fn pane<'a>(&'a self, graph: &'a Graph, saved: &'a Graph) -> Option<Element<'a, Msg>> {
        let head = |label| row![w::label(label, T::Label, Tone::Normal).width(Fill), button("×", B::Ghost, Some(Edit::Close))];
        let body = match self.selection.as_ref()? {
            Selection::Node(form) => {
                let node = &graph.nodes[form.index];
                let kind = match &node.kind { NodeKind::Agent(_) => "agent", NodeKind::Graph { .. } => "graph instance", NodeKind::Program(_) => "program" };
                let mut fields = column![head(format!("{}  {kind}", node.id))].spacing(sp(S::S));
                let program = matches!(&node.kind, NodeKind::Program(_));
                if program && !saved.nodes.iter().any(|old| old.id == node.id) {
                    fields = fields.push(w::label("New program node (draft)", T::Caption, Tone::Muted));
                }
                if self.editing() {
                    let input = |label, value: &str, field| field_view(label, value, move |v| message(Edit::Node(field, v)));
                    fields = fields.push(input("Id", &node.id, Field::Id));
                    match &node.kind {
                        NodeKind::Agent(agent) => {
                            let prompt = text_editor(&form.prompt).placeholder("Prompt").on_action(move |v| message(Edit::Prompt(v)))
                                .height(sp(S::Xl) * 3.0).style(style::editor).size(text_size(T::Body)).font(tokens().font(T::Body));
                            fields = fields.push(input("Agent (optional)", agent.agent.as_deref().unwrap_or_default(), Field::Agent))
                                .push(w::label("Prompt", T::Caption, Tone::Muted)).push(prompt);
                        }
                        NodeKind::Graph { graph, .. } => { fields = fields.push(w::label(format!("Graph: {graph}"), T::Body, Tone::Normal)); }
                        NodeKind::Program(program) => {
                            let initial;
                            let draft = if let Some(draft) = self.programs.get(&form.index) { draft }
                                else { initial = ProgramForm::new(program); &initial };
                            let (kind, field, value) = if let Some(shell) = &program.shell {
                                (CommandKind::Shell, ProgramField::Shell, shell.as_str())
                            } else {
                                (CommandKind::Argv, ProgramField::Argv, draft.argv.as_str())
                            };
                            let input = |label, value: &str, field| field_view(label, value, move |v| message(Edit::Program(field, v)));
                            fields = fields.push(input(if kind == CommandKind::Shell { "Command" } else { "Arguments (JSON list)" }, value, field));
                            if self.advanced {
                                fields = fields.push(w::pick([CommandKind::Argv, CommandKind::Shell], Some(kind), "Command type", move |kind| message(Edit::CommandKind(kind))))
                                    .push(input("Exit map (optional JSON object)", &draft.exit, ProgramField::Exit))
                                    .push(input("Timeout (optional ms)", &draft.timeout, ProgramField::Timeout));
                            } else {
                                fields = fields.push(w::label("Exit → outcome", T::Caption, Tone::Muted))
                                    .push(super::graph::detail::exit_mapping(node, &program.exit));
                            }
                        }
                    }
                    if !program || self.advanced {
                        fields = fields.push(input("Outcomes (comma separated)", &form.outcomes, Field::Outcomes))
                            .push(input("For each (node.items)", node.for_each.as_deref().unwrap_or_default(), Field::ForEach))
                            .push(input("After (comma separated)", &form.after, Field::After))
                            .push(input("Channel (optional)", node.channel.as_deref().unwrap_or_default(), Field::Channel));
                    }
                    fields = fields.push(row![button("Connect from here", B::Secondary, Some(Edit::Connect)),
                        button("Delete", B::Ghost, Some(Edit::Delete)),
                        program.then(|| button(if self.advanced { "Hide definition" } else { "Definition" }, B::Ghost, Some(Edit::Advanced)))].spacing(sp(S::Xs)).wrap());
                }
                fields
            }
            Selection::Edge(index) => {
                let edge = &graph.edges[*index];
                let max_visits = edge.max_visits.map(|n| n.to_string()).unwrap_or_default();
                let mut fields = column![head(format!("Edge  {} → {}", edge.from, edge.to)),
                    w::label(format!("On which outcome of {}?", edge.from), T::Body, Tone::Muted)].spacing(sp(S::Xs));
                if let Some(from) = graph.nodes.iter().find(|node| node.id == edge.from) {
                    for outcome in from.outcomes.iter().map(String::as_str)
                        .chain(std::iter::once("failed").chain(matches!(&from.kind, NodeKind::Program(_)).then_some("denied"))
                            .filter(|on| !from.outcomes.iter().any(|own| own == on))) {
                        fields = fields.push(w::row_button(w::label(outcome, T::Body, super::runs::outcome_tone(outcome)),
                            outcome == edge.on, message(Edit::Edge(Port::On, outcome.to_owned()))));
                    }
                }
                fields.push(field_view("Max visits", &max_visits, |v| message(Edit::Edge(Port::MaxVisits, v))))
                    .push(button("Delete edge", B::Ghost, Some(Edit::Delete)))
            }
        };
        Some(body.width(Fill).into())
    }
}

fn field_view<'a>(label: &'static str, value: &str, edit: impl Fn(String) -> Msg + 'a) -> Element<'a, Msg> {
    column![w::label(label, T::Caption, Tone::Muted), w::field(label, value, edit).id(format!("jam.graph.{label}"))].spacing(sp(S::Xs)).into()
}

pub fn button<'a>(label: &'a str, kind: B, edit: Option<Edit>) -> Element<'a, Msg> {
    w::text_button(label, kind, edit.map(message)).into()
}

fn optional(value: String) -> Option<String> { (!value.trim().is_empty()).then(|| value.trim().to_owned()) }

fn list(value: &str) -> Vec<String> {
    value.split(',').map(str::trim).filter(|s| !s.is_empty()).map(str::to_owned).collect()
}

pub(crate) fn starter() -> Graph {
    Graph { name: "Session graph".into(), description: String::new(), path: Default::default(), args: Default::default(),
        concurrency: None, interface: None, nodes: Vec::new(), edges: Vec::new() }
}

pub(crate) fn command<'a>(argv: Option<&[String]>, shell: Option<&'a str>) -> Cow<'a, str> {
    match (argv, shell) {
        (_, Some(shell)) => Cow::Borrowed(shell),
        (Some(argv), None) => Cow::Owned(serde_json::to_string(argv).unwrap()),
        (None, None) => Cow::Borrowed(""),
    }
}

fn default_agent() -> AgentNode {
    AgentNode { agent: None, prompt: "Complete this task and report the outcome.".into(), harness: None, model: None, access: None, isolation: None }
}

fn new_node(graph: &Graph, kind: Kind) -> Node {
    let id = (1..).map(|n| format!("node-{n}")).find(|id| !graph.nodes.iter().any(|node| &node.id == id)).unwrap();
    let (kind, outcomes) = match kind {
        Kind::Agent => (NodeKind::Agent(default_agent()), vec!["done".into()]),
        Kind::Program => (NodeKind::Program(ProgramNode { argv: None, shell: Some(String::new()), exit: BTreeMap::new(), timeout_ms: None }),
            vec!["pass".into(), "fail".into()]),
    };
    Node { id, kind, outcomes, for_each: None, after: Vec::new(), channel: None }
}

fn rename(graph: &mut Graph, index: usize, id: &str) {
    let old = std::mem::replace(&mut graph.nodes[index].id, id.to_owned());
    for edge in &mut graph.edges {
        if edge.from == old { edge.from.clone_from(&graph.nodes[index].id); }
        if edge.to == old { edge.to.clone_from(&graph.nodes[index].id); }
    }
    for node in &mut graph.nodes {
        for dep in &mut node.after { if *dep == old { *dep = id.to_owned(); } }
        if node.for_each.as_deref().and_then(|v| v.strip_suffix(".items")) == Some(&old) { node.for_each = Some(format!("{id}.items")); }
    }
}
