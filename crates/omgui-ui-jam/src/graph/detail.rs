use std::collections::BTreeMap;

use iced::widget::{Column, Space, column, container, row, rule};
use iced::{Alignment, Element, Fill};
use omgui_jam::board::Board;
use omgui_jam::graph::{Graph, Node, NodeKind, ProgramNode};
use omgui_jam::run::{NodeRun, NodeState, Run};
use omgui_ui_kit::style::{self, ButtonKind as B, Surface, Tone};
use omgui_ui_kit::text::{format_clock, format_duration};
use omgui_ui_kit::theme::{ColorRole as C, SpaceRole as S, TextRole as T, sp};
use omgui_ui_kit::widgets as w;

use super::Msg;
use crate::{editor::{self, Edit}, runs::{self, RunUi, alert_card, banner, caption, outcome_tone, state, state_label, time}};

pub(crate) fn review<'a>(run: &'a Run, node: &'a NodeRun, narrow: bool) -> Element<'a, Msg> {
    let review = w::text_button("Review", B::Secondary, Some(Msg::Select(node.path.clone())));
    let title = row![w::label(&node.path, T::Mono, if narrow { Tone::Warn } else { Tone::Normal }),
        w::label(if narrow { "needs approval" } else { "approval needed" }, T::Caption, Tone::Warn)].spacing(sp(S::Xs));
    if narrow { return banner(row![title, Space::new().width(Fill), review].align_y(Alignment::Center), C::Warn); }
    let pending = node.pending.as_ref();
    let command = pending.map(|exec| exec.command.as_str());
    let legacy = command.is_none().then(|| run.held_exec(&node.path)).flatten();
    alert_card(column![title, command.map(|s| w::label(s, T::Mono, Tone::Muted)),
        legacy.map(|exec| w::label(editor::command(exec.argv.as_deref(), exec.shell.as_deref()), T::Mono, Tone::Muted)),
        pending.map(|exec| w::label(format!("in {}", exec.cwd), T::Caption, Tone::Muted)), review].spacing(sp(S::Xs)))
}

pub(crate) fn overview<'a>(run: &'a Run, ui: &'a RunUi) -> Element<'a, Msg> {
    let mut panel = column![].spacing(sp(S::M)).width(Fill);
    let mut asked = run.nodes.iter().filter(|node| node.state == NodeState::Asked).peekable();
    if asked.peek().is_some() {
        panel = panel.push(w::label("Needs you", T::Caption, Tone::Muted));
        for node in asked {
            let inspect = w::text_button("Inspect", B::Secondary, Some(Msg::Select(node.path.clone())));
            let name = row![w::label(&node.path, T::Mono, Tone::Normal), state_label(NodeState::Asked, "asked for outcome")].spacing(sp(S::S));
            let reminder = run.activity.iter().rev().find(|a| a.path.as_deref() == Some(&node.path) && a.text.contains("asked for an outcome"))
                .filter(|a| a.at > 0).map(|a| format!("Reminded at{} to report an outcome.", time(a.at)));
            panel = panel.push(w::card(column![name, reminder.map(|s| w::label(s, T::Caption, Tone::Muted)),
                row![inspect, session(node.session.as_deref(), "Open session", B::Secondary)].spacing(sp(S::S))]
                .spacing(sp(S::Xs))).width(Fill));
        }
    }
    panel = panel.push(w::label("Activity", T::Caption, Tone::Muted));
    let entries = column(run.activity.iter().rev().map(|entry| {
        let content = row![w::label(time(entry.at).trim_start().to_owned(), T::Caption, Tone::Muted), w::label(&entry.text, T::Caption, Tone::Normal)]
            .spacing(sp(S::S)).width(Fill).padding([sp(S::Xs), 0.0]);
        let line: Element<'_, Msg> = if let Some(path) = &entry.path {
            w::row_button(content, ui.path.as_deref() == Some(path), Msg::Select(path.clone()))
        } else { content.into() };
        column![line, divider()].into()
    }));
    panel.push(entries).into()
}

