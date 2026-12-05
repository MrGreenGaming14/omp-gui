use std::collections::{HashMap, HashSet};

use iced::widget::{Space, column, container, row, rule, scrollable};
use iced::{Alignment, Border, Element, Fill, FillPortion, Padding, Vector};
use omgui_jam::board::{Board, RunEntry};
use omgui_jam::graph::{Graph, LoadError, Node, NodeKind, layout};
use omgui_jam::run::{NodeRun, NodeState, Run, RunStatus};
use omgui_ui_core::app::App;
use omgui_ui_kit::style::{self, ButtonKind as B, Surface, Tone};
use omgui_ui_kit::text::format_clock;
use omgui_ui_kit::theme::{AlphaRole, ColorRole as C, RadiusRole, SpaceRole as S, TextRole as T, for_theme, sp};
use omgui_ui_kit::widgets as w;
use omgui_ui_session::sessions::StateAccess as _;

use super::{canvas::{self, Positions}, editor::{self, Edit, Editor, Kind}, graph::{Mode, Msg, Zoom, detail, message}};

const NARROW: f32 = 600.0;
pub(crate) const MIN_SCALE: f32 = 0.05;
pub(crate) const MAX_SCALE: f32 = 3.0;

#[derive(Default)]
pub(crate) struct RunUi {
    pub editor: Editor,
    pub pan: Vector,
    pub scale: Option<f32>,
    pub positions: Positions,
    pub draft_positions: Positions,
    pub errors: Vec<LoadError>,
    pub apply_error: Option<String>,
    pub layout_error: Option<String>,
    pub focus: Option<String>,
    pub path: Option<String>,
    pub expanded: HashSet<String>,
    pub mode: Option<Mode>,
    pub definition: bool,
    pub full_output: bool,
    pub full_environment: bool,
    progress: HashMap<String, Progress>,
    pub automatic: Positions,
    saved_automatic: Positions,
    pub children: HashMap<String, Positions>,
}

pub(crate) struct Progress {
    pub visit: u32,
    pub row: usize,
    pub workers: usize,
    pub done: usize,
}

impl RunUi {
    pub fn refresh(&mut self, entry: &RunEntry, old: Option<&RunEntry>, run: &Run, previous: Option<&Run>) {
        if old.is_none_or(|old| old.layout != entry.layout) {
            self.positions = entry.layout.as_deref().and_then(|json| serde_json::from_str(json).ok()).unwrap_or_default();
        }
        if previous.is_some_and(|old| old.loaded.top() != run.loaded.top()) { self.editor.graph_changed(); }
        if !active(&run.status) && self.editor.editing() { self.discard(run); }
        if previous.is_none_or(|old| old.loaded.top() != run.loaded.top()) {
            self.saved_automatic = layout(run.loaded.top());
            self.arrange(run);
        }
        if previous.is_some_and(|old| old.nodes == run.nodes) { return; }
        self.progress.clear();
        for (row, node) in run.nodes.iter().enumerate() {
            let key = qualify(&node.instance, &node.node);
            let progress = self.progress.entry(key).or_insert(Progress { visit: node.visit, row, workers: 0, done: 0 });
            if node.visit > progress.visit { *progress = Progress { visit: node.visit, row, workers: 0, done: 0 }; }
            if node.visit != progress.visit { continue; }
            progress.workers += usize::from(node.item.is_some());
            progress.done += usize::from(matches!(node.state, NodeState::Done | NodeState::Failed | NodeState::Cancelled));
            if priority(node.state) >= priority(run.nodes[progress.row].state) { progress.row = row; }
        }
    }

    pub fn arrange(&mut self, run: &Run) {
        if self.editor.editing() { self.automatic = layout(self.editor.graph(run.loaded.top())); }
        else { self.automatic.clear(); }
        self.children.retain(|path, _| self.expanded.contains(path));
        for path in &self.expanded {
            if let Some(graph) = instance_graph(run, path) {
                self.children.entry(path.clone()).or_insert_with(|| layout(graph));
            }
        }
    }

    pub fn position(&self, id: &str) -> (f32, f32) {
        self.draft_positions.get(id).or_else(|| self.positions.get(id)).or_else(|| self.automatic.get(id))
            .or_else(|| self.saved_automatic.get(id)).copied().unwrap_or_default()
    }

