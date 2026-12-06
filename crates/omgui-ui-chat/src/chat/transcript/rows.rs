use super::prose::{self, Look, Streamed};
use super::selection::selectable;
use super::{Item, ItemKind, LINE, Message, PADDING, ROW};
use iced::alignment::Vertical;
use iced::widget::{Space, button, column, container, row, rule, span, text};
use iced::{Element, Fill, Font, Padding};
use omgui_core::{CallStatus, Dom, ElementKind, JobKind, JobStatus, MessageKind, MessageStatus, Node, NodeId, TodoState, attr};
use omgui_ui_kit::icons::{self, Icon};
use omgui_ui_kit::style::{self as kit, ButtonKind, Surface, Tone};
use omgui_ui_kit::text::{format_bytes, format_clock, format_duration};
use omgui_ui_kit::theme::{LineRole, SpaceRole as Sp, TextRole as T, line, pad_x, sp, text_size as ts, tokens};
use omgui_ui_kit::widgets::{code, label, plain};
use std::collections::{HashMap, HashSet};

const MAX_LINES: usize = 40;
const MAX_BYTES: usize = 6_000;
pub(super) const CHARS_PER_LINE: usize = 90;

pub struct RowCtx<'a> {
    pub dom: &'a Dom,
    pub node: &'a Node,
    pub expanded: bool,
    pub streamed: Option<&'a Streamed>,
    pub look: Look,
    pub rewind: bool,
    /// Whether a custom line length is configured (replaces the fixed user cap).
    pub wide: bool,
    /// Characters assumed per wrapped line for height estimates.
    pub chars_per_line: usize,
    pub(super) activity: Option<&'a super::ActivityView>,
    pub expanded_entries: &'a HashSet<NodeId>,
    /// The session's folder; file references inside it become links.
    pub root: Option<&'a std::path::Path>,
}

pub fn view<'a>(item: &'a Item, cx: &RowCtx<'a>, apps: &[NodeId]) -> Element<'a, Message> {
    let node = cx.node;
    match item.kind {
        ItemKind::User => user(cx),
        ItemKind::Assistant => assistant(cx),
        ItemKind::System => {
            let tone = if node.str_attr(attr::STATUS).and_then(MessageStatus::parse) == Some(MessageStatus::Error) {
                Tone::Danger
            } else if node.str_attr(attr::KIND).and_then(MessageKind::parse) == Some(MessageKind::Warning) {
                Tone::Normal
            } else {
                Tone::Muted
            };
            label(node.text.as_str(), T::Label, tone).into()
        }
        ItemKind::Compaction => {
            let label = match node.str_attr(attr::STATUS).and_then(JobStatus::parse) {
                Some(JobStatus::Running) => match node.str_attr(attr::REASON) {
                    Some(r) => format!("Compacting ({r})…"),
                    None => "Compacting…".into(),
                },
                Some(JobStatus::Cancelled) => "Compaction cancelled".into(),
                Some(JobStatus::Error) => "Compaction failed".into(),
                _ if node.str_attr(attr::REASON) == Some("skipped") => "Compaction skipped".into(),
                _ => match node.attr(attr::COVERS).and_then(|v| v.as_list()).map_or(0, <[_]>::len) {
                    0 if node.text == "Context cleared" => node.text.clone(),
                    0 => "Conversation compacted".into(),
                    1 => "Compacted 1 turn".into(),
                    n => format!("Compacted {n} turns"),
                },
            };
            note(node, label, false, Message::Toggle(node.id), cx.expanded, None)
        }
        ItemKind::Activity => activity(item, cx, apps),
        ItemKind::Todo => {
            let (mark, done) = match node.str_attr(attr::STATE).and_then(TodoState::parse).unwrap_or(TodoState::Pending) {
                TodoState::Pending => ("☐", false),
                TodoState::InProgress => ("◐", false),
                TodoState::Done => ("☑", true),
                TodoState::Cancelled => ("☒", true),
            };
            let tone = if done { Tone::Muted } else { Tone::Normal };
            inline([label(mark, T::Body, tone).into(), label(node.text.as_str(), T::Body, tone).into()])
        }
        ItemKind::Surface => {
            let name = node.str_attr(attr::NAME).or_else(|| node.str_attr(attr::URI)).unwrap_or_default();
            inline([muted("Surface").into(), code(name, T::Label).into(), muted(node.str_attr(attr::MODE).unwrap_or_default()).into()])
        }
        ItemKind::Ext => {
            let summary = super::ext_summary(node);
            let mut parts = vec![glyph(Icon::Wrench, false), muted(node.str_attr(attr::HARNESS).unwrap_or_default()).into()];
            parts.push(match summary { Some(line) => label(line, T::Body, Tone::Normal).into(), None => muted(node.str_attr(attr::TYPE).unwrap_or("event")).into() });
            let raw = if node.text.is_empty() { node.str_attr(attr::RAW).unwrap_or_default() } else { node.text.as_str() };
            foldable(parts, Message::Toggle(node.id), cx.expanded.then(|| {
                let (shown, left_out) = leading(raw);
                block(shown, left_out, false)
            }))
        }
        ItemKind::Decision => Space::new().into(),
    }
}