pub(crate) fn node<'a>(board: &'a Board, run: &'a Run, ui: &'a RunUi, cwd: Option<&'a str>, path: &'a str, graph: &'a Graph, node: &'a Node) -> Element<'a, Msg> {
    let (data, progress) = ui.progress(run, path);
    let state_ = runs::node_state(run, data);
    let kind = match &node.kind {
        NodeKind::Agent(agent) => agent.agent.as_ref().map_or_else(|| "agent".to_owned(), |label| format!("agent  {label}")),
        NodeKind::Program(_) => "program".to_owned(), NodeKind::Graph { .. } => "graph instance".to_owned(),
    };
    let name = progress.filter(|p| p.workers != 0).map_or_else(|| path.to_owned(), |p| format!("{path}[×{}]", p.workers));
    let visit = data.zip(runs::limit(graph, &node.id)).map(|(d, limit)| format!("visit {}/{limit}", d.visit));
    let title = row![w::label(name, T::Mono, Tone::Normal), w::label(kind, T::Caption, Tone::Muted), Space::new().width(Fill),
        editor::button("×", B::Ghost, Some(Edit::Close))].spacing(sp(S::S)).align_y(Alignment::Center);
    let sub = caption(run, node, data, progress);
    let meta = row![state_label(state_, if state_ == NodeState::Held { "approval needed" } else { state(state_) }),
        (state_ != NodeState::Held && !sub.is_empty()).then(|| w::label(sub, T::Caption, Tone::Muted)),
        visit.map(|visit| w::label(visit, T::Caption, Tone::Muted))].spacing(sp(S::S)).wrap();
    let mut panel = column![title, meta].spacing(sp(S::S)).width(Fill);

    if let Some(node_run) = data.filter(|data| runs::active(&run.status) && data.state == NodeState::Held) {
        if let NodeKind::Program(program) = &node.kind {
            return panel.push(approval(run, ui, node_run, node, program, cwd)).into();
        }
    }

    let channel = board.channels.iter().find(|ch| ch.origin.as_deref() == Some(path)).map(|ch| ch.name.as_str())
        .or(node.channel.as_deref()).filter(|name| board.channels.iter().any(|channel| &channel.name == name));
    let channel_link = channel.map(|name| w::text_button(name, B::Secondary, Some(Msg::Channel(name.to_owned()))));
    let scope = path.rsplit_once('/').map_or("", |(scope, _)| scope);
    let matching = run.nodes.iter().filter(|row| row.instance == scope && row.node == node.id &&
        (!path.contains('[') || path.rsplit('/').next().is_some_and(|last| !last.contains('[')) || data.is_some_and(|d| row.item == d.item)));
    if let NodeKind::Graph { graph: name, args } = &node.kind {
        let children = run.nodes.iter().filter(|child| child.instance == data.map_or(path, |row| row.path.as_str()));
        let total = children.clone().count();
        let done = children.clone().filter(|row| row.state == NodeState::Done).count();
        let expanded = ui.expanded.contains(path);
        panel = panel.push(row![w::text_button(if expanded { "Collapse instance" } else { "Expand instance" }, B::Secondary,
            Some(Msg::ToggleInstance(path.to_owned()))), channel_link].spacing(sp(S::S)).wrap());
        return panel.push(divider()).push(field("Graph", mono(name)))
            .push(field("Args", mono(args.iter().map(|(key, value)| format!("{key}={value}")).collect::<Vec<_>>().join(" "))))
            .push(field("Outcomes", mono(node.outcomes.join(", "))))
            .push(field("Progress", w::label(format!("{done} of {total} child nodes done"), T::Caption, Tone::Normal)))
            .push(field("Feeds", edge_list(graph, node, false)))
            .push(rows("Children", children, false)).into();
    }
    if matches!(&node.kind, NodeKind::Agent(_)) {
        let session_id = data.and_then(|row| row.session.as_deref());
        let member = session_id.and_then(|id| board.member(id)).or_else(|| board.members.iter().find(|m| m.run.as_deref() == Some(&run.id) && m.node.as_deref() == Some(path)));
        panel = panel.push(row![session(session_id, "Open session", B::Accent), member.map(|m| {
            w::text_button(format!("Posts by @{}", m.label), B::Secondary, Some(Msg::Posts(m.id.clone())))
        }), channel_link].spacing(sp(S::S)).wrap());
    }
    panel = panel.push(divider()).push(row![
        w::text_button("Status", B::Tab { active: !ui.definition }, Some(Msg::Definition(false))),
        w::text_button("Definition", B::Tab { active: ui.definition }, Some(Msg::Definition(true))),
    ]).push(divider());
    let summary = data.and_then(|row| row.summary.as_deref()).filter(|text| !text.is_empty());
    match &node.kind {
        NodeKind::Agent(agent) if ui.definition => {
            if let Some(name) = &agent.agent { panel = panel.push(field("Agent", mono(name))); }
            if let Some(model) = &agent.model { panel = panel.push(field("Model", mono(model))); }
            panel = panel.push(field("Outcomes", mono(node.outcomes.join(", "))));
            if let Some(source) = &node.for_each { panel = panel.push(field("For each", mono(source))); }
            if !node.after.is_empty() { panel = panel.push(field("After", mono(node.after.join(", ")))); }
            return panel.push(block("Prompt", &agent.prompt)).into();
        }
        NodeKind::Agent(agent) => {
            let outcome = data.and_then(|row| row.outcome.as_deref());
            let outcome = outcome.map_or_else(|| format!("Not reported; may report {}", node.outcomes.join(" or ")), str::to_owned);
            let summary = summary.map(std::borrow::Cow::Borrowed).or_else(|| matching.clone().rev().find_map(|row| {
                row.summary.as_deref().filter(|text| !text.is_empty()).map(|text| format!("{text} (visit {})", row.visit).into())
            }));
            panel = panel.push(field("Outcome", w::label(outcome.clone(), T::Caption, outcome_tone(&outcome))))
                .push(field("Summary", w::label(summary.unwrap_or("—".into()), T::Caption, Tone::Normal)))
                .push(field("From", edge_list(graph, node, true))).push(field("To", edge_list(graph, node, false)));
            if progress.is_some_and(|p| p.workers != 0) {
                let title = format!("Workers (for each {})", node.for_each.as_deref().unwrap_or_default());
                panel = panel.push(rows(title, matching.clone().filter(|row| row.visit == data.unwrap().visit), true));
            }
            if !agent.prompt.is_empty() { panel = panel.push(block("Prompt", &agent.prompt)); }
        }
        NodeKind::Program(program) => {
            let invocation = data.and_then(|d| d.invocation.as_ref());
            let command = if ui.definition { None } else { invocation }.map_or_else(
                || editor::command(program.argv.as_deref(), program.shell.as_deref()), |e| e.command.as_str().into());
            panel = panel.push(field("Command", mono(command)));
            if let Some(cwd) = invocation.map(|e| e.cwd.as_str()).or(cwd) { panel = panel.push(field("Directory", mono(cwd))); }
            panel = panel.push(field("Exit → outcome", exit_mapping(node, invocation.map_or(&program.exit, |exec| &exec.exit))));
            if ui.definition { return panel.push(field("Timeout", w::label(duration(program.timeout_ms.unwrap_or(600_000)), T::Caption, Tone::Normal))).into(); }
            if let Some(d) = data {
                if let Some(approval) = &d.approval {
                    panel = panel.push(field("Approval", w::label(format!("{}{}", approval.replace("by user", "by you"), d.approval_at.map(time).unwrap_or_default()), T::Caption, Tone::Normal)));
                }
            }
            panel = panel.push(field("From", edge_list(graph, node, true))).push(field("To", edge_list(graph, node, false)));
            if let Some(output) = data.and_then(|node| node.visits.last()).and_then(|visit| visit.output.as_deref()).filter(|s| !s.is_empty()) {
                panel = panel.push(output_view(ui, output));
            }
        }
        NodeKind::Graph { .. } => unreachable!(),
    }
    let mut history = column![].spacing(sp(S::Xs));
    let mut first = true;
    for visit in matching.rev().flat_map(|row| row.visits.iter().rev()) {
        if first { first = false; history = history.push(w::label("Visits", T::Caption, Tone::Muted)); }
        let outcome = visit.outcome.as_deref().unwrap_or("running");
        history = history.push(row![w::label(format!("Visit {}{}", visit.n, time(visit.started)), T::Caption, Tone::Muted),
            w::label(outcome, T::Caption, outcome_tone(outcome)),
            visit.ended.filter(|_| visit.started > 0).map(|end| w::label(format_duration(end - visit.started), T::Caption, Tone::Muted))].spacing(sp(S::S)));
    }
    panel.push(history).into()
}