    pub fn progress<'a>(&self, run: &'a Run, path: &str) -> (Option<&'a NodeRun>, Option<&Progress>) {
        let progress = self.progress.get(path);
        let row = progress.map(|p| &run.nodes[p.row]).or_else(|| run.nodes.iter().find(|row| row.path == path));
        (row, progress)
    }

    pub fn select(&mut self, run: &Run, path: String) {
        let saved = run.loaded.top();
        self.editor.edit(saved, Edit::Select(path.clone()));
        if self.editor.edge().is_some() && self.editor.selected().is_none() && self.editor.editing() {
            self.arrange(run);
            self.path = None;
        } else {
            self.focus = Some(path.clone());
            self.path = Some(path);
        }
        self.definition = false;
        self.full_output = false;
        self.full_environment = false;
    }

    pub fn close(&mut self, run: &Run) {
        self.focus = None;
        self.path = None;
        self.editor.edit(run.loaded.top(), Edit::Close);
    }

    pub fn discard(&mut self, run: &Run) {
        self.path = None;
        self.editor.edit(run.loaded.top(), Edit::Discard);
        self.draft_positions.clear();
        self.apply_error = None;
        self.errors.clear();
        self.arrange(run);
    }

    pub fn zoom(&mut self, zoom: Zoom) {
        match zoom {
            Zoom::Fit => { self.scale = None; self.pan = Vector::ZERO; }
            Zoom::Actual => { self.scale = Some(1.0); self.pan = Vector::ZERO; }
            Zoom::Scale(scale) => self.scale = Some(scale.clamp(MIN_SCALE, MAX_SCALE)),
            Zoom::At(scale, pan) => { self.scale = Some(scale.clamp(MIN_SCALE, MAX_SCALE)); self.pan = pan; }
        }
    }

    pub fn cycle(&mut self, saved: &Graph, direction: i8) {
        let graph = self.editor.graph(saved);
        let Some(last) = graph.nodes.len().checked_sub(1) else { return };
        let at = self.focus.as_ref().and_then(|id| graph.nodes.iter().position(|node| &node.id == id));
        let index = if direction > 0 { at.filter(|&i| i != last).map_or(0, |i| i + 1) }
            else { at.and_then(|i| i.checked_sub(1)).unwrap_or(last) };
        self.focus = Some(graph.nodes[index].id.clone());
    }

    pub fn follow(&mut self, saved: &Graph, forward: bool) {
        let graph = self.editor.graph(saved);
        let Some(focus) = &self.focus else { self.cycle(saved, 1); return };
        let next = graph.edges.iter().find_map(|edge| {
            if forward && &edge.from == focus { Some(&edge.to) }
            else if !forward && &edge.to == focus { Some(&edge.from) }
            else { None }
        }).or_else(|| {
            if forward { graph.nodes.iter().find(|node| node.after.contains(focus)).map(|node| &node.id) }
            else { graph.nodes.iter().find(|node| &node.id == focus)?.after.first() }
        });
        if let Some(next) = next { self.focus = Some(next.clone()); }
    }
}

fn priority(state: NodeState) -> u8 {
    match state {
        NodeState::Waiting => 0, NodeState::Done => 1, NodeState::Cancelled => 2, NodeState::Failed => 3,
        NodeState::Running => 4, NodeState::Asked => 5, NodeState::Held => 6,
    }
}

pub(crate) fn active(status: &RunStatus) -> bool { matches!(status, RunStatus::Running | RunStatus::Paused) }

pub(crate) fn state(state: NodeState) -> &'static str {
    match state {
        NodeState::Waiting => "waiting", NodeState::Running => "running", NodeState::Asked => "asked",
        NodeState::Held => "held", NodeState::Done => "done", NodeState::Failed => "failed", NodeState::Cancelled => "cancelled",
    }
}

pub(crate) fn state_role(state: NodeState) -> C {
    match state {
        NodeState::Waiting => C::Text3, NodeState::Running => C::Accent, NodeState::Asked => C::Term4,
        NodeState::Held => C::Warn, NodeState::Done => C::Ok, NodeState::Failed => C::Danger, NodeState::Cancelled => C::Text2,
    }
}