pub fn estimate(item: &Item, cx: &RowCtx<'_>) -> f32 {
    let lines = (cx.node.text.len() / cx.chars_per_line + 1) as f32;
    match item.kind {
        ItemKind::User if cx.expanded => {
            let context = cx.node.str_attr(attr::PROMPT_CONTEXT).map_or(0, |context| context.len() / cx.chars_per_line + 1);
            LINE * (lines + context as f32) + PADDING
        }
        ItemKind::User | ItemKind::System => LINE * lines + PADDING,
        ItemKind::Assistant => match cx.streamed {
            Some(s) => LINE * (s.lines + s.fed / cx.chars_per_line + 1) as f32,
            None => LINE * (cx.node.text.bytes().filter(|b| *b == b'\n').count() + cx.node.text.len() / cx.chars_per_line + 1) as f32,
        },
        ItemKind::Activity if is_lone_thought(item, cx.node) => if cx.expanded { ROW + LINE * lines } else { ROW },
        ItemKind::Compaction if cx.expanded => ROW + LINE * lines,
        ItemKind::Todo | ItemKind::Surface => LINE,
        ItemKind::Decision => 6.0 * LINE,
        ItemKind::Activity if cx.expanded => {
            let range = cx.activity.unwrap().range(item.entries.len());
            let page_controls = usize::from(range.len() < item.entries.len());
            if item.mixed || cx.activity.unwrap().individual_folds {
                let expanded = item.entries[range.clone()].iter().filter(|id| cx.expanded_entries.contains(id)).count();
                ROW * (1 + page_controls + range.len()) as f32 + expanded as f32 * 12.0 * LINE
            } else {
                ROW * (1 + page_controls) as f32 + range.len() as f32 * 12.0 * LINE
            }
        }
        _ if cx.expanded => ROW + item.entries.len().max(1) as f32 * 12.0 * LINE,
        _ => ROW,
    }
}

const VERBS: &[(&[&str], &str, &str, &str)] = &[
    (&["read", "read_file", "view"], "Read", "file", "files"),
    (&["edit", "multiedit", "apply_patch", "ast_edit"], "Edited", "file", "files"),
    (&["write", "write_file"], "Wrote", "file", "files"),
    (&["bash", "shell", "exec", "exec_command", "remote_bash"], "Ran", "command", "commands"),
    (&["grep", "search"], "Searched", "pattern", "patterns"),
    (&["glob", "find", "ls"], "Listed", "pattern", "patterns"),
    (&["fetch", "webfetch", "web_fetch"], "Fetched", "page", "pages"),
    (&["websearch", "web_search"], "Searched the web for", "query", "queries"),
    (&["task", "agent"], "Ran", "agent", "agents"),
];

