use std::collections::HashMap;

use omgui_core::{CallStatus, DecisionKind, DecisionStatus, Dom, ElementKind, JobKind, JobStatus, MessageStatus, Node, NodeId, Role, TodoState, TurnStatus, answer, attr, current_todos};
use omgui_core::schema::native_attr;
use omgui_contracts_harness::DraftAttachments;
use omgui_harness::{acp, antigravity};
use omgui_harness::omp::{HARNESS, mapper::{COMMANDS_SINCE, latest_commands as latest_omp_commands}};
use serde::{Deserialize, de::IgnoredAny};
use serde_json::{Map, Value};

use crate::{sent_files, sent_images};

pub(crate) fn project(dom: &Dom) -> Value {
    project_transcript(dom, false)
}

/// Compaction summaries are navigable in local Chat, not a new peer or preview surface.
pub(crate) fn project_local_chat(dom: &Dom) -> Value {
    project_transcript(dom, true)
}

fn project_transcript(dom: &Dom, include_compactions: bool) -> Value {
    let root = dom.root();
    let approvals = collect_approvals(dom);
    let mut latest_turn = None;
    let mut working = false;
    let mut current_activity = None;
    for node in root.into_iter().flat_map(|root| dom.children(root.id)) {
        match node.kind {
            ElementKind::Turn => {
                latest_turn = node.str_attr(attr::STATUS).and_then(TurnStatus::parse);
                if node.is_open_turn() {
                    working = true;
                    for child in dom.children(node.id) {
                        consider_activity(dom, &approvals, &mut current_activity, child);
                    }
                }
            }
            ElementKind::Job if is_shell(node) => {
                if node.str_attr(attr::STATUS).and_then(JobStatus::parse) == Some(JobStatus::Running) {
                    working = true;
                    consider_activity(dom, &approvals, &mut current_activity, node);
                }
            }
            ElementKind::Message if is_omp_retry(node) => {
                working = true;
                consider_activity(dom, &approvals, &mut current_activity, node);
            }
            _ => {}
        }
    }
    let status = match latest_turn {
        Some(TurnStatus::Running) => "Running",
        Some(TurnStatus::Waiting) => "Waiting",
        _ if working => "Running",
        Some(TurnStatus::Cancelled) => "Interrupted",
        Some(TurnStatus::Error) => "Error",
        _ => root.and_then(|root| root.str_attr(attr::STATUS)).unwrap_or_default().trim(),
    };
    let messages = project_rows(dom, &approvals, include_compactions);
    let mut view = Map::from_iter([
        ("messages".into(), Value::Array(messages)),
        ("status".into(), Value::String(status.to_owned())),
        ("working".into(), Value::Bool(working)),
        ("decisions".into(), Value::Array(crate::decisions::pending(dom))),
    ]);
    let todos = current_todos(dom);
    if !todos.is_empty() {
        view.insert("todos".into(), Value::Array(todos.into_iter().map(project_todo).collect()));
    }
    if let Some((_, _, kind, detail)) = current_activity {
        let mut activity = serde_json::json!({ "kind": kind });
        if let Some(detail) = detail.and_then(summary_line) {
            let mut chars = detail.chars();
            let mut preview: String = chars.by_ref().take(160).collect();
            if chars.next().is_some() {
                preview.push('…');
            }
            activity["detail"] = Value::String(preview);
        }
        view.insert("composerActivity".into(), activity);
    }
    if let Some(root) = root {
        for (name, attr) in [("cwd", attr::CWD), ("mode", attr::MODE)] {
            if let Some(value) = root.str_attr(attr) {
                view.insert(name.into(), Value::String(value.to_owned()));
            }
        }
    }
    Value::Object(view)
}

const PREVIEW_LINES: usize = 5;

/// The last [`PREVIEW_LINES`] lines of the conversation in reading order. A tool disclosure occupies
/// one line and keeps its structured preview, not a second copy of the command or patch in its text.
pub(crate) fn preview(dom: &Dom) -> Value {
    let approvals = collect_approvals(dom);
    tail_lines(project_rows(dom, &approvals, false), PREVIEW_LINES)
}

fn tail_lines(messages: Vec<Value>, mut remaining: usize) -> Value {
    let mut rows = Vec::new();
    for message in messages.iter().rev() {
        if remaining == 0 {
            break;
        }
        let (id, role, activity) = (&message["id"], &message["role"], message.get("activity"));
        let text = message["text"].as_str().unwrap_or_default();
        if role == "tool" && let Some(activity) = activity.filter(|activity| activity.get("preview").is_some() || !text.is_empty()) {
            let text = if activity.get("preview").is_some() { "" } else { text };
            rows.push(serde_json::json!({ "id": id, "role": role, "text": text, "activity": activity }));
            remaining -= 1;
            continue;
        }
        let content = if text.is_empty() { activity.and_then(|activity| activity["label"].as_str()).unwrap_or_default() } else { text };
        if content.is_empty() {
            continue;
        }
        let lines: Vec<&str> = content.strip_suffix('\n').unwrap_or(content).rsplit('\n').take(remaining).collect();
        remaining -= lines.len();
        let text = lines.iter().rev().map(|line| line.strip_suffix('\r').unwrap_or(line)).collect::<Vec<_>>().join("\n");
        rows.push(serde_json::json!({ "id": id, "role": role, "text": text }));
    }
    rows.reverse();
    Value::Array(rows)
}

/// The commands a live binding advertises. The session root records the adapter
/// protocol (omp or ACP), so the inventory is read from the protocol that wrote
/// it rather than from the binding id, which names the product.
pub(crate) fn project_commands(dom: &Dom, binding_harness: Option<&str>) -> Option<Value> {
    let binding_harness = binding_harness?;
    let root = dom.root()?;
    let protocol = root.str_attr(attr::HARNESS)?;
    let commands = if protocol == HARNESS {
        if binding_harness != HARNESS { return None; }
        let since = root.int_attr(COMMANDS_SINCE).and_then(|id| u64::try_from(id).ok()).unwrap_or_default();
        latest_omp_commands(dom, NodeId(since))?
    } else if protocol == acp::HARNESS || protocol == antigravity::HARNESS {
        acp::latest_commands(dom)?
    } else {
        return None;
    };
    let commands = commands.into_iter().filter_map(|mut command| {
        let object = command.as_object_mut()?;
        object.get("name")?.as_str()?;
        object.retain(|key, value| match key.as_str() {
            "name" => true,
            "description" => value.is_string(),
            "aliases" => value.as_array_mut().is_some_and(|aliases| {
                aliases.retain(Value::is_string);
                true
            }),
            _ => false,
        });
        Some(command)
    });
    Some(Value::Array(commands.collect()))
}

fn project_todo(node: &Node) -> Value {
    let state = node.str_attr(attr::STATE).and_then(TodoState::parse).unwrap_or(TodoState::Pending);
    let mut todo = serde_json::json!({
        "id": node.id.to_string(),
        "text": node.text,
        "state": state.as_str(),
    });
    if let Some(phase) = node.str_attr(attr::PHASE) {
        todo["phase"] = Value::String(phase.to_owned());
    }
    todo
}

fn is_omp_retry(node: &Node) -> bool {
    node.str_attr(attr::ROLE) == Some(Role::System.as_str())
        && node.str_attr(attr::BY) == Some("retry")
        && node.str_attr(attr::STATUS) == Some(MessageStatus::Streaming.as_str())
}

#[derive(Clone, Copy)]
enum ApprovalBlock<'a> {
    Waiting,
    Denied(Option<&'a str>),
    Cancelled,
}

#[derive(Default)]
struct ApprovalLookup<'a> {
    linked: HashMap<NodeId, (NodeId, Option<ApprovalBlock<'a>>)>,
    unlinked: HashMap<NodeId, Vec<&'a Node>>,
}

impl<'a> ApprovalLookup<'a> {
    fn block(&self, call: NodeId) -> Option<ApprovalBlock<'a>> {
        self.linked.get(&call).and_then(|&(_, block)| block)
    }

    fn overlaps_unlinked_permission(&self, call: &Node) -> bool {
        let Some(decisions) = self.unlinked.get(&call.parent) else { return false; };
        if self.linked.contains_key(&call.id) || call_operation(call.str_attr(attr::TOOL).unwrap_or_default()).0 != "command" {
            return false;
        }
        let started = call.int_attr(attr::STARTED);
        let ended = call.int_attr(attr::ENDED);
        decisions.iter().any(|decision| call.id < decision.id && (decision.created == 0 ||
            started.is_none_or(|time| time <= decision.created) && ended.is_none_or(|time| time >= decision.created)))
    }

    fn shows_live_call(&self, dom: &Dom, call: &Node) -> bool {
        self.block(call.id).is_none() && (!self.overlaps_unlinked_permission(call)
            || shell_output(dom, call).is_some_and(|output| !output.is_empty()))
    }
}

fn linked_call<'a>(dom: &'a Dom, node: &Node) -> Option<&'a Node> {
    let call = |id| dom.get(id).filter(|node| node.kind == ElementKind::Call);
    node.int_attr(attr::CALL).and_then(|id| call(NodeId(id.try_into().ok()?)))
        .or_else(|| call(node.parent))
}