pub(crate) fn state_label(state_: NodeState, label: &'static str) -> iced::widget::Text<'static> {
    w::label(label, T::Caption, Tone::Normal).style(move |theme| iced::widget::text::Style { color: Some(for_theme(theme).color(state_role(state_))) })
}

pub(crate) fn outcome_tone(outcome: &str) -> Tone {
    match outcome {
        "pass" | "passed" | "approved" | "ok" | "success" => Tone::Ok,
        "fail" | "failed" | "denied" | "blocked" => Tone::Danger,
        _ => Tone::Muted,
    }
}

pub(crate) fn qualify(scope: &str, id: &str) -> String {
    if scope.is_empty() { id.to_owned() } else { format!("{scope}/{id}") }
}

fn base_id(path: &str) -> &str { path.split(['[', '@']).next().unwrap_or(path) }

pub(crate) fn instance_graph<'a>(run: &'a Run, path: &str) -> Option<&'a Graph> {
    let mut graph = run.loaded.top();
    for instance in path.split('/') {
        let node = graph.nodes.iter().find(|node| node.id == base_id(instance))?;
        let NodeKind::Graph { graph: name, .. } = &node.kind else { return None };
        graph = run.loaded.graphs.get(name)?;
    }
    Some(graph)
}

pub(crate) fn definition<'a>(run: &'a Run, top: &'a Graph, path: &str) -> Option<(&'a Graph, &'a Node)> {
    let (graph, name) = if let Some((scope, name)) = path.rsplit_once('/') { (instance_graph(run, scope)?, name) } else { (top, path) };
    Some((graph, graph.nodes.iter().find(|node| node.id == base_id(name))?))
}

pub(crate) fn limit(graph: &Graph, node: &str) -> Option<u32> {
    graph.edges.iter().filter(|edge| edge.from == node || edge.to == node).filter_map(|edge| edge.max_visits).max()
}

pub(crate) fn node_state(run: &Run, data: Option<&NodeRun>) -> NodeState {
    data.map_or_else(|| if matches!(run.status, RunStatus::Cancelled | RunStatus::Failed) { NodeState::Cancelled }
        else { NodeState::Waiting }, |row| row.state)
}

pub(crate) fn caption<'a>(run: &Run, node: &'a Node, data: Option<&'a NodeRun>, progress: Option<&Progress>) -> std::borrow::Cow<'a, str> {
    use std::borrow::Cow;
    if let Some(p) = progress.filter(|p| p.workers != 0) { return Cow::Owned(format!("{}/{} done", p.done, p.workers)); }
    if let Some(data) = data {
        if data.state == NodeState::Held { return Cow::Borrowed("approval needed"); }
        if data.state == NodeState::Asked { return Cow::Borrowed("asked for outcome"); }
        if data.state == NodeState::Running && matches!(&node.kind, NodeKind::Graph { .. }) {
            let mut done = 0;
            let mut total = 0;
            for child in run.nodes.iter().filter(|child| child.instance == data.path) {
                total += 1;
                done += usize::from(child.state == NodeState::Done);
            }
            return Cow::Owned(format!("graph  {done}/{total} done"));
        }
        if let Some(outcome) = &data.outcome {
            let exit = data.visits.last().and_then(|visit| visit.exit);
            if let Some(exit) = exit { return Cow::Owned(format!("{outcome}  exit {exit}")); }
            if !data.items.is_empty() { return Cow::Owned(format!("{outcome}  {} items", data.items.len())); }
            if let Some(summary) = data.summary.as_deref().filter(|s| !s.is_empty()) {
                return Cow::Owned(format!("{outcome}  {summary}"));
            }
            return Cow::Borrowed(outcome);
        }
    }
    if node_state(run, data) == NodeState::Cancelled { return Cow::Borrowed("cancelled"); }
    if !node.after.is_empty() { return Cow::Owned(format!("after {}", node.after.join(", "))); }
    match &node.kind {
        NodeKind::Program(program) => editor::command(program.argv.as_deref(), program.shell.as_deref()),
        NodeKind::Graph { graph, .. } => Cow::Borrowed(graph),
        _ => Cow::Borrowed(""),
    }
}