fn tool_words(tool: &str) -> (&str, &'static str, &'static str) {
    VERBS.iter().find(|(names, ..)| names.iter().any(|n| tool.eq_ignore_ascii_case(n))).map_or((tool, "call", "calls"), |&(_, v, one, many)| (v, one, many))
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum Status { Running, Done, Error, Cancelled }

impl Status {
    fn word(self) -> &'static str { ["running…", "done", "failed", "cancelled"][self as usize] }
}

fn is_failed(dom: &Dom, call: &Node) -> bool {
    call.str_attr(attr::STATUS).and_then(CallStatus::parse) == Some(CallStatus::Error) || dom.children_of_kind(call.id, ElementKind::Result).any(|r| r.bool_attr(attr::IS_ERROR) == Some(true))
}

fn call_label(dom: &Dom, calls: &[NodeId]) -> String {
    let first = dom.get(calls[0]);
    let tool = first.and_then(|n| n.str_attr(attr::TOOL)).unwrap_or("Tool");
    let (verb, one, many) = tool_words(tool);
    match first.and_then(|n| n.str_attr(attr::TITLE)) {
        Some(title) if calls.len() == 1 => format!("{verb} {title}"),
        _ if calls.len() == 1 && verb == tool => tool.to_owned(),
        _ => format!("{verb} {} {}", calls.len(), if calls.len() == 1 { one } else { many }),
    }
}

pub(super) fn different_activity(first: &Node, node: &Node) -> bool {
    first.kind != ElementKind::Call || node.kind != ElementKind::Call || first.str_attr(attr::TOOL) != node.str_attr(attr::TOOL)
}

/// A run holding only one thought renders as that thought's own row.
fn is_lone_thought(item: &Item, first: &Node) -> bool { !item.mixed && first.is_thinking() }

/// When a run entry began: a call's or job's `started`, else when the node was inserted.
fn started_at(node: &Node) -> Option<i64> { node.int_attr(attr::STARTED).or(Some(node.created)).filter(|ms| *ms > 0) }

fn clock<'a>(ms: Option<i64>) -> Option<Element<'a, Message>> {
    ms.and_then(format_clock).map(|at| label(at, T::Caption, Tone::Muted).into())
}

// OMP journals predating explicit job references paired shell siblings by native ID.
fn activity_invocations<'a>(dom: &'a Dom, entries: &[NodeId]) -> Vec<(&'a Node, Vec<&'a Node>)> {
    let omp = entries.first().and_then(|id| dom.ancestors(*id).find(|n| n.kind == ElementKind::Session))
        .and_then(|session| session.str_attr(attr::HARNESS)) == Some("omp");
    let mut calls = HashMap::new();
    let mut shell_calls = HashMap::new();
    for node in entries.iter().filter_map(|id| dom.get(*id)).filter(|n| n.kind == ElementKind::Call) {
        calls.insert(node.id, node);
        if omp && matches!(node.str_attr(attr::TOOL), Some("bash" | "shell" | "exec" | "remote_bash"))
            && let Some(id) = node.str_attr(attr::CALL_ID)
        {
            shell_calls.insert((node.parent, id), node);
        }
    }
    let mut groups: Vec<(&Node, Vec<&Node>)> = Vec::new();
    let mut indices = HashMap::new();
    for node in entries.iter().filter_map(|id| dom.get(*id)) {
        let call = if node.kind != ElementKind::Job {
            None
        } else if let Some(id) = node.int_attr(attr::CALL) {
            u64::try_from(id).ok().and_then(|id| calls.get(&NodeId(id))).copied()
        } else if node.str_attr(attr::KIND) == Some("shell") {
            node.str_attr(attr::ID).and_then(|id| shell_calls.get(&(node.parent, id))).copied()
        } else {
            None
        };
        let representative = call.unwrap_or(node);
        let index = *indices.entry(representative.id).or_insert_with(|| {
            groups.push((representative, Vec::new()));
            groups.len() - 1
        });
        groups[index].1.push(node);
    }
    groups
}