fn collect_approvals<'a>(dom: &'a Dom) -> ApprovalLookup<'a> {
    let mut approvals = ApprovalLookup::default();
    let Some(root) = dom.root() else { return approvals; };
    let owner = root.str_attr(attr::NODE);
    let mut record = |node: &'a Node| {
        if node.str_attr(attr::KIND) != Some(DecisionKind::Approval.as_str()) { return; }
        let Some(call) = linked_call(dom, node) else {
            // OMP can omit a call ID when concurrent calls share a tool. A
            // journaled permission choice makes their execution uncertain, but
            // is not enough to assign a denial or name a denier for any of them.
            if root.str_attr(attr::HARNESS) == Some("omp")
                && node.attr(attr::OPTIONS).and_then(|options| options.as_list()).is_some_and(|options| {
                    options.iter().any(|option| option.as_str() == Some(answer::DENY))
                        && options.iter().any(|option| matches!(option.as_str(), Some(answer::ALLOW_ONCE | answer::ALLOW_SESSION)))
                })
            {
                approvals.unlinked.entry(node.parent).or_default().push(node);
            }
            return;
        };
        // Use journal IDs, not tree order: a newer decision may be nested under the call.
        // Keep resolved allows in the lookup too, so they supersede earlier denials.
        let entry = approvals.linked.entry(call.id).or_insert((node.id, None));
        if node.id < entry.0 { return; }
        let choice = node.attr(attr::ANSWER).and_then(|values| values.as_list())
            .and_then(|values| values.first()).and_then(|value| value.as_str());
        let block = match node.str_attr(attr::STATUS).and_then(DecisionStatus::parse) {
            Some(DecisionStatus::Waiting) => Some(ApprovalBlock::Waiting),
            Some(DecisionStatus::Answered) if choice == Some(answer::DENY) => {
                let by = node.str_attr(attr::BY).and_then(|by| {
                    if Some(by) == owner { Some("the session owner") } else { summary_line(by) }
                });
                Some(ApprovalBlock::Denied(by))
            }
            Some(DecisionStatus::Cancelled) if !matches!(choice, Some(answer::ALLOW_ONCE | answer::ALLOW_SESSION)) =>
                Some(ApprovalBlock::Cancelled),
            _ => None,
        };
        *entry = (node.id, block);
    };
    // Decisions can sit under the session, a turn or a call. No traversal stack
    // is needed, and the lookups allocate only when they find an approval.
    for node in dom.children(root.id) {
        match node.kind {
            ElementKind::Decision => record(node),
            ElementKind::Turn => for child in dom.children(node.id) {
                match child.kind {
                    ElementKind::Decision => record(child),
                    ElementKind::Call => dom.children_of_kind(child.id, ElementKind::Decision).for_each(&mut record),
                    _ => {}
                }
            },
            _ => {}
        }
    }
    approvals
}

type LiveActivity<'a> = (u8, NodeId, &'static str, Option<&'a str>);

fn consider_activity<'a>(dom: &Dom, approvals: &ApprovalLookup<'_>, current: &mut Option<LiveActivity<'a>>, node: &'a Node) {
    let (priority, kind, detail) = match node.kind {
        ElementKind::Message if is_omp_retry(node) =>
            (3, "retry", Some(node.text.strip_prefix("Retrying ").unwrap_or(&node.text))),
        ElementKind::Ext if node.str_attr(attr::HARNESS) == Some("codex") && node.str_attr(attr::TYPE) == Some("retry") =>
            (3, "retry", Some(node.text.as_str())),
        ElementKind::Call if node.str_attr(attr::STATUS) == Some(CallStatus::Running.as_str())
            && approvals.shows_live_call(dom, node) =>
            (2, "tool", node.str_attr(attr::TOOL)),
        ElementKind::Job if node.str_attr(attr::STATUS) == Some(JobStatus::Running.as_str()) => {
            let shell = is_shell(node);
            if shell && (!approvals.linked.is_empty() || !approvals.unlinked.is_empty())
                && linked_call(dom, node).is_some_and(|call| !approvals.shows_live_call(dom, call)) {
                return;
            }
            (2, "tool", Some(if shell { "shell" } else { "agent task" }))
        }
        ElementKind::Message if node.is_thinking() && node.str_attr(attr::STATUS) == Some(MessageStatus::Streaming.as_str()) =>
            (1, "thinking", None),
        _ => return,
    };
    // Retry supersedes overlapping tools, and a running tool is more informative than thought.
    if current.is_none_or(|(previous, id, _, _)| (priority, node.id) > (previous, id)) {
        *current = Some((priority, node.id, kind, detail));
    }
}

// A turn keeps its own order, but a job or notice the turn starts is a root
// sibling appended after it. Merge those into the turn by start time: otherwise
// every reply and steered prompt of a long turn, such as a Jam lead's, lands
// above the jobs it started. Rows placed before a turn keep their place.
fn project_rows(dom: &Dom, approvals: &ApprovalLookup<'_>, include_compactions: bool) -> Vec<Value> {
    let Some(root) = dom.root() else { return Vec::new() };
    let mut messages = Vec::new();
    let (mut turn, mut trailing) = (Vec::new(), Vec::new());
    // Rows without a start time keep their place in journal order.
    let mut last = 0;
    for child in dom.children(root.id) {
        let is_turn = child.kind == ElementKind::Turn;
        if is_turn { merge_turn(&mut messages, &mut turn, &mut trailing); }
        for node in dom.descendants(child.id) {
            let Some(row) = project_node(dom, approvals, node, include_compactions) else { continue };
            last = last.max(node.created);
            let at = if node.created > 0 { node.created } else { last };
            if is_turn { turn.push((at, row)); } else if turn.is_empty() { messages.push(row); } else { trailing.push((at, row)); }
        }
    }
    merge_turn(&mut messages, &mut turn, &mut trailing);
    messages
}

fn merge_turn(messages: &mut Vec<Value>, turn: &mut Vec<(i64, Value)>, trailing: &mut Vec<(i64, Value)>) {
    let mut trailing = trailing.drain(..).peekable();
    for (at, row) in turn.drain(..) {
        while let Some((_, row)) = trailing.next_if(|(started, _)| *started < at) { messages.push(row); }
        messages.push(row);
    }
    messages.extend(trailing.map(|(_, row)| row));
}

fn project_node(dom: &Dom, approvals: &ApprovalLookup<'_>, node: &Node, include_compactions: bool) -> Option<Value> {
    match node.kind {
        ElementKind::Message => project_message(node),
        ElementKind::Call => Some(project_call(dom, approvals, node)),
        ElementKind::Compaction if include_compactions && !node.text.trim().is_empty() =>
            Some(row(node, "system", format!("Context compacted\n\n{}", node.text))),
        ElementKind::Job if !mirrors_shell_call(dom, node) => Some(project_job(node)),
        ElementKind::Ext => project_notice(node),
        _ => None,
    }
}

fn project_message(node: &Node) -> Option<Value> {
    let role = match node.str_attr(attr::ROLE).and_then(Role::parse)? {
        _ if node.is_thinking() => "reasoning",
        Role::System if node.str_attr(attr::BY) == Some("irc") => "irc",
        Role::User if node.str_attr(attr::BY) == Some("jam") => "jam",
        Role::User if node.str_attr(attr::BY) == Some("delegate") => Role::System.as_str(),
        role => role.as_str(),
    };
    let text = node.text.as_str();
    let status = node.str_attr(attr::STATUS).and_then(MessageStatus::parse);
    let images = if role == Role::User.as_str() { project_images(node) } else { Vec::new() };
    let files = if role == Role::User.as_str() {
        node.str_attr(attr::APP_CONTEXT).map(sent_files::parse_manifest_files).unwrap_or_default()
    } else {
        Vec::new()
    };
    let marker = match status {
        Some(MessageStatus::Error) if role == Role::Assistant.as_str() || text.trim().is_empty() => Some("Failed"),
        Some(MessageStatus::Cancelled) if role == Role::Assistant.as_str() => Some("[interrupted]"),
        _ => None,
    };
    let mut projected = match marker {
        Some(marker) if text.trim().is_empty() => row(node, role, marker),
        Some(marker) => row(node, role, format!("{text}\n\n{marker}")),
        None if text.trim().is_empty() && images.is_empty() && files.is_empty() => return None,
        None => row(node, role, text),
    };
    if !images.is_empty() {
        projected["images"] = Value::Array(images);
    }
    if !files.is_empty() {
        projected["files"] = serde_json::to_value(&files).unwrap_or_else(|_| Value::Array(Vec::new()));
    }
    if role == "reasoning" {
        let label = if status == Some(MessageStatus::Streaming) { "Thinking…" } else { "Thought" };
        projected["activity"] = activity("thought", label, status.map(MessageStatus::as_str), None);
    }
    Some(projected)
}

fn project_images(node: &Node) -> Vec<Value> {
    if let Some(keys) = sent_images::keys(node) {
        return keys.iter().enumerate().map(|(index, key)| {
            let key = key.as_str().filter(|key| sent_images::split_key(key).is_some());
            serde_json::json!({ "key": key, "label": format!("Image {}", index + 1) })
        }).collect();
    }
    // Legacy journals can establish that an image was sent, but a raw editor
    // path isn't authority to read a file for the renderer.
    if node.str_attr(attr::EDITOR_FILES).is_some()
        && let Ok(files) = DraftAttachments::from_message(node)
        && !files.images.is_empty()
    {
        return files.images.into_keys().map(unavailable_image).collect();
    }
    (1..=imported_omp_image_count(node)).map(unavailable_image).collect()
}

fn unavailable_image(ordinal: u32) -> Value {
    serde_json::json!({ "key": null, "label": format!("Image {ordinal}") })
}