pub(crate) fn view<'a>(app: &'a App, board: &'a Board, run: &'a Run, ui: &'a RunUi, width: f32) -> Element<'a, Msg> {
    let narrow = width < NARROW;
    let mode = ui.mode.unwrap_or(if narrow { Mode::Outline } else { Mode::Canvas });
    let saved = run.loaded.top();
    let graph = ui.editor.graph(saved);
    let editing = ui.editor.editing() && active(&run.status);
    let cwd = app.sessions().get(&board.root).and_then(|session| session.cwd_attr());
    let selected = ui.path.as_deref().and_then(|path| definition(run, graph, path).map(|(graph, node)| (path, graph, node)));
    let form = if editing { ui.editor.pane(graph, saved) } else { None };
    let detail = form.or_else(|| selected.map(|(graph_path, graph, node)| detail::node(board, run, ui, cwd, graph_path, graph, node)));
    let selected_held = ui.path.as_deref().and_then(|path| ui.progress(run, path).0).map(|node| node.path.as_str());
    let held = run.nodes.iter().filter(|node| active(&run.status) && node.state == NodeState::Held && Some(node.path.as_str()) != selected_held);
    let surface = match mode {
        Mode::Canvas => canvas::view(run, ui),
        Mode::Outline => scrollable(outline(run, graph, ui)).style(style::scrollbar).height(Fill).into(),
    };
    let tools = tools(run, ui, mode, editing);
    let body: Element<'_, Msg> = if narrow {
        if let Some(detail) = detail {
            let back = editor::button(if mode == Mode::Outline { "‹ Outline" } else { "‹ Canvas" }, B::Ghost, Some(Edit::Close));
            column![container(back).padding(sp(S::Xs)), rule::horizontal(1).style(style::rule), w::scroll(detail)].height(Fill).into()
        } else {
            let mut banners = column![];
            for node in held { banners = banners.push(detail::review(run, node, true)); }
            column![banners, tools, rule::horizontal(1).style(style::rule), surface].height(Fill).into()
        }
    } else {
        let mut side = column![].spacing(sp(S::M)).width(Fill);
        if !editing {
            for node in held { side = side.push(detail::review(run, node, false)); }
        }
        side = if let Some(detail) = detail { side.push(detail) } else { side.push(detail::overview(run, ui)) };
        let pane = column![tools, rule::horizontal(1).style(style::rule), w::scroll(side)].height(Fill);
        row![container(surface).width(FillPortion(17)), rule::vertical(1).style(style::rule), container(pane).width(FillPortion(8))].height(Fill).into()
    };
    let layout_error = ui.layout_error.as_deref().map(|error| banner(w::label(error, T::Caption, Tone::Danger), C::Danger));
    container(column![run_banner(run), editing.then(|| draft_banner(board, run, ui, cwd)), layout_error, body].width(Fill).height(Fill))
        .style(style::container(Surface::Ground)).into()
}

fn tools<'a>(run: &'a Run, ui: &'a RunUi, mode: Mode, editing: bool) -> Element<'a, Msg> {
    let combo = row![
        w::text_button("Canvas", B::Tab { active: mode == Mode::Canvas }, Some(Msg::Mode(Mode::Canvas))),
        w::text_button("Outline", B::Tab { active: mode == Mode::Outline }, Some(Msg::Mode(Mode::Outline))),
    ];
    let actions: Element<'_, Msg> = if editing {
        let has_node = ui.editor.selected().is_some();
        row![editor::button("+ Agent", B::Ghost, Some(Edit::Add(Kind::Agent))),
            editor::button("+ Program", B::Ghost, Some(Edit::Add(Kind::Program))),
            editor::button("Connect", B::Ghost, has_node.then_some(Edit::Connect)),
            editor::button("Delete", B::Ghost, (has_node || ui.editor.edge().is_some()).then_some(Edit::Delete))].wrap().into()
    } else if active(&run.status) { editor::button("Edit graph", B::Secondary, Some(Edit::Begin)) } else { Space::new().into() };
    let buttons: Element<'_, Msg> = if editing { column![actions, combo].spacing(sp(S::Xs)).into() }
        else { row![actions, Space::new().width(Fill), combo].align_y(Alignment::Center).into() };
    container(buttons).width(Fill).padding([sp(S::S), sp(S::M)]).into()
}

fn run_banner(run: &Run) -> Option<Element<'_, Msg>> {
    let (text, role, show) = match &run.status {
        RunStatus::Running => return None,
        RunStatus::Paused => {
            let label = run.paused.as_ref().map(|(at, by)| format!("Paused{} by {}", time(*at), user(by))).unwrap_or_else(|| "Paused".into());
            (label, C::Warn, None)
        }
        RunStatus::Finished { outcome } => {
            let when = run.ended.map_or_else(String::new, |at| { let time = time(at); if time.is_empty() { time } else { format!(" at{time}") } });
            let what = outcome.as_ref().map_or_else(String::new, |outcome| format!(" with outcome {outcome}"));
            (format!("Finished{when}{what}"), C::Ok, None)
        }
        RunStatus::Cancelled => {
            let who = run.cancelled_by.as_ref().map_or_else(String::new, |by| format!(" by {}", user(by)));
            let when = run.ended.map_or_else(String::new, |at| { let time = time(at); if time.is_empty() { time } else { format!(" at{time}") } });
            (format!("Cancelled{who}{when}"), C::Raised, None)
        }
        RunStatus::Failed => {
            let path = run.activity.iter().rev().find(|entry| entry.text.contains("hit max visits")).and_then(|entry| entry.path.as_deref())
                .or_else(|| run.nodes.iter().rfind(|node| node.state == NodeState::Failed).map(|node| node.path.as_str()));
            (run.failure.as_deref().unwrap_or("Run failed").to_owned(), C::Danger, path)
        }
    };
    Some(banner(row![w::label(text, T::Caption, Tone::Normal).width(Fill), show.map(show_button)].align_y(Alignment::Center), role))
}