fn activity_label(invocations: &[(&Node, Vec<&Node>)]) -> String {
    let mut counts = Vec::new();
    for (node, members) in invocations {
        let words = if node.kind == ElementKind::Call {
            let tool = node.str_attr(attr::TOOL).unwrap_or_default();
            let (verb, one, many) = tool_words(tool);
            if verb != tool {
                (verb, one, many)
            } else {
                match members.iter().find(|member| member.kind == ElementKind::Job)
                    .and_then(|job| job.str_attr(attr::KIND)).and_then(JobKind::parse)
                {
                    Some(JobKind::Subagent) => ("Ran", "agent", "agents"),
                    Some(JobKind::Shell) => ("Ran", "command", "commands"),
                    None => ("Used", "tool", "tools"),
                }
            }
        } else {
            match node.str_attr(attr::KIND).and_then(JobKind::parse) {
                Some(JobKind::Subagent) => ("Ran", "agent", "agents"),
                _ => ("Ran", "shell job", "shell jobs"),
            }
        };
        let quantity = if words.1 == "agent" {
            members.iter().filter(|member| member.kind == ElementKind::Job
                && member.str_attr(attr::KIND) == Some(JobKind::Subagent.as_str())).count().max(1)
        } else { 1 };
        if let Some((_, count)) = counts.iter_mut().find(|(key, _)| *key == words) {
            *count += quantity;
        } else {
            counts.push((words, quantity));
        }
    }
    let mut labels: Vec<_> = counts.iter().take(3).map(|&((verb, one, many), count)| {
        format!("{verb} {count} {}", if count == 1 { one } else { many })
    }).collect();
    let more: usize = counts.iter().skip(3).map(|(_, count)| count).sum();
    if more > 0 {
        labels.push(format!("+{more} more"));
    }
    labels.join(" · ")
}

#[derive(Clone, Copy)]
struct Progress {
    status: Status,
    duration_ms: Option<i64>,
    failed: usize,
    /// A thought is streaming right now.
    thinking: bool,
}

fn activity_status(dom: &Dom, invocations: &[(&Node, Vec<&Node>)], thoughts: &[&Node]) -> Progress {
    let (mut running, mut cancelled, mut failed, mut span, mut timed) = (false, 0, 0, (i64::MAX, i64::MIN), true);
    for (_, nodes) in invocations {
        let mut invocation_failed = false;
        let mut invocation_cancelled = false;
        for node in nodes {
            let status = if node.kind == ElementKind::Job {
                job_status(node)
            } else if is_failed(dom, node) {
                Status::Error
            } else {
                match node.str_attr(attr::STATUS).and_then(CallStatus::parse) {
                    Some(CallStatus::Done) => Status::Done,
                    Some(CallStatus::Cancelled) => Status::Cancelled,
                    _ => Status::Running,
                }
            };
            running |= status == Status::Running;
            invocation_failed |= status == Status::Error;
            invocation_cancelled |= status == Status::Cancelled;
            match (node.int_attr(attr::STARTED), node.int_attr(attr::ENDED)) {
                (Some(s), Some(e)) => span = (span.0.min(s), span.1.max(e)),
                _ => timed = false,
            }
        }
        failed += usize::from(invocation_failed);
        cancelled += usize::from(invocation_cancelled);
    }
    let thinking = thoughts.iter().any(|t| t.str_attr(attr::STATUS).and_then(MessageStatus::parse) == Some(MessageStatus::Streaming));
    running |= thinking;
    // A thought has no end time; its start still stretches the run's span.
    for at in thoughts.iter().filter_map(|t| started_at(t)) {
        span = (span.0.min(at), span.1.max(at));
    }
    let status = match () {
        _ if running => Status::Running,
        _ if failed > 0 => Status::Error,
        _ if cancelled > 0 && cancelled == invocations.len() => Status::Cancelled,
        _ => Status::Done,
    };
    let duration_ms = (timed && !running && span.0 <= span.1).then(|| span.1.saturating_sub(span.0).max(0));
    Progress { status, duration_ms, failed, thinking }
}