fn approval<'a>(run: &'a Run, ui: &'a RunUi, data: &'a NodeRun, node: &'a Node, program: &'a ProgramNode, cwd: Option<&'a str>) -> Element<'a, Msg> {
    let pending = data.pending.as_ref();
    let legacy = pending.is_none().then(|| run.held_exec(&data.path)).flatten();
    let command = pending.map_or_else(|| legacy.map_or_else(|| editor::command(program.argv.as_deref(), program.shell.as_deref()),
        |exec| editor::command(exec.argv.as_deref(), exec.shell.as_deref())), |exec| exec.command.as_str().into());
    let cwd = pending.map(|exec| exec.cwd.as_str()).or(cwd);
    let env = pending.map(|exec| exec.env.as_slice()).or_else(|| legacy.map(|exec| exec.env.as_slice()));
    let time_limit = pending.map(|exec| exec.timeout_ms).or_else(|| legacy.map(|exec| exec.timeout_ms)).unwrap_or(600_000);
    let mapping = pending.map(|exec| &exec.exit).unwrap_or(&program.exit);
    let approve = Msg::Approve(run.id.clone(), data.path.clone(), true);
    let deny = Msg::Approve(run.id.clone(), data.path.clone(), false);
    let actions = row![w::text_button("Approve and run", B::Accent, Some(approve)),
        w::text_button("Deny", B::Secondary, Some(deny)), Space::new().width(Fill),
        w::text_button("Copy", B::Ghost, Some(Msg::Copy(command.to_string())))].align_y(Alignment::Center).spacing(sp(S::S));
    let mut contents = column![w::label("Run this command?", T::Label, Tone::Normal), block("Command", command)];
    if let Some(cwd) = cwd {
        contents = contents.push(column![w::label("Working directory", T::Caption, Tone::Muted), mono(cwd)].spacing(sp(S::Xs)));
    }
    if let Some(env) = env.filter(|env| !env.is_empty()) {
        let shown = if ui.full_environment { env.len() } else { 2.min(env.len()) };
        let values = env[..shown].iter().map(|(key, value)| format!("{key}={}", value.escape_debug()))
            .collect::<Vec<_>>().join(if ui.full_environment { "\n" } else { "  " });
        let more = (env.len() > 2).then(|| w::text_button(if ui.full_environment { "Show less".into() } else { format!("Show {} more", env.len() - shown) },
            B::Ghost, Some(Msg::Environment)));
        contents = contents.push(column![w::label("Environment added", T::Caption, Tone::Muted), mono(values), more].spacing(sp(S::Xs)));
    }
    contents = contents.push(field("Timeout", w::label(duration(time_limit), T::Caption, Tone::Normal)));
    if let Some(by) = &data.added_by {
        let mut label = if by == omgui_jam::USER { "you".to_owned() } else { format!("@{}", by.trim_start_matches('@')) };
        if let Some(clock) = data.added_at.and_then(format_clock) {
            if let Some((minute, _)) = clock.split_whitespace().next_back().and_then(|time| time.rsplit_once(':')) {
                label.push_str(" in a live edit at ");
                label.push_str(minute);
            }
        }
        contents = contents.push(field("Added by", w::label(label, T::Caption, Tone::Normal)));
    }
    alert_card(contents.push(field("On exit", exit_mapping(node, mapping)))
        .push(w::label("Approval covers this exact command and directory. If either changes, the node asks again.", T::Caption, Tone::Muted))
        .push(actions).push(w::label(format!("Deny fails {} with outcome denied; the run continues where it can.", data.path), T::Caption, Tone::Muted))
        .spacing(sp(S::S)))
}