fn imported_omp_image_count(node: &Node) -> u32 {
    // Some imported OMP journals retain a native user entry for round-trip
    // export. Detect images from its types; never load or re-export their data here.
    #[derive(Deserialize)]
    struct Entry { message: Message }
    #[derive(Deserialize)]
    struct Message { content: Vec<Part> }
    #[derive(Deserialize)]
    struct Part { #[serde(rename = "type")] kind: String }

    let raw = node.str_attr(omgui_core::schema::native_attr::OMP_ENTRY).unwrap_or_default();
    if !raw.trim_start().starts_with('{') {
        return 0; // On live journals this attribute may be just an entry ID.
    }
    serde_json::from_str::<Entry>(raw).map_or(0, |entry| {
        entry.message.content.iter().filter(|part| part.kind == "image").count() as u32
    })
}

fn row(node: &Node, role: &str, text: impl Into<String>) -> Value {
    Value::Object(Map::from_iter([
        ("id".into(), Value::String(node.id.to_string())),
        ("role".into(), Value::String(role.into())),
        ("text".into(), Value::String(text.into())),
    ]))
}

fn activity(kind: &str, label: &str, status: Option<&str>, duration_ms: Option<i64>) -> Value {
    serde_json::json!({ "kind": kind, "label": label, "status": status, "durationMs": duration_ms })
}

fn duration(node: &Node, status: Option<&str>) -> Option<i64> {
    if matches!(status, Some("pending" | "running")) { return None; }
    node.int_attr(attr::ENDED)?.checked_sub(node.int_attr(attr::STARTED)?).filter(|ms| *ms >= 0)
}

fn call_operation(tool: &str) -> (&str, &str, &str) {
    const OPERATIONS: &[(&[&str], &str, &str, &str)] = &[
        (&["read", "read_file", "view"], "file", "Read", "1 file"),
        (&["edit", "multiedit", "apply_patch", "ast_edit"], "file", "Edited", "1 file"),
        (&["write", "write_file"], "file", "Wrote", "1 file"),
        (&["bash", "shell", "exec", "exec_command", "remote_bash"], "command", "Ran", "1 command"),
        (&["grep", "search"], "search", "Searched", "1 pattern"),
        (&["glob", "find", "ls"], "search", "Listed", "1 pattern"),
        (&["fetch", "webfetch", "web_fetch"], "file", "Fetched", "1 page"),
        (&["websearch", "web_search"], "search", "Searched the web for", "1 query"),
        (&["task", "agent"], "agent", "Ran", "1 agent call"),
    ];
    OPERATIONS.iter().find_map(|&(names, kind, verb, count)| {
        names.iter().any(|name| tool.eq_ignore_ascii_case(name)).then_some((kind, verb, count))
    }).unwrap_or(("tool", "", tool))
}

// OMP sends raw wire fragments in delta mode. Decode the currently available
// argument, withholding an escape (or surrogate pair) until it is complete.
fn json_string_prefix(text: &str) -> Option<String> {
    let bytes = text.as_bytes();
    if bytes.first() != Some(&b'"') { return None; }
    let hex = |i| text.get(i..i + 4).and_then(|digits| u16::from_str_radix(digits, 16).ok());
    let mut i = 1;
    while let Some(&byte) = bytes.get(i) {
        match byte {
            b'"' => return serde_json::from_str(&text[..=i]).ok(),
            b'\\' => match bytes.get(i + 1) {
                None => break,
                Some(b'u') => {
                    let Some(unit) = hex(i + 2) else { break };
                    if (0xd800..=0xdbff).contains(&unit) {
                        if bytes.get(i + 6..i + 8) != Some(b"\\u")
                            || !hex(i + 8).is_some_and(|low| (0xdc00..=0xdfff).contains(&low)) { break; }
                        i += 12;
                    } else {
                        i += 6;
                    }
                }
                Some(_) => i += 2,
            },
            _ => i += 1,
        }
    }
    let mut terminated = String::with_capacity(i + 1);
    terminated.push_str(text.get(..i)?);
    terminated.push('"');
    serde_json::from_str(&terminated).ok()
}

fn json_field(text: &str, names: &[&str]) -> Option<String> {
    let mut rest = text.trim_start().strip_prefix('{')?.trim_start();
    loop {
        let mut keys = serde_json::Deserializer::from_str(rest).into_iter::<String>();
        let name = keys.next()?.ok()?;
        rest = rest[keys.byte_offset()..].trim_start().strip_prefix(':')?.trim_start();
        if names.contains(&name.as_str()) && rest.starts_with('"') {
            return json_string_prefix(rest);
        }
        let mut value = serde_json::Deserializer::from_str(rest).into_iter::<IgnoredAny>();
        value.next()?.ok()?;
        rest = rest[value.byte_offset()..].trim_start().strip_prefix(',')?.trim_start();
    }
}

fn preview_input(kind: &str, input: &Node) -> Option<String> {
    let text = input.text.as_str();
    if input.str_attr(attr::FORMAT) == Some("text") { return Some(text.to_owned()); }
    let names: &[&str] = match kind {
        "command" => &["command", "cmd"],
        "write" => &["content"],
        _ => &["input", "_input", "patch", "diff", "new_string", "newText"],
    };
    if text.trim_start().starts_with('"') {
        return json_string_prefix(text.trim_start());
    }
    json_field(text, names)
}

fn single_patch_path(input: &str) -> Option<&str> {
    let mut target = None;
    let mut lines = input.lines().peekable();
    while let Some(line) = lines.next() {
        let anchor = line.strip_prefix('[').and_then(|line| line.strip_suffix(']'))
            .and_then(|line| line.rsplit_once('#'))
            .filter(|(_, tag)| tag.len() == 4 && tag.bytes().all(|byte| byte.is_ascii_hexdigit()))
            .map(|(path, _)| path);
        let unified = line.strip_prefix("--- ").and_then(|old| {
            let new = (*lines.peek()?).strip_prefix("+++ ")?.split('\t').next()?;
            lines.next();
            let (path, prefix) = if new == "/dev/null" { (old.split('\t').next()?, "a/") } else { (new, "b/") };
            Some(path.strip_prefix(prefix).unwrap_or(path))
        });
        let path = anchor.or(unified).or_else(|| ["*** Add File: ", "*** Update File: ", "*** Delete File: "]
            .into_iter().find_map(|prefix| line.strip_prefix(prefix)));
        let Some(path) = path.filter(|path| !path.is_empty()) else { continue; };
        if target.is_some_and(|target| target != path) { return None; }
        target = Some(path);
    }
    target
}

fn with_preview(mut activity: Value, kind: &str, input: String, output: &str, path: Option<String>, started_at: Option<i64>) -> Value {
    if !input.is_empty() || !output.is_empty() || started_at.is_some() {
        let mut preview = serde_json::json!({ "kind": kind, "input": input, "output": output });
        if let Some(path) = path { preview["path"] = path.into(); }
        if let Some(started_at) = started_at { preview["startedAt"] = started_at.into(); }
        activity["preview"] = preview;
    }
    activity
}

fn shell_output<'a>(dom: &'a Dom, call: &Node) -> Option<&'a str> {
    let is_linked = |job: &&Node| {
        is_shell(job) && if let Some(owner) = job.int_attr(attr::CALL) {
            u64::try_from(owner) == Ok(call.id.0)
        } else {
            job.parent == call.id || (
                dom.root().and_then(|root| root.str_attr(attr::HARNESS)) == Some("omp")
                && job.str_attr(attr::ID).is_some_and(|id| call.str_attr(attr::CALL_ID) == Some(id))
            )
        }
    };
    dom.children_of_kind(call.id, ElementKind::Job).chain(dom.children_of_kind(call.parent, ElementKind::Job))
        .find(is_linked).map(|job| job.text.as_str())
}

fn summary_line(text: &str) -> Option<&str> {
    text.trim().lines().next().map(str::trim_end)
}

fn project_call(dom: &Dom, approvals: &ApprovalLookup<'_>, call: &Node) -> Value {
    let approval = approvals.block(call.id);
    let tool = call.str_attr(attr::TOOL).unwrap_or("tool");
    let mut text = tool.to_owned();
    let title = call.str_attr(attr::TITLE).filter(|title| !title.trim().is_empty() && *title != tool);
    if let Some(title) = title {
        text.push_str(": ");
        text.push_str(title);
    }
    let (kind, verb, count) = call_operation(tool);
    let call_status = call.str_attr(attr::STATUS).and_then(CallStatus::parse);
    let started_at = call.int_attr(attr::STARTED);
    let preview_kind = match (kind, verb) {
        ("command", _) => Some("command"),
        ("file", "Edited") => Some("edit"),
        ("file", "Wrote") => Some("write"),
        _ => None,
    };
    let mut input = None;
    let mut result = None;
    let mut has_error_text = false;
    let mut result_error = false;
    for part in dom.children(call.id) {
        if approval.is_some() && part.kind != ElementKind::Input { continue; }
        let is_error = part.kind == ElementKind::Result && part.bool_attr(attr::IS_ERROR) == Some(true);
        result_error |= is_error;
        if part.kind == ElementKind::Result {
            result = Some(part.str_attr(native_attr::OMP_EDIT_DIFF).unwrap_or(&part.text));
        }
        if part.text.trim().is_empty() { continue; }
        let heading = match part.kind {
            ElementKind::Input => {
                input = Some(part);
                "Input"
            }
            ElementKind::Result if is_error => {
                has_error_text = true;
                "Error"
            }
            ElementKind::Result => "Result",
            _ => continue,
        };
        text.push_str("\n\n");
        text.push_str(heading);
        text.push_str(":\n");
        text.push_str(&part.text);
    }
    let recorded = result.or_else(|| (!call.text.is_empty()).then_some(call.text.as_str()));
    let overlaps_permission = approvals.overlaps_unlinked_permission(call);
    let job_output = (approval.is_none() && kind == "command" && (overlaps_permission || recorded.is_none_or(str::is_empty)))
        .then(|| shell_output(dom, call)).flatten().filter(|output| !output.is_empty());
    let recorded_output = recorded.filter(|output| !output.is_empty()).or(job_output).unwrap_or_default();
    // A failed terminal result is not proof of execution when permission
    // could not be linked. A successful result or actual shell progress is.
    let uncertain = overlaps_permission && call_status != Some(CallStatus::Done)
        && job_output.is_none() && !(result.is_some() && !result_error);
    let before_execution = approval.is_some() || uncertain || kind == "command" && (
        call_status == Some(CallStatus::Pending)
            || call_status == Some(CallStatus::Cancelled) && started_at.is_none() && recorded_output.is_empty()
    );
    let status = match approval {
        Some(ApprovalBlock::Waiting) => Some("awaiting-approval"),
        Some(ApprovalBlock::Denied(by)) => {
            text.push_str("\n\nDenied");
            if let Some(by) = by {
                text.push_str(" by ");
                text.push_str(by);
            }
            text.push_str(" — not run");
            Some("denied")
        }
        Some(ApprovalBlock::Cancelled) => {
            text.push_str("\n\n[interrupted]");
            Some(CallStatus::Cancelled.as_str())
        }
        None => {
            match call_status {
                Some(CallStatus::Error) if !has_error_text => text.push_str("\n\nFailed"),
                Some(CallStatus::Cancelled) => text.push_str("\n\n[interrupted]"),
                _ => {}
            }
            if uncertain && call_status == Some(CallStatus::Running) { Some("pending") }
            else if !before_execution && result_error { Some("error") }
            else { call_status.map(CallStatus::as_str) }
        }
    };
    let denied = status == Some("denied");
    let input_kind = preview_kind.filter(|kind| !denied || *kind == "command");
    let preview_input = input.zip(input_kind).map_or_else(String::new, |(part, kind)| {
        preview_input(kind, part).unwrap_or_else(|| {
            if kind == "command" || call_status == Some(CallStatus::Pending) { String::new() } else { part.text.clone() }
        })
    });
    let command = if kind == "command" { summary_line(&preview_input) } else { None };
    let file = if matches!(preview_kind, Some("write" | "edit")) {
        input.and_then(|input| json_field(&input.text, &["path", "file_path"]))
    } else { None };
    let target = title.or(file.as_deref()).and_then(summary_line);
    let label = if before_execution {
        let (noun, target) = if kind == "command" { ("Command", command.or(target)) } else { (tool, target) };
        target.map_or_else(|| noun.to_owned(), |target| format!("{noun}: {target}"))
    } else {
        let target = target.or(command).unwrap_or(count);
        if verb.is_empty() { target.to_owned() } else { format!("{verb} {target}") }
    };
    let mut projected = row(call, "tool", text);
    let duration_ms = if before_execution { None } else { duration(call, status) };
    let meta = activity(kind, &label, status, duration_ms);
    // Render denial as detail text, not as the attempted tool's output.
    projected["activity"] = if let Some(preview_kind) = preview_kind.filter(|_| !denied) {
        let output = if before_execution { "" } else { recorded_output };
        let started_at = started_at.filter(|_| !before_execution && status != Some("pending"));
        let path = file.or_else(|| if preview_kind == "edit" {
            single_patch_path(&preview_input).map(str::to_owned)
        } else { None });
        with_preview(meta, preview_kind, preview_input, output, path, started_at)
    } else { meta };
    if !before_execution && let Some(full_output) = omgui_app::session_activity::full_output_ref(dom, call) {
        projected["activity"]["fullOutput"] = serde_json::json!(full_output);
    }
    projected
}