fn leading(text: &str) -> (&str, usize) {
    let mut end = text.floor_char_boundary(MAX_BYTES);
    if let Some((i, _)) = text[..end].match_indices('\n').nth(MAX_LINES - 1) {
        end = i;
    }
    (&text[..end], text.len() - end)
}

fn trailing(text: &str) -> (&str, usize) {
    let mut start = text.ceil_char_boundary(text.len().saturating_sub(MAX_BYTES));
    if let Some((i, _)) = text[start..].trim_end_matches('\n').rmatch_indices('\n').nth(MAX_LINES - 1) {
        start += i + 1;
    }
    (&text[start..], start)
}

pub(super) fn copy_button<'a>(label: &'static str, value: impl Fn() -> String + 'a) -> Element<'a, Message> {
    button(plain(label, T::Caption)).style(kit::button(ButtonKind::Ghost)).padding(kit::button_padding(ButtonKind::Ghost, [sp(Sp::Xs), sp(Sp::S)])).on_press_with(move || Message::Copy(value())).into()
}

fn muted<'a>(content: impl text::IntoFragment<'a>) -> text::Text<'a> { label(content, T::Body, Tone::Muted) }
fn danger<'a>(content: impl text::IntoFragment<'a>) -> Element<'a, Message> { label(content, T::Body, Tone::Danger).into() }
fn glyph<'a>(icon: Icon, failed: bool) -> Element<'a, Message> { icons::tinted(icon, T::Body, if failed { Tone::Danger } else { Tone::Muted }).into() }
fn inline<'a>(parts: impl IntoIterator<Item = Element<'a, Message>>) -> Element<'a, Message> { row(parts).spacing(sp(Sp::S)).padding(pad_x(Sp::M)).align_y(Vertical::Center).into() }

fn foldable<'a>(parts: Vec<Element<'a, Message>>, toggle: Message, body: Option<Element<'a, Message>>) -> Element<'a, Message> {
    let chevron = icons::muted(if body.is_some() { Icon::ChevronDown } else { Icon::ChevronRight }, ts(T::Caption));
    let line = row(parts).push(chevron).spacing(sp(Sp::S)).align_y(Vertical::Center);
    let kind = ButtonKind::Row { selected: false };
    let head = button(line).style(kit::button(kind)).padding(kit::button_padding(kind, [sp(Sp::Xs), sp(Sp::M)])).on_press(toggle);
    let Some(body) = body else { return head.into() };
    let body = row![rule::vertical(1).style(kit::rule), body].spacing(sp(Sp::L)).height(iced::Shrink);
    column![head, container(body).padding(Padding::ZERO.left(sp(Sp::L) + 1.0).bottom(sp(Sp::Xs)))].spacing(sp(Sp::Xs)).into()
}

fn block(body: &str, left_out: usize, error: bool) -> Element<'_, Message> {
    let body = code(body, T::Mono);
    let mut col = column![if error { body.style(text::danger) } else { body }].spacing(sp(Sp::Xs));
    if left_out > 0 {
        col = col.push(muted(format!("… {} more", format_bytes(left_out as u64))).size(ts(T::Label)));
    }
    container(col).padding(kit::surface_padding(Surface::Well, [sp(Sp::S), sp(Sp::M)])).width(Fill).style(kit::container(Surface::Well)).into()
}