pub(crate) fn exit_mapping<'a>(node: &'a Node, mapping: &'a BTreeMap<String, String>) -> Element<'a, Msg> {
    let mut pairs = row![].spacing(sp(S::Xs));
    if mapping.is_empty() {
        let first = node.outcomes.first().map_or("failed", String::as_str);
        let other = node.outcomes.get(1).map_or("failed", String::as_str);
        pairs = pairs.push(mono("0 →")).push(w::label(first, T::Mono, outcome_tone(first)))
            .push(mono("else →")).push(w::label(other, T::Mono, outcome_tone(other)));
    } else {
        for (exit, outcome) in mapping.iter().filter(|(exit, _)| exit.as_str() != "*").chain(mapping.get_key_value("*")) {
            pairs = pairs.push(mono(if exit == "*" { "else →".into() } else { format!("{exit} →") })).push(w::label(outcome, T::Mono, outcome_tone(outcome)));
        }
    }
    pairs.wrap().into()
}

fn edge_list<'a>(graph: &'a Graph, node: &'a Node, incoming: bool) -> Element<'a, Msg> {
    let lines = graph.edges.iter().filter(|e| if incoming { e.to == node.id } else { e.from == node.id })
        .map(|e| {
            let name = if incoming { &e.from } else { &e.to };
            match e.max_visits { Some(n) => format!("{name} on {} (loop, max {n})", e.on), None => format!("{name} on {}", e.on) }
        }).collect::<Vec<_>>().join(", ");
    w::label(if lines.is_empty() { "—".into() } else { lines }, T::Caption, Tone::Normal).into()
}