fn is_shell(node: &Node) -> bool { node.str_attr(attr::KIND).and_then(JobKind::parse) == Some(JobKind::Shell) }

// OMP also journals shell progress as a job. Use the call as the transcript row
// rather than showing the invocation twice; older journals only record the native ID.
fn mirrors_shell_call(dom: &Dom, job: &Node) -> bool {
    if !is_shell(job) { return false }
    if let Some(call) = job.int_attr(attr::CALL) {
        return u64::try_from(call).ok().and_then(|id| dom.get(NodeId(id))).is_some_and(|node| node.kind == ElementKind::Call);
    }
    if dom.get(job.parent).is_some_and(|parent| parent.kind == ElementKind::Call) { return true }
    if dom.root().and_then(|root| root.str_attr(attr::HARNESS)) != Some("omp") { return false }
    job.str_attr(attr::ID).is_some_and(|id| dom.children_of_kind(job.parent, ElementKind::Call).any(|call| call.str_attr(attr::CALL_ID) == Some(id)))
}

fn project_job(job: &Node) -> Value {
    let name = [attr::TITLE, attr::AGENT, attr::COMMAND].into_iter().find_map(|attr| job.str_attr(attr).filter(|text| !text.trim().is_empty()))
        .or_else(|| job.str_attr(attr::KIND)).unwrap_or("job");
    let status = job.str_attr(attr::STATUS).and_then(JobStatus::parse);
    let marker = match status {
        Some(JobStatus::Error) => " · Failed",
        Some(JobStatus::Cancelled) => " · Interrupted",
        Some(JobStatus::Running) => " · Running",
        _ => "",
    };
    let text = if job.text.trim().is_empty() || job.text == name {
        format!("{name}{marker}")
    } else {
        format!("{name}{marker}\n\n{}", job.text)
    };
    let (kind, noun) = if is_shell(job) { ("command", "Shell") } else { ("agent", "Agent") };
    let label = summary_line(name).filter(|name| Some(*name) != job.str_attr(attr::KIND))
        .map_or_else(|| format!("{noun} job"), |name| format!("{noun}: {name}"));
    let status = status.map(JobStatus::as_str);
    let mut projected = row(job, "tool", text);
    let meta = activity(kind, &label, status, duration(job, status));
    projected["activity"] = if is_shell(job) {
        with_preview(meta, "command", job.str_attr(attr::COMMAND).unwrap_or_default().to_owned(), &job.text, None, job.int_attr(attr::STARTED))
    } else { meta };
    projected
}

// Only project known user-facing records; other extensions can contain raw protocol data.
fn project_notice(node: &Node) -> Option<Value> {
    if node.str_attr(attr::TYPE) == Some("error")
        && matches!(node.str_attr(attr::HARNESS), Some("codex" | "claude-code" | "acp" | "opencode" | "omp2"))
    {
        let detail = node.text.trim();
        return (!detail.is_empty()).then(|| row(node, "system", format!("Session error: {detail}")));
    }
    if node.str_attr(attr::HARNESS) != Some("omp") { return None }
    let field = match node.str_attr(attr::TYPE)? {
        "prompt_error" | "notice" => "message",
        "command_output" => "text",
        "open_url" => "url",
        _ => return None,
    };
    let raw = if node.text.is_empty() { node.str_attr(attr::RAW)? } else { &node.text };
    let data: Value = serde_json::from_str(raw).ok()?;
    let text = data.get(field)?.as_str()?.trim();
    (!text.is_empty()).then(|| row(node, "system", text))
}

#[cfg(test)]
mod tests {
    use super::*;
    use omgui_core::{DomWriter, Draft, MemorySink, Value as Attr};
    use omgui_harness::omp::{mapper::{Input, Mapper}, rpc::Incoming};
    use serde_json::json;