fn user<'a>(cx: &RowCtx<'a>) -> Element<'a, Message> {
    let value = cx.node.text.as_str();
    let body = selectable(vec![span(value)], ts(T::Body).into(), line(LineRole::Prose).into(), tokens().font(T::Body));
    let bubble = container(body).padding(kit::surface_padding(Surface::Raised, [sp(Sp::S), sp(Sp::M)])).style(kit::container(Surface::Raised));
    // Host context (plan mode, jam, roles, rules) reached the model with this message; it stays folded unless asked for.
    let has_context = cx.node.attr(attr::PROMPT_CONTEXT).is_some();
    let context = (has_context && cx.expanded).then(|| {
        let blocks = omgui_contracts::harness::message_context(cx.node).map_or_else(
            |error| error.to_string(),
            |blocks| omgui_contracts::harness::with_context("", blocks.iter().map(|block| block.text())).into_owned(),
        );
        muted(blocks).size(ts(T::Label)).line_height(line(LineRole::Prose))
    });
    let actions = row![
        cx.rewind.then(|| button(plain("Rewind", T::Caption)).style(kit::button(ButtonKind::Row { selected: false })).on_press(Message::Rewind(cx.node.id))),
        has_context.then(|| button(plain(if cx.expanded { "Hide context" } else { "Context" }, T::Caption)).style(kit::button(ButtonKind::Row { selected: cx.expanded })).on_press(Message::Toggle(cx.node.id))),
        copy_button("Copy message", move || value.to_owned()),
    ].spacing(sp(Sp::Xs));
    let message = column![bubble, actions].push(context).align_x(iced::Alignment::End).spacing(sp(Sp::Xs));
    if cx.wide {
        container(message).align_right(Fill).into()
    } else {
        container(container(message).max_width(ts(T::Body) * 40.0)).align_right(Fill).into()
    }
}

fn assistant<'a>(cx: &RowCtx<'a>) -> Element<'a, Message> {
    let value = cx.node.text.as_str();
    let status = cx.node.str_attr(attr::STATUS).and_then(MessageStatus::parse);
    let body = match cx.streamed {
        Some(streamed) => prose::view(streamed, value, cx.look, cx.root),
        None => selectable(vec![span(value)], ts(T::Body).into(), line(LineRole::Prose).into(), tokens().font(T::Body)),
    };
    let col = column![body].spacing(sp(Sp::Xs)).push((status == Some(MessageStatus::Cancelled)).then(|| muted("[interrupted]")));
    let actions = row![clock(started_at(cx.node)), (!value.is_empty()).then(|| copy_button("Copy message", move || value.to_owned()))]
        .spacing(sp(Sp::S)).align_y(Vertical::Center);
    col.push(actions).push((status == Some(MessageStatus::Error)).then(|| label("Failed", T::Label, Tone::Danger))).into()
}

fn note<'a>(node: &'a Node, label: String, italic: bool, toggle: Message, expanded: bool, at: Option<i64>) -> Element<'a, Message> {
    let font = Font { style: if italic { iced::font::Style::Italic } else { iced::font::Style::Normal }, ..tokens().font(T::Label) };
    let body = expanded.then(|| muted(node.text.as_str()).size(ts(T::Label)).line_height(line(LineRole::Prose)).font(font).into());
    foldable(clock(at).into_iter().chain([muted(label).font(font).into()]).collect(), toggle, body)
}

fn thought<'a>(node: &'a Node, toggle: Message, expanded: bool) -> Element<'a, Message> {
    let streaming = node.str_attr(attr::STATUS).and_then(MessageStatus::parse) == Some(MessageStatus::Streaming);
    note(node, if streaming { "Thinking…" } else { "Thought" }.to_owned(), true, toggle, expanded, started_at(node))
}

pub(super) struct ActivitySummary {
    icon: Icon,
    label: String,
    progress: Progress,
    started: Option<i64>,
}