fn rows<'a>(title: impl iced::widget::text::IntoFragment<'a>, nodes: impl Iterator<Item = &'a NodeRun>, item: bool) -> Column<'a, Msg> {
    let mut panel = column![w::label(title, T::Caption, Tone::Muted)].spacing(sp(S::Xs));
    for data in nodes {
        let desc = if item { data.item.as_deref() } else { data.outcome.as_deref() };
        let line = row![mono(&data.path), desc.map(|desc| w::label(desc, T::Caption, Tone::Muted)), Space::new().width(Fill), state_label(data.state, state(data.state))]
            .spacing(sp(S::S)).align_y(Alignment::Center);
        panel = panel.push(row![w::row_button(line, false, Msg::Select(data.path.clone())), session(data.session.as_deref(), "session ›", B::Ghost)]).push(divider());
    }
    panel
}

fn output_view<'a>(ui: &'a RunUi, output: &'a str) -> Element<'a, Msg> {
    let tail = output.trim_end_matches('\n').rmatch_indices('\n').nth(7).map(|(index, _)| &output[index + 1..]);
    column![row![w::label("Output", T::Caption, Tone::Muted).width(Fill),
        w::text_button("Copy", B::Ghost, Some(Msg::Copy(output.to_owned()))),
        tail.map(|_| w::text_button(if ui.full_output { "Show tail" } else { "Show all" }, B::Ghost, Some(Msg::Output)))],
        code(if ui.full_output { output } else { tail.unwrap_or(output) })].spacing(sp(S::Xs)).into()
}

fn duration(ms: u64) -> String { if ms >= 60_000 && ms % 60_000 == 0 { format!("{} min", ms / 60_000) } else { format_duration(ms.min(i64::MAX as u64) as i64) } }
fn divider<'a>() -> iced::widget::Rule<'a> { rule::horizontal(1).style(style::rule) }
fn mono<'a>(value: impl iced::widget::text::IntoFragment<'a>) -> iced::widget::Text<'a> { w::label(value, T::Mono, Tone::Normal) }
fn session<'a>(id: Option<&str>, label: &'a str, kind: B) -> Option<Element<'a, Msg>> {
    id.map(|id| w::text_button(label, kind, Some(Msg::Session(id.to_owned()))).into())
}
fn field<'a>(label: &'static str, value: impl Into<Element<'a, Msg>>) -> Element<'a, Msg> {
    row![container(w::label(label, T::Caption, Tone::Muted)).width(sp(S::Xl) * 4.0), container(value).width(Fill)].spacing(sp(S::Xs)).into()
}
fn code<'a>(value: impl iced::widget::text::IntoFragment<'a>) -> Element<'a, Msg> {
    container(mono(value)).width(Fill).padding(sp(S::S)).style(style::container(Surface::Side)).into()
}
fn block<'a>(label: &'static str, value: impl iced::widget::text::IntoFragment<'a>) -> Element<'a, Msg> {
    column![w::label(label, T::Caption, Tone::Muted), code(value)].spacing(sp(S::Xs)).into()
}