    #[test]
    fn distinguishes_irc_by_source_not_by_message_text() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let text = "[pool Team → Team-1]\n\n[Team#1] Inspect the project";
        let irc = w.insert(root, ElementKind::Message, [(attr::ROLE, "system"), (attr::BY, "irc")], text).unwrap();
        let notice = w.insert(root, ElementKind::Message, [(attr::ROLE, Role::System)], text).unwrap();
        let pings = "Jam board pings:\n- #main p1 @worker mentioned you: Build finished";
        let jam = w.insert(root, ElementKind::Message, [(attr::ROLE, "user"), (attr::BY, "jam")], pings).unwrap();
        let delegate = w.insert(root, ElementKind::Message, [(attr::ROLE, "user"), (attr::BY, "delegate")], "Child finished").unwrap();
        assert_eq!(sink.with_dom(project)["messages"], json!([
            {"id":irc.to_string(), "role":"irc", "text":text},
            {"id":notice.to_string(), "role":"system", "text":text},
            {"id":jam.to_string(), "role":"jam", "text":pings},
            {"id":delegate.to_string(), "role":"system", "text":"Child finished"}
        ]));
    }

    #[test]
    fn root_jobs_take_their_place_inside_a_long_running_turn() {
        let sink = MemorySink::new();
        let at = |ts| DomWriter::new(&sink).at(ts);
        let root = at(1).insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = at(2).insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
        let start = at(3).insert(turn, ElementKind::Message, [(attr::ROLE, Role::Assistant)], "Starting workers").unwrap();
        let worker = at(4).insert(root, ElementKind::Job, [(attr::KIND, Attr::from("subagent")), (attr::TITLE, "worker".into()), (attr::STATUS, JobStatus::Running.into())], "").unwrap();
        let question = at(5).insert(turn, ElementKind::Message, [(attr::ROLE, Role::User)], "Are you there?").unwrap();
        let reply = at(6).insert(turn, ElementKind::Message, [(attr::ROLE, Role::Assistant)], "Yes").unwrap();
        let ids: Vec<_> = sink.with_dom(project)["messages"].as_array().unwrap().iter().map(|row| row["id"].clone()).collect();
        assert_eq!(ids, [start, worker, question, reply].map(|id| json!(id.to_string())));
        let preview = sink.with_dom(preview);
        assert!(preview.as_array().unwrap().iter().map(|row| &row["id"]).eq(&ids));
    }

    #[test]
    fn exposes_reported_harness_failures_but_not_unrelated_extensions() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "codex".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Error)], "").unwrap();
        let failure = w.ext(turn, "codex", "error", "Quota exceeded; try again tomorrow").unwrap();
        w.ext(turn, "codex", "debug", "private frame").unwrap();
        w.ext(turn, "codex", "error", "  ").unwrap();
        assert_eq!(sink.with_dom(project)["messages"], json!([
            {"id":failure.to_string(), "role":"system", "text":"Session error: Quota exceeded; try again tomorrow"}
        ]));
    }

    #[test]
    fn activity_chat_anchor_names_each_recorded_compaction_summary() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let first = w.insert(root, ElementKind::Compaction, std::iter::empty::<(&str, Attr)>(), "First summary").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Done)], "").unwrap();
        let message = w.insert(turn, ElementKind::Message, [(attr::ROLE, Role::User)], "Continue").unwrap();
        w.insert(root, ElementKind::Compaction, std::iter::empty::<(&str, Attr)>(), " ").unwrap();
        let second = w.insert(root, ElementKind::Compaction, std::iter::empty::<(&str, Attr)>(), "Second summary").unwrap();
        assert_eq!(sink.with_dom(project)["messages"], json!([
            {"id": message.to_string(), "role": "user", "text": "Continue"},
        ]));
        assert_eq!(sink.with_dom(preview), sink.with_dom(project)["messages"]);
        assert_eq!(sink.with_dom(project_local_chat)["messages"], json!([
            {"id": first.to_string(), "role": "system", "text": "Context compacted\n\nFirst summary"},
            {"id": message.to_string(), "role": "user", "text": "Continue"},
            {"id": second.to_string(), "role": "system", "text": "Context compacted\n\nSecond summary"},
        ]));
    }

    #[test]
    fn projects_journal_order_and_in_place_stream_updates() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
        let user = w.insert(turn, ElementKind::Message, [(attr::ROLE, Role::User)], "Check the result").unwrap();
        let thought = w.insert(turn, ElementKind::Message, [(attr::ROLE, "assistant"), (attr::KIND, "thinking")], "I should inspect it.").unwrap();
        let call = w.insert(turn, ElementKind::Call, [(attr::TOOL, "bash"), (attr::STATUS, "error")], "").unwrap();
        w.insert(call, ElementKind::Input, [(attr::FORMAT, "text")], "inspect").unwrap();
        w.insert(call, ElementKind::Result, [(attr::IS_ERROR, true)], "permission denied").unwrap();
        w.insert(turn, ElementKind::Job, [(attr::KIND, Attr::from("shell")), (attr::CALL, call.into())], "permission denied").unwrap();
        let assistant = w.insert(turn, ElementKind::Message, [(attr::ROLE, "assistant"), (attr::STATUS, "streaming")], "").unwrap();
        // A notice inserted at index zero must precede the conversation even with a later ID.
        let mut notice = Draft::insert(root, ElementKind::Message, [(attr::ROLE, Role::System)], "Restored session");
        if let Draft::Insert { index, .. } = &mut notice { *index = Some(0); }
        let notice = w.commit(notice).unwrap();
        let before = sink.with_dom(project);
        assert_eq!(before, json!({
            "messages": [
                {"id":notice.to_string(), "role":"system", "text":"Restored session"},
                {"id":user.to_string(), "role":"user", "text":"Check the result"},
                {"id":thought.to_string(), "role":"reasoning", "text":"I should inspect it.",
                    "activity":{"kind":"thought","label":"Thought","status":null,"durationMs":null}},
                {"id":call.to_string(), "role":"tool", "text":"bash\n\nInput:\ninspect\n\nError:\npermission denied",
                    "activity":{"kind":"command","label":"Ran inspect","status":"error","durationMs":null,
                                "preview":{"kind":"command","input":"inspect","output":"permission denied"}}},
            ],
            "status": "Running", "working": true, "decisions": [],
        }));

        w.append(assistant, "Partial ").unwrap();
        w.append(assistant, "answer\n").unwrap();
        let live = sink.with_dom(project);
        assert_eq!(live["messages"][4], json!({"id":assistant.to_string(), "role":"assistant", "text":"Partial answer\n"}));

        w.set(assistant, attr::STATUS, MessageStatus::Error).unwrap();
        w.set(turn, attr::STATUS, TurnStatus::Error).unwrap();
        let error = w.ext(root, "omp", "prompt_error", r#"{"message":"Provider rejected the request","provider":"internal detail"}"#).unwrap();
        w.ext(root, "omp", "commands", r#"{"commands":["hidden"]}"#).unwrap();
        let finished = sink.with_dom(project);
        assert_eq!(finished["status"], "Error");
        assert_eq!(finished["working"], false);
        assert_eq!(finished["messages"][4], json!({"id":assistant.to_string(), "role":"assistant", "text":"Partial answer\n\n\nFailed"}));
        assert_eq!(&finished["messages"].as_array().unwrap()[5..], &[json!({"id":error.to_string(), "role":"system", "text":"Provider rejected the request"})]);
    }

    #[test]
    fn activity_summary_uses_journal_status_and_timing_not_payload_text() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
        let read = w.insert(turn, ElementKind::Call, [(attr::TOOL, "read")], "").unwrap();
        w.set(read, attr::STARTED, 20i64).unwrap();
        w.set(read, attr::STATUS, CallStatus::Running).unwrap();
        w.insert(read, ElementKind::Result, [(attr::IS_ERROR, false)], "Error:\n[interrupted]").unwrap();
        let command = w.insert(turn, ElementKind::Call, [(attr::TOOL, "bash")], "").unwrap();
        w.insert(command, ElementKind::Input, [(attr::FORMAT, "json")], r#"{"cmd":"wc -l orchard.txt\npwd"}"#).unwrap();
        w.insert(command, ElementKind::Result, [(attr::IS_ERROR, true)], "").unwrap();
        let live = sink.with_dom(project);
        assert_eq!(live["messages"][0]["activity"], json!({"kind":"file","label":"Read 1 file","status":"running","durationMs":null}));
        assert_eq!(live["messages"][1]["activity"], json!({
            "kind":"command","label":"Ran wc -l orchard.txt","status":"error","durationMs":null,
            "preview":{"kind":"command","input":"wc -l orchard.txt\npwd","output":""}
        }));
        w.set(read, attr::ENDED, 24i64).unwrap();
        w.set(read, attr::STATUS, CallStatus::Done).unwrap();
        let done = sink.with_dom(project);
        assert_eq!(done["messages"][0]["activity"], json!({"kind":"file","label":"Read 1 file","status":"done","durationMs":4}));
        assert_eq!(done["messages"][0]["text"], "read\n\nResult:\nError:\n[interrupted]");
    }

    #[test]
    fn omp_task_batch_labels_the_call_and_keeps_same_type_jobs_separate() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Done)], "").unwrap();
        let call = w.insert(turn, ElementKind::Call, [(attr::TOOL, Attr::from("task")), (attr::STATUS, CallStatus::Done.into())], "").unwrap();
        let input = r#"{"agent":"builder","tasks":[{"id":"build-a","task":"Build A"},{"id":"build-b","task":"Build B"}]}"#;
        w.insert(call, ElementKind::Input, [(attr::FORMAT, "json")], input).unwrap();
        w.insert(call, ElementKind::Result, [(attr::IS_ERROR, false)], "Batch finished.").unwrap();
        let [first, second] = [("build-a", JobStatus::Done), ("build-b", JobStatus::Error)].map(|(id, status)| {
            w.insert(turn, ElementKind::Job, [
                (attr::KIND, Attr::from(JobKind::Subagent)), (attr::CALL, call.into()), (attr::ID, id.into()),
                (attr::AGENT, "builder".into()), (attr::STATUS, status.into()),
            ], "").unwrap()
        });
        assert_eq!(sink.with_dom(project)["messages"], json!([
            {"id":call.to_string(), "role":"tool", "text":format!("task\n\nInput:\n{input}\n\nResult:\nBatch finished."),
                "activity":{"kind":"agent","label":"Ran 1 agent call","status":"done","durationMs":null}},
            {"id":first.to_string(), "role":"tool", "text":"builder",
                "activity":{"kind":"agent","label":"Agent: builder","status":"done","durationMs":null}},
            {"id":second.to_string(), "role":"tool", "text":"builder · Failed",
                "activity":{"kind":"agent","label":"Agent: builder","status":"error","durationMs":null}},
        ]));

        w.set(call, attr::TITLE, "Build modules").unwrap();
        assert_eq!(sink.with_dom(project)["messages"][0]["activity"]["label"], "Ran Build modules");
    }

    fn omp_preview_fixture() -> (MemorySink, Mapper) {
        let sink = MemorySink::new();
        let root = DomWriter::new(&sink).at(1).insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        (sink, Mapper::new(root))
    }

    fn omp_frame(sink: &MemorySink, mapper: &mut Mapper, at: i64, frame: Value) -> Value {
        mapper.apply(Input::Frame(Incoming::from_json(frame)), &DomWriter::new(sink).at(at)).unwrap();
        sink.with_dom(project)
    }

    #[test]
    fn projects_updates_from_both_omp_command_wire_shapes() {
        let (sink, mut mapper) = omp_preview_fixture();
        let commands = |harness| sink.with_dom(|dom| project_commands(dom, harness));
        let first = json!([
            {"name":"skill:Docs/write","description":"Write docs","aliases":["Write","write-docs"]},
            {"name":"resume"}, {"name":"branch"}
        ]);
        omp_frame(&sink, &mut mapper, 2, json!({"type":"available_commands_update","commands":first}));
        assert_eq!(commands(Some(HARNESS)), Some(first));
        assert_eq!(commands(None), None, "history is not a live command source");
        assert_eq!(commands(Some("acp")), None);

        omp_frame(&sink, &mut mapper, 3, json!({"type":"available_commands_update","availableCommands":[
            {"name":"/MiXeD","description":7,"aliases":["Raw",7],"internal":true},
            {"aliases":["alias-without-a-name"]}
        ]}));
        assert_eq!(commands(Some(HARNESS)), Some(json!([{"name":"/MiXeD","aliases":["Raw"]}])));
        omp_frame(&sink, &mut mapper, 4, json!({"type":"available_commands_update","availableCommands":[{"name":"new"}]}));
        assert_eq!(commands(Some(HARNESS)), Some(json!([{"name":"new"}])));
        omp_frame(&sink, &mut mapper, 5, json!({"type":"available_commands_update","availableCommands":[]}));
        assert_eq!(commands(Some(HARNESS)), Some(json!([])));
    }

    #[test]
    fn does_not_project_stale_or_foreign_omp_command_advertisements() {
        let (sink, mut mapper) = omp_preview_fixture();
        let writer = DomWriter::new(&sink);
        let commands = || sink.with_dom(|dom| project_commands(dom, Some(HARNESS)));
        let frame = json!({"type":"available_commands_update","commands":[{"name":"old"}]});
        omp_frame(&sink, &mut mapper, 2, frame.clone());
        assert_eq!(commands(), Some(json!([{"name":"old"}])));

        let (root, since) = sink.with_dom(|dom| (dom.root().unwrap().id, dom.next_id()));
        writer.set(root, COMMANDS_SINCE, since).unwrap();
        assert_eq!(commands(), None, "a rebound session must advertise again");
        omp_frame(&sink, &mut Mapper::new(root), 3, frame);
        assert_eq!(commands(), Some(json!([{"name":"old"}])));

        use omgui_harness::omp::mapper::COMMANDS;
        writer.ext(root, "acp", COMMANDS, json!({"commands":[{"name":"foreign"}]})).unwrap();
        assert_eq!(commands(), None, "a foreign update cannot revive the prior list");
        writer.ext(root, HARNESS, COMMANDS, "{not json").unwrap();
        assert_eq!(commands(), None, "a malformed update invalidates the inventory");
        writer.set(root, attr::HARNESS, "acp").unwrap();
        writer.ext(root, HARNESS, COMMANDS, json!({"commands":[{"name":"wrong-root"}]})).unwrap();
        assert_eq!(commands(), None);
    }

    fn acp_commands_fixture(harness: &str) -> (MemorySink, NodeId) {
        let sink = MemorySink::new();
        let writer = DomWriter::new(&sink);
        let root = writer.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, harness.into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        (sink, root)
    }

    #[test]
    fn projects_commands_advertised_by_an_acp_session() {
        // Antigravity roots keep their own HARNESS while the ACP mapper stamps the advertisements.
        for harness in ["acp", "antigravity"] {
            let (sink, root) = acp_commands_fixture(harness);
            let writer = DomWriter::new(&sink);
            let commands = |binding: &str| sink.with_dom(|dom| project_commands(dom, Some(binding)));
            assert_eq!(commands("antigravity"), None, "{harness}: nothing is advertised yet");

            writer.ext(root, "acp", "available_commands_update", json!({"availableCommands":[
                {"name":"modern-web-guidance","description":"Modern web guidance","input":{"hint":"url"}},
                {"name":"chrome-extensions"},
                {"description":"an advertisement without a name"}
            ]})).unwrap();
            assert_eq!(commands("antigravity"), Some(json!([
                {"name":"modern-web-guidance","description":"Modern web guidance"},
                {"name":"chrome-extensions"}
            ])), "{harness}");
            assert_eq!(commands("acp"), commands("antigravity"), "{harness}");
            assert_eq!(sink.with_dom(|dom| project_commands(dom, None)), None, "{harness}: history is not a live command source");

            writer.ext(root, "acp", "available_commands_update", json!({"availableCommands":[{"name":"chrome-extensions"}]})).unwrap();
            assert_eq!(commands("antigravity"), Some(json!([{"name":"chrome-extensions"}])), "{harness}: a later update replaces the list");
            writer.ext(root, "acp", "available_commands_update", json!({"availableCommands":[]})).unwrap();
            assert_eq!(commands("antigravity"), Some(json!([])), "{harness}: an empty advertisement clears the list");
            writer.ext(root, "acp", "available_commands_update", "{not json").unwrap();
            assert_eq!(commands("antigravity"), None, "{harness}: a malformed update invalidates the inventory");
        }

        let (sink, root) = acp_commands_fixture("claude");
        let writer = DomWriter::new(&sink);
        writer.ext(root, "acp", "available_commands_update", json!({"availableCommands":[{"name":"resume"}]})).unwrap();
        assert_eq!(sink.with_dom(|dom| project_commands(dom, Some("claude"))), None, "a protocol without ACP advertisements reads nothing");
    }

    fn tool_block(index: u32, kind: &str, fields: Value) -> Value {
        let mut event = fields;
        event["type"] = kind.into();
        event["contentIndex"] = index.into();
        json!({"type":"message_update","messageId":"m1","message":{"role":"assistant"},"assistantMessageEvent":event})
    }

    #[test]
    fn omp_live_preview_streams_command_snapshots_on_the_call_and_settles_with_real_duration() {
        let (sink, mut mapper) = omp_preview_fixture();
        let mut frame = |at, value| omp_frame(&sink, &mut mapper, at, value);
        let pending = frame(10, tool_block(0, "toolcall_start", json!({
            "block":{"id":"cmd","name":"bash","arguments":{},"type":"toolCall"}
        })));
        let id = &pending["messages"][0]["id"];
        let started = frame(250, json!({
            "type":"tool_execution_start","toolCallId":"cmd","toolName":"bash","args":{"command":"printf 'one\\ntwo\\n'"}
        }));
        assert_eq!(&started["messages"][0]["id"], id);
        assert_eq!(started["messages"][0]["activity"], json!({
            "kind":"command","label":"Ran printf 'one\\ntwo\\n'","status":"running","durationMs":null,
            "preview":{"kind":"command","input":"printf 'one\\ntwo\\n'","output":"","startedAt":250}
        }));
        for (at, output) in [(400, "one\n"), (900, "one\ntwo\n")] {
            let tick = frame(at, json!({"type":"tool_execution_update","toolCallId":"cmd","toolName":"bash",
                "partialResult":{"content":[{"type":"text","text":output}]}
            }));
            assert_eq!(tick["messages"].as_array().unwrap().len(), 1);
            assert_eq!(tick["messages"][0]["activity"]["preview"]["output"], output);
            assert_eq!(tick["messages"][0]["activity"]["preview"]["startedAt"], 250);
        }
        let finished = frame(1_250, json!({"type":"tool_execution_end","toolCallId":"cmd","toolName":"bash",
            "result":{"content":[{"type":"text","text":"two\n"}]}
        }));
        assert_eq!(&finished["messages"][0]["id"], id);
        assert_eq!(finished["messages"][0]["activity"]["durationMs"], 1_000);
        assert_eq!(finished["messages"][0]["activity"]["status"], "done");
        assert_eq!(finished["messages"][0]["activity"]["preview"]["output"], "two\n");
    }

    fn omp_bash_approval(sink: &MemorySink, mapper: &mut Mapper) -> Value {
        omp_frame(sink, mapper, 100, json!({
            "type":"tool_execution_start","toolCallId":"cmd","toolName":"bash","args":{"command":"pwd"}
        }));
        omp_frame(sink, mapper, 120, json!({
            "type":"extension_ui_request","id":"approval","method":"select",
            "title":"Allow tool: bash\nArguments: {\"command\":\"pwd\"}",
            "options":["Approve Once","Deny"]
        }))
    }

    fn answer_omp_approval(sink: &MemorySink, mapper: &mut Mapper, waiting: &Value, choice: &str, by: &str) -> Value {
        let id = NodeId(waiting["decisions"][0]["id"].as_str().unwrap().parse().unwrap());
        let reply = omgui_contracts_harness::Answer { values: vec![choice.into()], by: by.into(), reason: None };
        mapper.answer(id, &reply, &DomWriter::new(sink).at(200)).unwrap();
        sink.with_dom(project)
    }

    #[test]
    fn omp_approval_waits_without_an_execution_clock_and_denial_survives_tool_end() {
        const OWNER_NODE: &str = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        for (by, display) in [("reviewer", "reviewer"), (OWNER_NODE, "the session owner")] {
            let (sink, mut mapper) = omp_preview_fixture();
            let root = sink.with_dom(|dom| dom.root().unwrap().id);
            DomWriter::new(&sink).at(1).set(root, attr::NODE, OWNER_NODE).unwrap();
            let waiting = omp_bash_approval(&sink, &mut mapper);
            assert_eq!(waiting["messages"][0]["activity"], json!({
                "kind":"command","label":"Command: pwd","status":"awaiting-approval","durationMs":null,
                "preview":{"kind":"command","input":"pwd","output":""}
            }));
            assert!(waiting.get("composerActivity").is_none());

            let denied = answer_omp_approval(&sink, &mut mapper, &waiting, answer::DENY, by);
            assert_eq!(denied["decisions"], json!([]));
            assert!(denied.get("composerActivity").is_none());
            assert_eq!(denied["messages"][0]["id"], waiting["messages"][0]["id"]);
            assert_eq!(denied["messages"][0]["activity"], json!({
                "kind":"command","label":"Command: pwd","status":"denied","durationMs":null
            }));
            let detail = denied["messages"][0]["text"].as_str().unwrap();
            assert!(detail.ends_with(format!("Denied by {display} — not run").as_str()));
            assert!(!detail.contains(OWNER_NODE));

            let settled = omp_frame(&sink, &mut mapper, 450, json!({
                "type":"tool_execution_end","toolCallId":"cmd","isError":true,
                "result":{"content":[{"type":"text","text":"The tool call was rejected."}]}
            }));
            assert_eq!(settled["messages"], denied["messages"]);
        }
    }

    #[test]
    fn omp_allowed_command_projects_its_actual_output_and_timing() {
        let (sink, mut mapper) = omp_preview_fixture();
        let waiting = omp_bash_approval(&sink, &mut mapper);
        let allowed = answer_omp_approval(&sink, &mut mapper, &waiting, answer::ALLOW_ONCE, "reviewer");
        assert_eq!(allowed["messages"][0]["activity"]["status"], "running");
        let settled = omp_frame(&sink, &mut mapper, 450, json!({
            "type":"tool_execution_end","toolCallId":"cmd",
            "result":{"content":[{"type":"text","text":"/workspace\n"}]}
        }));
        assert_eq!(settled["messages"][0]["activity"], json!({
            "kind":"command","label":"Ran pwd","status":"done","durationMs":350,
            "preview":{"kind":"command","input":"pwd","output":"/workspace\n","startedAt":100}
        }));
    }

    #[test]
    fn latest_linked_approval_and_not_tool_text_determines_which_call_was_denied() {
        let (sink, _) = omp_preview_fixture();
        let root = sink.with_dom(|dom| dom.root().unwrap().id);
        let w = DomWriter::new(&sink).at(1);
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
        let make_call = || {
            let call = w.insert(turn, ElementKind::Call, [
                (attr::TOOL, Attr::from("bash")), (attr::STATUS, CallStatus::Running.into()), (attr::STARTED, 20i64.into()),
            ], "").unwrap();
            w.insert(call, ElementKind::Input, [(attr::FORMAT, "text")], "cat notes.txt").unwrap();
            call
        };
        let approved = make_call();
        let unassociated = make_call();
        let denied_attrs = [
            (attr::KIND, Attr::from(DecisionKind::Approval)), (attr::STATUS, DecisionStatus::Answered.into()),
            (attr::ANSWER, vec![answer::DENY.to_owned()].into()), (attr::TITLE, "Allow tool: bash".into()),
        ];
        w.insert(turn, ElementKind::Decision, denied_attrs.clone().into_iter().chain([(attr::CALL, approved.into())]), "").unwrap();
        w.insert(turn, ElementKind::Decision, denied_attrs, "").unwrap();
        let latest = w.insert(approved, ElementKind::Decision, [
            (attr::KIND, Attr::from(DecisionKind::Approval)), (attr::STATUS, DecisionStatus::Waiting.into()),
        ], "").unwrap();
        let waiting = sink.with_dom(project);
        assert_eq!(waiting["messages"][0]["activity"]["status"], "awaiting-approval");
        assert_eq!(waiting["messages"][1]["activity"]["status"], "running");

        w.at(25).answer(latest, vec![answer::ALLOW_ONCE.to_owned()], "reviewer", None).unwrap();
        for call in [approved, unassociated] {
            w.at(50).close(call, CallStatus::Error).unwrap();
            w.insert(call, ElementKind::Result, [(attr::IS_ERROR, true)], "permission denied").unwrap();
        }
        let failed = sink.with_dom(project);
        for (index, call) in [approved, unassociated].into_iter().enumerate() {
            let row = &failed["messages"][index];
            assert_eq!(row["id"], call.to_string());
            assert_eq!(row["activity"], json!({
                "kind":"command","label":"Ran cat notes.txt","status":"error","durationMs":30,
                "preview":{"kind":"command","input":"cat notes.txt","output":"permission denied","startedAt":20}
            }));
        }
    }

    #[test]
    fn omp_ambiguous_approval_keeps_unconfirmed_calls_neutral() {
        let (sink, mut mapper) = omp_preview_fixture();
        omp_frame(&sink, &mut mapper, 80, json!({
            "type":"tool_execution_start","toolCallId":"confirmed","toolName":"bash","args":{"command":"pwd -P"}
        }));
        let waiting = omp_bash_approval(&sink, &mut mapper);
        assert_eq!(waiting["decisions"].as_array().unwrap().len(), 1);
        assert!(waiting.get("composerActivity").is_none());
        for (index, command) in ["pwd -P", "pwd"].into_iter().enumerate() {
            assert_eq!(waiting["messages"][index]["activity"], json!({
                "kind":"command","label":format!("Command: {command}"),"status":"pending","durationMs":null,
                "preview":{"kind":"command","input":command,"output":""}
            }));
        }
        answer_omp_approval(&sink, &mut mapper, &waiting, answer::DENY, "reviewer");
        let failed = omp_frame(&sink, &mut mapper, 250, json!({
            "type":"tool_execution_end","toolCallId":"cmd","isError":true,
            "result":{"content":[{"type":"text","text":"The tool call was rejected."}]}
        }));
        assert_eq!(failed["messages"][1]["activity"], json!({
            "kind":"command","label":"Command: pwd","status":"error","durationMs":null,
            "preview":{"kind":"command","input":"pwd","output":""}
        }));
        assert!(!failed["messages"][1]["text"].as_str().unwrap().contains("reviewer"));
        let ran = omp_frame(&sink, &mut mapper, 400, json!({
            "type":"tool_execution_update","toolCallId":"confirmed","toolName":"bash",
            "partialResult":{"content":[{"type":"text","text":"/work\n"}]}
        }));
        assert_eq!(ran["messages"][0]["activity"], json!({
            "kind":"command","label":"Ran pwd -P","status":"running","durationMs":null,
            "preview":{"kind":"command","input":"pwd -P","output":"/work\n","startedAt":80}
        }));
    }

    #[test]
    fn omp2_cancelled_command_without_start_time_keeps_recorded_output() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let session = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp2".into()),
            (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(session, ElementKind::Turn, [(attr::STATUS, TurnStatus::Cancelled)], "").unwrap();
        let call = w.insert(turn, ElementKind::Call, [
            (attr::TOOL, Attr::from("bash")), (attr::STATUS, CallStatus::Cancelled.into()),
        ], "").unwrap();
        w.insert(call, ElementKind::Input, [(attr::FORMAT, "text")], "printf ok").unwrap();
        w.insert(call, ElementKind::Result, [(attr::IS_ERROR, false)], "ok").unwrap();
        assert_eq!(sink.with_dom(project)["messages"][0]["activity"], json!({
            "kind":"command","label":"Ran printf ok","status":"cancelled","durationMs":null,
            "preview":{"kind":"command","input":"printf ok","output":"ok"}
        }));
    }

    #[test]
    fn omp_interruption_before_approval_or_execution_does_not_claim_commands_ran() {
        let (sink, mut mapper) = omp_preview_fixture();
        omp_bash_approval(&sink, &mut mapper);
        omp_frame(&sink, &mut mapper, 130, tool_block(0, "toolcall_start", json!({
            "block":{"id":"unfinished","name":"bash","arguments":{},"type":"toolCall"}
        })));
        let pending = omp_frame(&sink, &mut mapper, 140, tool_block(0, "toolcall_delta", json!({
            "delta":"{\"command\":\"p"
        })));
        assert_eq!(pending["messages"][1]["activity"], json!({
            "kind":"command","label":"Command: p","status":"pending","durationMs":null,
            "preview":{"kind":"command","input":"p","output":""}
        }));

        let cancelled = omp_frame(&sink, &mut mapper, 150, json!({
            "type":"prompt_result","agentInvoked":true,"status":"aborted"
        }));
        assert_eq!(cancelled["decisions"], json!([]));
        for (index, command) in ["pwd", "p"].into_iter().enumerate() {
            assert_eq!(cancelled["messages"][index]["activity"], json!({
                "kind":"command","label":format!("Command: {command}"),"status":"cancelled","durationMs":null,
                "preview":{"kind":"command","input":command,"output":""}
            }));
        }
    }

    #[test]
    fn omp_live_preview_decodes_incomplete_write_arguments_without_starting_the_clock() {
        let (sink, mut mapper) = omp_preview_fixture();
        let mut frame = |at, value| omp_frame(&sink, &mut mapper, at, value);
        frame(10, tool_block(0, "toolcall_start", json!({
            "partial":{"content":[{"id":"write","name":"write","arguments":{},"type":"toolCall"}]}
        })));
        let pending = frame(20, tool_block(0, "toolcall_delta", json!({
            "delta":r#"{"path":"notes.txt","content":"draft\uD83D"#
        })));
        assert_eq!(pending["messages"][0]["activity"], json!({
            "kind":"file","label":"Wrote notes.txt","status":"pending","durationMs":null,
            "preview":{"kind":"write","input":"draft","output":"","path":"notes.txt"}
        }));
        let next = frame(30, tool_block(0, "toolcall_delta", json!({"delta":r#"\uDE80\nrow"#})));
        assert_eq!(next["messages"][0]["activity"]["preview"]["input"], "draft🚀\nrow");
        let finalized = frame(40, tool_block(0, "toolcall_end", json!({
            "toolCall":{"id":"write","name":"write","arguments":{"path":"notes.txt","content":"ready 🚀\n"},"type":"toolCall"}
        })));
        assert_eq!(finalized["messages"][0]["activity"]["preview"]["input"], "ready 🚀\n");
        assert!(finalized["messages"][0]["activity"]["preview"].get("startedAt").is_none());
        frame(80, json!({"type":"tool_execution_start","toolCallId":"write","toolName":"write",
            "intent":"Save the notes","args":{"path":"notes.txt","content":"ready 🚀\n"}
        }));
        let writing = frame(90, json!({"type":"tool_execution_update","toolCallId":"write","toolName":"write",
            "partialResult":{"content":[{"type":"text","text":"Writing 11 bytes to notes.txt..."}]}
        }));
        assert_eq!(writing["messages"][0]["activity"]["label"], "Wrote Save the notes");
        assert_eq!(&writing["messages"][0]["id"], &pending["messages"][0]["id"]);
        assert_eq!(writing["messages"][0]["activity"]["preview"], json!({
            "kind":"write","input":"ready 🚀\n","output":"Writing 11 bytes to notes.txt...","path":"notes.txt","startedAt":80
        }));
    }

    #[test]
    fn omp_live_preview_shows_edit_diff_frames_and_stops_abandoned_pending_calls() {
        let (sink, mut mapper) = omp_preview_fixture();
        let mut frame = |at, value| omp_frame(&sink, &mut mapper, at, value);
        frame(10, tool_block(0, "toolcall_start", json!({
            "block":{"id":"edit","name":"edit","arguments":{},"type":"toolCall","customWireName":"apply_patch"}
        })));
        let input = "[notes.txt#ABCD]\nPUT 1.=1:\n+new\n";
        frame(20, tool_block(0, "toolcall_delta", json!({"delta":input})));
        let updating = frame(25, json!({"type":"tool_stream_update","toolCallId":"edit","toolName":"edit",
            "update":{"streaming":true,"files":[{"path":"notes.txt","diff":"-old\n+new"}]}
        }));
        assert_eq!(updating["messages"][0]["activity"]["preview"], json!({
            "kind":"edit","input":input,"output":"-old\n+new","path":"notes.txt"
        }));
        frame(30, tool_block(0, "toolcall_end", json!({
            "toolCall":{"id":"edit","name":"edit","arguments":{"input":input},"type":"toolCall"}
        })));
        frame(40, json!({"type":"tool_execution_start","toolCallId":"edit","toolName":"edit","args":{"input":input}}));
        let result = frame(50, json!({"type":"tool_execution_end","toolCallId":"edit","toolName":"edit",
            "result":{"content":[{"type":"text","text":"Patched notes.txt"}],"details":{"diff":"@@ -1 +1 @@\n-old\n+new"}}
        }));
        assert_eq!(result["messages"][0]["activity"]["preview"]["output"], "@@ -1 +1 @@\n-old\n+new");
        assert!(result["messages"][0]["text"].as_str().unwrap().contains("Patched notes.txt"));
        frame(60, tool_block(1, "toolcall_start", json!({
            "block":{"id":"second","name":"edit","arguments":{},"type":"toolCall"}
        })));
        frame(70, tool_block(1, "toolcall_delta", json!({"delta":r#""+different\nline"#})));
        let stopped = frame(80, json!({"type":"prompt_result","agentInvoked":true,"status":"aborted"}));
        assert_eq!(stopped["messages"][1]["activity"]["status"], "cancelled");
        assert_eq!(stopped["messages"][1]["activity"]["durationMs"], Value::Null);
        assert_eq!(stopped["messages"][1]["activity"]["preview"], json!({
            "kind":"edit","input":"+different\nline","output":""
        }));
    }

    #[test]
    fn patch_header_only_names_a_single_target() {
        assert_eq!(single_patch_path("[src/notes#draft.tsx#ABCD]\nPUT >2:\n+new\n[src/notes#draft.tsx#CAFE]"),
            Some("src/notes#draft.tsx"));
        assert_eq!(single_patch_path("--- a/src/old.ts\n+++ /dev/null\n@@ -1 +0,0 @@\n-old"), Some("src/old.ts"));
        assert_eq!(single_patch_path("*** Add File: src/new.ts\n+new\n[docs/notes.md#ABCD]\nREM"), None);
    }

    #[test]
    fn projects_current_todos_in_dom_order() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "claude-code".into()),
            (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Done)], "").unwrap();
        w.insert(turn, ElementKind::Todo, [(attr::STATE, TodoState::Done)], "Historical todo").unwrap();
        w.insert(root, ElementKind::Todo, [(attr::ORIGIN, "app")], "Application plan").unwrap();
        assert!(sink.with_dom(project).get("todos").is_none());

        w.insert(turn, ElementKind::Todo, [(attr::TODO_SERIES, "task-a")], "Old task revision").unwrap();
        let pending = w.insert(root, ElementKind::Todo, [(attr::ORIGIN, "harness")], "Pending").unwrap();
        let active = w.insert(root, ElementKind::Todo, [
            (attr::ORIGIN, Attr::from("harness")), (attr::STATE, TodoState::InProgress.into()), (attr::PHASE, "Build phase".into()),
        ], "In progress").unwrap();
        let blocked = w.insert(turn, ElementKind::Todo, [
            (attr::TODO_SERIES, Attr::from("task-b")), (attr::STATE, TodoState::Blocked.into()),
        ], "Blocked").unwrap();
        let next = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Done)], "").unwrap();
        let done = w.insert(next, ElementKind::Todo, [
            (attr::TODO_SERIES, Attr::from("task-a")), (attr::STATE, TodoState::Done.into()),
        ], "Revised task").unwrap();
        let cancelled = w.insert(root, ElementKind::Todo, [
            (attr::ORIGIN, Attr::from("harness")), (attr::STATE, TodoState::Cancelled.into()),
        ], "Cancelled").unwrap();

        let view = sink.with_dom(project);
        assert_eq!(view["todos"], json!([
            {"id":blocked.to_string(), "text":"Blocked", "state":"blocked"},
            {"id":pending.to_string(), "text":"Pending", "state":"pending"},
            {"id":active.to_string(), "text":"In progress", "state":"in_progress", "phase":"Build phase"},
            {"id":done.to_string(), "text":"Revised task", "state":"done"},
            {"id":cancelled.to_string(), "text":"Cancelled", "state":"cancelled"},
        ]));
        assert_eq!(view["messages"], json!([]));
    }

    #[test]
    fn composer_activity_tracks_active_turn_signals_without_reusing_history() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
        w.insert(turn, ElementKind::Message, [(attr::ROLE, Role::Assistant)], "Retrying in 5s").unwrap();
        let thought = w.insert(turn, ElementKind::Message, [
            (attr::ROLE, Attr::from(Role::Assistant)), (attr::KIND, "thinking".into()), (attr::STATUS, MessageStatus::Streaming.into()),
        ], "").unwrap();
        w.insert(turn, ElementKind::Call, [(attr::TOOL, "bash"), (attr::STATUS, "pending")], "").unwrap();
        let activity = || sink.with_dom(project)["composerActivity"].clone();
        assert_eq!(activity(), json!({"kind":"thinking"}));

        let tool = w.insert(turn, ElementKind::Call, [(attr::TOOL, "read"), (attr::STATUS, "running")], "").unwrap();
        assert_eq!(activity(), json!({"kind":"tool", "detail":"read"}));

        let retry = w.insert(turn, ElementKind::Message, [
            (attr::ROLE, Attr::from(Role::System)), (attr::BY, "retry".into()), (attr::STATUS, MessageStatus::Streaming.into()),
        ], "Retrying (2/3) in 1s: HTTP 503").unwrap();
        assert_eq!(activity(), json!({"kind":"retry","detail":"(2/3) in 1s: HTTP 503"}));
        w.set(retry, attr::STATUS, MessageStatus::Done).unwrap();
        assert_eq!(activity(), json!({"kind":"tool", "detail":"read"}));
        w.set(tool, attr::STATUS, CallStatus::Error).unwrap();
        assert_eq!(activity(), json!({"kind":"thinking"}));

        w.set(turn, attr::STATUS, TurnStatus::Cancelled).unwrap();
        // An incomplete historical journal can leave a child's status open.
        w.append(thought, "Unfinished thought").unwrap();
        let next = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
        assert!(activity().is_null());

        let retry = w.ext(next, "codex", "retry", "Connection reset\nUnderlying diagnostics").unwrap();
        assert_eq!(activity(), json!({"kind":"retry","detail":"Connection reset"}));
        w.remove(retry).unwrap();
        assert!(activity().is_null());
    }

    #[test]
    fn root_retry_is_visible_until_the_harness_settles_it() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let retry = w.insert(root, ElementKind::Message, [
            (attr::ROLE, Attr::from(Role::System)), (attr::BY, "retry".into()), (attr::STATUS, MessageStatus::Streaming.into()),
        ], "Retrying (1/3) in 1s: Unavailable").unwrap();
        let view = sink.with_dom(project);
        assert_eq!(view["working"], true);
        assert_eq!(view["composerActivity"], json!({"kind":"retry","detail":"(1/3) in 1s: Unavailable"}));

        w.set(retry, attr::STATUS, MessageStatus::Done).unwrap();
        let view = sink.with_dom(project);
        assert_eq!(view["working"], false);
        assert!(view.get("composerActivity").is_none());
    }

    #[test]
    fn historical_images_keep_their_labels_without_exposing_paths() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Done)], "").unwrap();
        let legacy = omgui_contracts_harness::Prompt {
            editor_files: DraftAttachments { images: [(7, "/private/image.png".into())].into(), ..Default::default() },
            ..Default::default()
        };
        let user = w.commit(legacy.journal_message(turn, [(attr::ROLE, Role::User)]).unwrap()).unwrap();
        let literal = w.insert(turn, ElementKind::Message, [(attr::ROLE, Role::User)], "Type [Image #8] literally").unwrap();
        let imported = w.insert(turn, ElementKind::Message, [
            (attr::ROLE, Attr::from(Role::User.as_str())),
            (omgui_core::schema::native_attr::OMP_ENTRY,
                r#"{"message":{"content":[{"type":"image","data":"private"},{"type":"image","url":"https://example.invalid/"}]}}"#.into()),
        ], "").unwrap();
        assert_eq!(sink.with_dom(project)["messages"], json!([
            {"id":user.to_string(), "role":"user", "text":"", "images":[{"key":null,"label":"Image 7"}]},
            {"id":literal.to_string(), "role":"user", "text":"Type [Image #8] literally"},
            {"id":imported.to_string(), "role":"user", "text":"", "images":[{"key":null,"label":"Image 1"},{"key":null,"label":"Image 2"}]},
        ]));
    }

    #[test]
    fn empty_journal_has_no_live_state() {
        assert_eq!(project(&Dom::new()), json!({"messages": [], "status": "", "working": false, "decisions": []}));
    }

    fn tail(messages: Value) -> Value {
        let Value::Array(messages) = messages else { unreachable!() };
        tail_lines(messages, PREVIEW_LINES)
    }

    #[test]
    fn preview_keeps_the_last_five_lines_across_messages_in_reading_order() {
        assert_eq!(tail(json!([
            {"id":"1", "role":"user", "text":"old\r\none\r\ntwo\r\n", "images":[{"key":null, "label":"Image 1"}]},
            {"id":"2", "role":"assistant", "text":"three\n\nfive\n"},
            {"id":"3", "role":"assistant", "text":""},
        ])), json!([
            {"id":"1", "role":"user", "text":"one\ntwo"},
            {"id":"2", "role":"assistant", "text":"three\n\nfive"},
        ]));
        assert_eq!(tail(json!([{"id":"1", "role":"assistant", "text":"old\n1\n2\n3\n4\r\n5\r"}])),
            json!([{"id":"1", "role":"assistant", "text":"1\n2\n3\n4\n5"}]));
        assert_eq!(tail(json!([{"id":"1", "role":"assistant", "text":"\n"}])), json!([{"id":"1", "role":"assistant", "text":""}]));
        assert_eq!(tail(json!([])), json!([]));
    }

    #[test]
    fn preview_labels_textless_activity_and_keeps_tool_disclosures_on_one_line() {
        assert_eq!(tail(json!([
            {"id":"1", "role":"user", "text":"Check the build"},
            {"id":"2", "role":"tool", "text":"", "activity":{"kind":"command", "label":"npm run build", "status":"running", "durationMs":null}},
            {"id":"3", "role":"reasoning", "text":"", "activity":{"kind":"thought", "label":"Thought", "status":null, "durationMs":null}},
        ])), json!([
            {"id":"1", "role":"user", "text":"Check the build"},
            {"id":"2", "role":"tool", "text":"npm run build"},
            {"id":"3", "role":"reasoning", "text":"Thought"},
        ]));
        let search = json!({"id":"search", "role":"tool", "text":"one\ntwo\nthree\nfour\nfive\nsix",
            "activity":{"kind":"search", "label":"Search files", "status":"streaming", "durationMs":null}});
        assert_eq!(tail(json!([{"id":"before", "role":"assistant", "text":"old\nkeep\nthese\nfour\nlines"}, search])),
            json!([{"id":"before", "role":"assistant", "text":"keep\nthese\nfour\nlines"}, search]));
    }

    #[test]
    fn preview_keeps_command_edit_and_write_disclosures_inspectable() {
        let tools: Vec<Value> = [
            json!({"kind":"command", "input":"npm test", "output":"running\nok"}),
            json!({"kind":"edit", "path":"main.ts", "input":"-old\n+new", "output":"Patched main.ts"}),
            json!({"kind":"write", "path":"log.txt", "input":"one\ntwo", "output":"Saved log.txt"}),
        ].into_iter().map(|preview| {
            let kind = preview["kind"].as_str().unwrap().to_owned();
            json!({"id":kind, "role":"tool", "text":format!("{}\n{}", preview["input"].as_str().unwrap(), preview["output"].as_str().unwrap()),
                "activity":{"kind":if kind == "command" { "command" } else { "file" }, "label":kind, "status":"done", "durationMs":10,
                    "fullOutput":{"session":"s", "call":"1"}, "preview":preview}})
        }).collect();
        let mut messages = vec![json!({"id":"before", "role":"assistant", "text":"old\nkeep this"})];
        messages.extend(tools.iter().cloned());
        messages.push(json!({"id":"after", "role":"assistant", "text":"Done"}));
        let mut expected = vec![json!({"id":"before", "role":"assistant", "text":"keep this"})];
        expected.extend(tools.into_iter().map(|mut tool| { tool["text"] = json!(""); tool }));
        expected.push(json!({"id":"after", "role":"assistant", "text":"Done"}));
        assert_eq!(tail(Value::Array(messages)), Value::Array(expected));
    }

    #[test]
    fn preview_carries_only_the_tail_of_a_journal() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("local")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
        let user = w.insert(turn, ElementKind::Message, [(attr::ROLE, Role::User)], "earlier line\n".repeat(200)).unwrap();
        let call = w.insert(turn, ElementKind::Call, [(attr::TOOL, "bash"), (attr::STATUS, "error")], "").unwrap();
        w.insert(call, ElementKind::Input, [(attr::FORMAT, "text")], "inspect").unwrap();
        w.insert(call, ElementKind::Result, [(attr::IS_ERROR, true)], "permission denied").unwrap();
        let answer = w.insert(turn, ElementKind::Message, [(attr::ROLE, "assistant")], "It failed.\r\nRetrying\n").unwrap();
        let (full, preview) = sink.with_dom(|dom| (project(dom), preview(dom)));
        assert_eq!(preview, json!([
            {"id":user.to_string(), "role":"user", "text":"earlier line\nearlier line"},
            {"id":call.to_string(), "role":"tool", "text":"", "activity":{"kind":"command", "label":"Ran inspect", "status":"error", "durationMs":null,
                "preview":{"kind":"command", "input":"inspect", "output":"permission denied"}}},
            {"id":answer.to_string(), "role":"assistant", "text":"It failed.\nRetrying"},
        ]));
        let (full, preview) = (full.to_string().len(), preview.to_string().len());
        eprintln!("transcript payload: full {full} bytes, preview {preview} bytes");
        assert!(preview * 10 < full, "preview {preview} bytes, full transcript {full} bytes");
    }
}