impl ActivitySummary {
    fn new(dom: &Dom, entries: &[NodeId], mixed: bool) -> Self {
        let (thoughts, calls): (Vec<&Node>, Vec<&Node>) = entries.iter().filter_map(|id| dom.get(*id)).partition(|n| n.is_thinking());
        let call_ids: Vec<NodeId> = calls.iter().map(|n| n.id).collect();
        let invocations = activity_invocations(dom, &call_ids);
        let (icon, label) = if mixed {
            let thoughts = match thoughts.len() {
                0 => None,
                1 => Some("1 thought".to_owned()),
                n => Some(format!("{n} thoughts")),
            };
            let label = Some(activity_label(&invocations)).filter(|l| !l.is_empty()).into_iter().chain(thoughts).collect::<Vec<_>>().join(" · ");
            (Icon::Wrench, label)
        } else {
            let tool = dom.get(entries[0]).and_then(|n| n.str_attr(attr::TOOL)).unwrap_or_default();
            let icon = match tool_words(tool).1 {
                "command" => Icon::Terminal,
                "pattern" | "query" => Icon::Search,
                "agent" => Icon::Cpu,
                _ => Icon::FileText,
            };
            (icon, call_label(dom, entries))
        };
        let started = thoughts.iter().chain(&calls).filter_map(|n| started_at(n)).min();
        Self { icon, label, progress: activity_status(dom, &invocations, &thoughts), started }
    }
}

fn activity<'a>(item: &'a Item, cx: &RowCtx<'a>, apps: &[NodeId]) -> Element<'a, Message> {
    let toggle = Message::Toggle(item.key);
    if !item.mixed && cx.node.kind == ElementKind::Job {
        return job(cx.node, toggle, cx.expanded);
    }
    if is_lone_thought(item, cx.node) {
        return thought(cx.node, toggle, cx.expanded);
    }
    let activity = cx.activity.unwrap();
    let summary = activity.summary.get_or_init(|| ActivitySummary::new(cx.dom, &item.entries, item.mixed));
    let body = cx.expanded.then(|| {
        let range = activity.range(item.entries.len());
        let entries = &item.entries[range.clone()];
        let mut body = column![].spacing(sp(Sp::Xs));
        if entries.len() < item.entries.len() {
            let page = range.start / super::ACTIVITY_PAGE_SIZE;
            let control = |label, target: Option<usize>| button(plain(label, T::Caption))
                .style(kit::button(ButtonKind::Ghost)).on_press_maybe(target.map(|page| Message::ActivityPage(item.key, page)));
            body = body.push(inline([
                control("Previous", page.checked_sub(1)).into(),
                muted(format!("{}–{} of {}", range.start + 1, range.end, item.entries.len())).into(),
                control("Next", (range.end < item.entries.len()).then_some(page + 1)).into(),
            ]));
        }
        for id in entries {
            let Some(node) = cx.dom.get(*id) else { continue };
            body = body.push(if !item.mixed && !activity.individual_folds {
                call_details(cx, node, apps)
            } else {
                let toggle = Message::ToggleActivityEntry(*id);
                let expanded = cx.expanded_entries.contains(id);
                if node.kind == ElementKind::Job {
                    job(node, toggle, expanded)
                } else if node.is_thinking() {
                    thought(node, toggle, expanded)
                } else {
                    let summary = ActivitySummary::new(cx.dom, std::slice::from_ref(id), false);
                    activity_row(&summary, toggle, expanded.then(|| call_details(cx, node, apps)))
                }
            });
        }
        body.into()
    });
    activity_row(summary, toggle, body)
}

fn activity_row<'a>(summary: &ActivitySummary, toggle: Message, body: Option<Element<'a, Message>>) -> Element<'a, Message> {
    let ActivitySummary { icon, ref label, progress: Progress { status, duration_ms, failed, thinking }, started } = *summary;
    let mut parts: Vec<_> = clock(started).into_iter().chain([glyph(icon, failed > 0), muted(label.clone()).into()]).collect();
    match (status, duration_ms) {
        (Status::Running, _) => parts.push(muted(if thinking { "thinking…" } else { Status::Running.word() }).into()),
        (_, Some(ms)) => parts.push(muted(format_duration(ms)).into()),
        _ => {}
    }
    if failed > 0 {
        parts.push(danger(format!("{failed} failed")));
    }
    if status == Status::Cancelled {
        parts.push(muted("cancelled").into());
    }
    foldable(parts, toggle, body)
}