fn draft_banner<'a>(board: &'a Board, run: &'a Run, ui: &'a RunUi, cwd: Option<&'a str>) -> Element<'a, Msg> {
    let saved = run.loaded.top();
    let graph = ui.editor.graph(saved);
    let mut problems = Vec::new();
    let mut count = 0;
    let mut problem = |text: String, show: Option<Msg>| {
        count += 1;
        problems.push(row![
            w::label(text, T::Caption, Tone::Normal).width(Fill), show.map(|msg| w::text_button("Show", B::Ghost, Some(msg))),
        ].align_y(Alignment::Center).into());
    };
    for (index, edge) in graph.edges.iter().enumerate().filter(|(_, e)| e.on.is_empty()) {
        problem(format!("edge {} → {}: pick an outcome", edge.from, edge.to), Some(message(Edit::EditEdge(index))));
    }
    for (node, error) in ui.editor.program_error(graph) { problem(format!("{node}: {error}"), Some(Msg::Select(node.to_owned()))); }
    for error in &ui.errors {
        let show = error.edge.as_ref().and_then(|(from, on, to)| graph.edges.iter().position(|e| &e.from == from && &e.on == on && &e.to == to))
            .map(|i| message(Edit::EditEdge(i))).or_else(|| error.node.clone().map(Msg::Select));
        problem(error.message.clone(), show);
    }
    if ui.editor.conflict { problem("The lead changed this graph. Discard your draft to see the saved graph.".into(), None); }
    if let Some(error) = &ui.apply_error { problem(error.clone(), None); }
    let changes = ui.editor.changes(saved);
    let change_count = format!("{changes} unsaved {}", if changes == 1 { "change" } else { "changes" });
    let toolbar = row![w::label("Editing a draft", T::Label, Tone::Normal), w::label(change_count, T::Caption, Tone::Muted).width(Fill),
        editor::button("Discard", B::Ghost, Some(Edit::Discard)),
        editor::button("Apply  Ctrl+S", B::Primary, (graph != saved && count == 0).then_some(Edit::Apply))]
        .spacing(sp(S::S)).align_y(Alignment::Center);
    let errors = (count != 0).then(|| banner(column![w::label(format!("{count} {} block Apply", if count == 1 { "problem" } else { "problems" }), T::Label, Tone::Normal), column(problems)], C::Danger));
    let mut banners = column![banner(toolbar, C::Accent), errors];
    let mut commands = HashSet::new();
    for program in omgui_jam::graph::changed_literal_programs(Some(saved), graph) {
        let (argv, shell) = (program.argv.as_deref(), program.shell.as_deref());
        if !commands.insert((argv, shell)) || cwd.is_some_and(|cwd| board.approved.contains(&omgui_jam::run::approval_key_for(argv, shell, cwd, &[]))) {
            continue;
        }
        let command = editor::command(argv, shell);
        let line = match cwd { Some(cwd) => format!("Applying approves {command} in {cwd}."), None => format!("Applying approves {command}.") };
        banners = banners.push(banner(w::label(line, T::Caption, Tone::Warn), C::Warn));
    }
    if let Some(from) = &ui.editor.connect {
        banners = banners.push(banner(w::label(format!("Connecting from {from}. Select a target node."), T::Caption, Tone::Accent), C::Accent));
    }
    banners.into()
}

pub(crate) fn banner<'a>(inside: impl Into<Element<'a, Msg>>, role: C) -> Element<'a, Msg> {
    column![container(inside).width(Fill).padding([sp(S::Xs), sp(S::M)]).style(move |theme| {
        let t = for_theme(theme);
        let color = if role == C::Raised { t.color(C::Raised) } else { t.color(role).scale_alpha(t.alpha(AlphaRole::Tint) / 3.0) };
        container::Style::default().background(color)
    }), rule::horizontal(1).style(move |theme| {
        let t = for_theme(theme);
        rule::Style { color: t.color(role).scale_alpha(t.alpha(AlphaRole::Tint)), ..style::rule(theme) }
    })].into()
}