/// A tool call's title line; a file path in it links to the file.
fn call_title<'a>(line: String, cx: &RowCtx<'a>) -> Element<'a, Message> {
    let linked = cx.root.map(|root| super::links::link_spans(&[span(line.clone())], root, cx.look.markdown.style.link_color));
    match linked.filter(|spans| spans.iter().any(|span| span.link.is_some())) {
        Some(spans) => selectable(spans, ts(T::Label).into(), text::LineHeight::default(), tokens().font(T::Label)),
        None => plain(line, T::Label).into(),
    }
}

fn call_details<'a>(cx: &RowCtx<'a>, call: &'a Node, apps: &[NodeId]) -> Element<'a, Message> {
    let dom = cx.dom;
    let tool = call.str_attr(attr::TOOL).unwrap_or_default();
    let line = call.str_attr(attr::TITLE).map_or_else(|| tool.to_owned(), |title| format!("{} {title}", tool_words(tool).0));
    let mut col = column![row![clock(started_at(call)), call_title(line, cx)].spacing(sp(Sp::S)).align_y(Vertical::Center)].spacing(sp(Sp::Xs));
    for part in dom.children(call.id).filter(|n| matches!(n.kind, ElementKind::Input | ElementKind::Result)) {
        let error = part.bool_attr(attr::IS_ERROR) == Some(true);
        let label = match part.kind {
            ElementKind::Input => muted("Input"),
            _ if error => label("Error", T::Body, Tone::Danger),
            _ => muted("Result"),
        };
        let (shown, left_out) = leading(&part.text);
        col = col.push(label.size(ts(T::Caption))).push(block(shown, left_out, error));
        if apps.contains(&part.id) {
            col = col.push(omgui_ui_kit::widgets::action("Open MCP app", ButtonKind::Ghost, Some(Message::OpenMcpApp(part.id))));
        }
    }
    let silent = call.str_attr(attr::STATUS).and_then(CallStatus::parse) == Some(CallStatus::Error) && dom.children_of_kind(call.id, ElementKind::Result).next().is_none();
    col.push(silent.then(|| label("Failed", T::Label, Tone::Danger))).into()
}

fn job_status(node: &Node) -> Status {
    match omgui_ui_session::sessions::jobs::job_status(node) {
        JobStatus::Running => Status::Running,
        JobStatus::Done => Status::Done,
        JobStatus::Error => Status::Error,
        JobStatus::Cancelled => Status::Cancelled,
    }
}

fn job<'a>(node: &'a Node, toggle: Message, expanded: bool) -> Element<'a, Message> {
    let (noun, icon) = match node.str_attr(attr::KIND).and_then(JobKind::parse) {
        Some(JobKind::Subagent) => ("Agent", Icon::Cpu),
        _ => ("Shell", Icon::Terminal),
    };
    let name = omgui_ui_session::sessions::jobs::job_label(node);
    let status = job_status(node);
    let failed = status == Status::Error;
    let mut parts: Vec<_> = clock(started_at(node)).into_iter().chain([glyph(icon, failed), muted(noun).into(), code(name, T::Label).into(), muted(status.word()).into()]).collect();
    if status == Status::Running && let Some(tool) = node.str_attr(attr::CURRENT_TOOL).filter(|tool| !tool.is_empty()) {
        parts.push(muted(tool).into());
    }
    if status != Status::Running && let (Some(start), Some(end)) = (node.int_attr(attr::STARTED), node.int_attr(attr::ENDED)) {
        parts.push(muted(format_duration((end - start).max(0))).into());
    }
    if let Some(code) = node.int_attr(attr::EXIT_CODE).filter(|c| *c != 0) {
        parts.push(danger(format!("exit {code}")));
    }
    let body = (expanded && !node.text.is_empty()).then(|| {
        let (shown, left_out) = trailing(&node.text);
        let note = (left_out > 0).then(|| muted(format!("… {} more", format_bytes(left_out as u64))).size(ts(T::Label)));
        column![].push(note).push(block(shown, 0, failed)).spacing(sp(Sp::Xs)).into()
    });
    foldable(parts, toggle, body)
}