pub(crate) fn alert_card<'a>(inside: impl Into<Element<'a, Msg>>) -> Element<'a, Msg> {
    container(inside).width(Fill).padding(sp(S::M)).style(|theme| {
        let t = for_theme(theme);
        let bg = t.color(C::Warn).scale_alpha(t.alpha(AlphaRole::Tint) / 3.0);
        container::Style::default().background(bg).border(Border { color: t.color(C::Warn).scale_alpha(t.alpha(AlphaRole::Tint)),
            width: 1.0, radius: t.radius(RadiusRole::Card).into() })
    }).into()
}

pub(crate) fn show_button(path: &str) -> Element<'_, Msg> {
    w::text_button(format!("Show {}", base_id(path.rsplit('/').next().unwrap_or(path))), B::Ghost, Some(Msg::Select(path.to_owned()))).into()
}

pub(crate) fn time(at: i64) -> String {
    let Some(mut time) = format_clock(at) else { return String::new() };
    if let Some((minute, _)) = time.rsplit_once(':') { time.truncate(minute.len()); }
    time.insert(0, ' ');
    time
}
pub(crate) fn user(by: &str) -> &str { if by == omgui_jam::USER { "you" } else { by } }

fn outline<'a>(run: &'a Run, graph: &'a Graph, ui: &'a RunUi) -> Element<'a, Msg> {
    let mut list = Vec::new();
    outline_scope(&mut list, run, ui, graph, "", 0);
    column(list).width(Fill).into()
}

fn outline_scope<'a>(list: &mut Vec<Element<'a, Msg>>, run: &'a Run, ui: &'a RunUi, graph: &'a Graph, scope: &str, depth: usize) {
    let mut seen = HashSet::new();
    let rows = run.nodes.iter().filter(|row| row.instance == scope);
    let order = rows.clone().map(|row| row.node.as_str()).chain(graph.nodes.iter().map(|node| node.id.as_str()));
    for id in order.filter(|&id| seen.insert(id)) {
        let Some(node) = graph.nodes.iter().find(|node| node.id == id) else { continue };
        let path = qualify(scope, id);
        let (data, progress) = ui.progress(run, &path);
        let name = if let Some(p) = progress.filter(|p| p.workers != 0) { format!("▾ {id}[×{}]", p.workers) }
            else if ui.expanded.contains(&path) { format!("▾ {id}") }
            else if matches!(&node.kind, NodeKind::Graph { .. }) { format!("▸ {id}") }
            else { id.to_owned() };
        push_outline(list, depth, name, &path, node_state(run, data), caption(run, node, data, progress).into_owned(), ui);
        if node.for_each.is_some() {
            for worker in rows.clone().filter(|row| row.node == id && row.item.is_some()) {
                push_outline(list, depth + 1, worker.path.clone(), &worker.path, worker.state, worker.item.clone().unwrap_or_default(), ui);
            }
        }
        if let NodeKind::Graph { graph: name, .. } = &node.kind {
            let expanded = ui.expanded.contains(&path);
            let toggle = w::text_button(if expanded { "Collapse instance" } else { "Expand instance" }, B::Ghost, Some(Msg::ToggleInstance(path.clone())));
            list.push(container(toggle).padding(Padding::ZERO.left(sp(S::M) * (depth + 1) as f32)).into());
            if expanded {
                let scope = data.map_or(path.as_str(), |row| row.path.as_str());
                outline_scope(list, run, ui, run.loaded.graph(name), scope, depth + 1);
            }
        }
    }
}

fn push_outline<'a>(list: &mut Vec<Element<'a, Msg>>, depth: usize, name: String, path: &str, state_: NodeState, caption: String, ui: &RunUi) {
    let label = if state_ == NodeState::Held { "approval needed" } else { state(state_) };
    let line = row![w::label(name, T::Mono, Tone::Normal).width(Fill), state_label(state_, label),
        (!matches!(state_, NodeState::Held | NodeState::Asked) && !caption.is_empty()).then(|| w::label(caption, T::Caption, Tone::Muted))]
        .spacing(sp(S::Xs)).align_y(Alignment::Center).padding(Padding::ZERO.left(sp(S::Xs) + sp(S::M) * depth as f32).right(sp(S::Xs)));
    list.push(w::row_button(line, ui.path.as_deref() == Some(path), Msg::Select(path.to_owned())));
    list.push(rule::horizontal(1).style(style::rule).into());
}
