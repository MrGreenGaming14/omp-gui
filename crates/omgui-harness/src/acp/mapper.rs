use super::HARNESS;
use super::host::Host;
use crate::kit::TurnLedger;
use omgui_contracts::harness::{Answer, Prompt, SessionConfig};
use omgui_core::schema::TEXT;
use omgui_core::{
    CallStatus, DecisionKind, DecisionStatus, Dom, DomWriter, ElementKind as E, MessageKind, MessageStatus, NodeId, Role,
    SessionMode, TodoState, TurnStatus, Value, answer, attr, is_harness_root_todo,
};
use omgui_util::error::{Errc, Error, Result};
use serde::Deserialize;
use serde_json::{Value as Json, json};
use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::Arc;

const X_MODE: &str = "x-acp-mode";
pub(crate) const X_AGENT: &str = "x-acp-agent";
const X_OPTION_IDS: &str = "x-acp-option-ids";
const X_OPTION_KINDS: &str = "x-acp-option-kinds";
const X_OPTION: &str = "x-acp-option";
const X_STOP_REASON: &str = "x-acp-stop-reason";
const X_PRIORITY: &str = "x-acp-priority";

omgui_util::str_enum! { StopReason { EndTurn => "end_turn", MaxTokens => "max_tokens", MaxTurnRequests => "max_turn_requests", Refusal => "refusal", Cancelled => "cancelled" } }
omgui_util::str_enum! { ToolCallStatus { Pending => "pending", InProgress => "in_progress", Completed => "completed", Failed => "failed" } }
omgui_util::str_enum! { PlanStatus { Pending => "pending", InProgress => "in_progress", Completed => "completed" } }
omgui_util::str_enum! { OptionKind { AllowOnce => "allow_once", AllowAlways => "allow_always", RejectOnce => "reject_once", RejectAlways => "reject_always" } }

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct ToolCall {
    tool_call_id: String,
    title: Option<String>,
    name: Option<String>,
    kind: Option<String>,
    status: Option<ToolCallStatus>,
    content: Option<Vec<Json>>,
    raw_input: Option<Json>,
    raw_output: Option<Json>,
}

#[derive(Deserialize)]
struct PlanEntry {
    content: String,
    priority: Option<String>,
    status: PlanStatus,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct PermissionOption {
    option_id: String,
    name: String,
    kind: OptionKind,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct PermissionRequest {
    tool_call: ToolCall,
    options: Vec<PermissionOption>,
}

#[derive(Deserialize)]
#[serde(tag = "sessionUpdate", rename_all = "snake_case")]
enum Update {
    AgentMessageChunk {
        #[serde(default)]
        content: Json,
        #[serde(rename = "messageId")]
        message_id: Option<String>,
    },
    AgentThoughtChunk {
        #[serde(default)]
        content: Json,
        #[serde(rename = "messageId")]
        message_id: Option<String>,
    },
    ToolCall(ToolCall),
    ToolCallUpdate(ToolCall),
    Plan {
        #[serde(default)]
        entries: Vec<PlanEntry>,
    },
    #[serde(rename_all = "camelCase")]
    CurrentModeUpdate { current_mode_id: String },
    #[serde(rename_all = "camelCase")]
    ConfigOptionUpdate { config_options: Json },
    SessionInfoUpdate { title: Option<String> },
    #[serde(other)]
    Other,
}

enum TurnEnd {
    Stop(StopReason),
    Failed(String),
    Closed { shutdown: bool },
}

#[derive(Default)]
struct Turn {
    message: Option<(NodeId, MessageKind, Option<String>)>,
    calls: HashMap<String, Call>,
    prompt: Option<String>,
    interrupted: bool,
}

struct Call {
    node: NodeId,
    input: Option<NodeId>,
    status: CallStatus,
    content: Vec<Json>,
    raw_output: Option<Json>,
}

struct Todo {
    node: NodeId,
    text: String,
    state: TodoState,
    priority: Option<String>,
    legacy: bool,
}

fn respond(id: Json, result: Json) -> Json {
    json!({ "jsonrpc": "2.0", "id": id, "result": result })
}

fn cancelled(id: Json) -> Json {
    respond(id, json!({ "outcome": { "outcome": "cancelled" } }))
}

/// A delegated child's scratch folder, removed when the session closes (or the mapper is dropped).
pub(crate) struct Scratch(PathBuf);

impl Scratch {
    /// A mapper's scratch folder for a delegated child with a private folder.
    fn for_config(config: &SessionConfig) -> Option<Self> {
        let private = config.private_dir.as_ref().filter(|_| config.delegated_access.is_some())?;
        Some(Self(private.join("tmp")))
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

pub struct AcpMapper {
    pub(super) ledger: TurnLedger<String>,
    turn: Turn,
    pub(super) model: Option<String>,
    pub(super) native: Option<String>,
    mode_id: Option<String>,
    pub(super) modes: Vec<String>,
    pub(super) initial_mode: Option<String>,
    pub(super) models: Option<Json>,
    pub(super) config_options: Json,
    todos: Vec<Todo>,
    decisions: HashMap<NodeId, (Json, Vec<PermissionOption>)>,
    replay: bool,
    pub(super) host: Arc<Host>,
    pub(super) scratch: Option<Scratch>,
    /// A delegated child may read the client's files but never write them or run client terminals.
    pub(super) delegated: bool,
}

impl AcpMapper {
    pub(super) fn new(root: NodeId, model: Option<String>, host: Host) -> Self {
        let (ledger, turn, decisions, host) = (TurnLedger::new(root), Turn::default(), HashMap::new(), Arc::new(host));
        Self { ledger, turn, model, native: None, mode_id: None, modes: Vec::new(), initial_mode: None, models: None, config_options: Json::Null, todos: Vec::new(), decisions, replay: false, host, scratch: None, delegated: false }
    }

    /// Keeps a delegated child's scratch folder private to the session; see `Scratch`.
    pub(crate) fn attach_scratch(&mut self, config: &SessionConfig) {
        self.scratch = Scratch::for_config(config);
    }

    pub(crate) fn adopt(&mut self, dom: &Dom) {
        let root = dom.get(self.root());
        self.todos = dom
            .children_of_kind(self.root(), E::Todo)
            .filter(|todo| root.is_some_and(|root| is_harness_root_todo(root, todo)))
            .map(|todo| Todo {
                node: todo.id,
                text: todo.text.clone(),
                state: todo.str_attr(attr::STATE).and_then(TodoState::parse).unwrap_or(TodoState::Pending),
                priority: todo.str_attr(X_PRIORITY).map(str::to_owned),
                legacy: todo.str_attr(attr::ORIGIN).is_none(),
            })
            .collect();
        self.mode_id = root.and_then(|r| r.str_attr(X_MODE)).map(str::to_owned);
    }

    pub(crate) fn root(&self) -> NodeId {
        self.ledger.session
    }

    pub(crate) fn native(&self) -> &str {
        self.native.as_deref().unwrap_or_default()
    }

    pub(crate) fn load(&mut self, native: &str) {
        self.native = Some(native.to_owned());
        self.replay = true;
    }

    pub(crate) fn model_changed(&mut self, w: &DomWriter, model: &str) -> Result<()> {
        if self.model.as_deref() == Some(model) {
            return Ok(());
        }
        self.model = Some(model.to_owned());
        w.set(self.root(), attr::MODEL, model)
    }

    fn config_changed(&mut self, w: &DomWriter, options: Json) -> Result<()> {
        if !options.is_array() {
            return Ok(());
        }
        for (key, category) in [(attr::MODEL, "model"), (attr::EFFORT, "thought_level")] {
            if key == attr::MODEL && self.models.is_some() {
                continue;
            }
            let value = select_option(&options, category).and_then(|o| o["currentValue"].as_str());
            let previous = select_option(&self.config_options, category).and_then(|o| o["currentValue"].as_str());
            if value == previous {
                continue;
            }
            match value {
                Some(value) => w.set(self.root(), key, value)?,
                None => w.clear(self.root(), key)?,
            }
            if key == attr::MODEL {
                self.model = value.map(str::to_owned);
            }
        }
        self.config_options = options;
        Ok(())
    }

    pub(crate) fn mode_id(&self) -> Option<&str> {
        self.mode_id.as_deref()
    }

    pub(crate) fn mode_changed(&mut self, w: &DomWriter, mode_id: &str) -> Result<()> {
        if self.mode_id.as_deref() == Some(mode_id) {
            return Ok(());
        }
        self.mode_id = Some(mode_id.to_owned());
        w.set(self.root(), X_MODE, mode_id)?;
        w.set(self.root(), attr::MODE, if mode_id == "plan" { SessionMode::Plan } else { SessionMode::Normal })
    }

    pub(crate) fn native_mode(&self, mode: SessionMode) -> Option<String> {
        let has = |id: &str| self.modes.iter().any(|m| m == id);
        let not_plan = |m: &&String| m.as_str() != "plan";
        match mode {
            SessionMode::Plan => has("plan").then(|| "plan".to_owned()),
            SessionMode::Normal if has("default") => Some("default".to_owned()),
            SessionMode::Normal => self.initial_mode.as_ref().filter(not_plan).or_else(|| self.modes.iter().find(not_plan)).cloned(),
        }
    }

    pub fn prompt(&mut self, w: &DomWriter, id: String, prompt: &Prompt) -> Result<()> {
        let turn = self.ledger.begin(w, prompt)?;
        w.set(turn, attr::STARTED, w.now())?;
        self.turn = Turn { prompt: Some(id), ..Turn::default() };
        Ok(())
    }

    pub(crate) fn response(&mut self, w: &DomWriter, id: &str, result: std::result::Result<&Json, String>) -> Result<Vec<Json>> {
        self.replay = false;
        if self.turn.prompt.as_deref() != Some(id) || self.ledger.turn().is_none() {
            if let Ok(result) = result {
                if result["models"]["currentModelId"].is_string() {
                    self.models = Some(result["models"].clone());
                }
                self.config_changed(w, result["configOptions"].clone())?;
            }
            return Ok(Vec::new());
        }
        let end = match result.map(|r| StopReason::deserialize(&r["stopReason"])) {
            Ok(Ok(reason)) => TurnEnd::Stop(reason),
            Ok(Err(e)) => TurnEnd::Failed(format!("malformed session/prompt response: {e}")),
            Err(message) => TurnEnd::Failed(message),
        };
        self.end_turn(w, end)
    }

    pub(crate) fn interrupt(&mut self, w: &DomWriter) -> Result<Vec<Json>> {
        if self.ledger.turn().is_none() {
            return Ok(Vec::new());
        }
        self.turn.interrupted = true;
        let mut frames = self.cancel_decisions(w)?;
        frames.push(json!({ "jsonrpc": "2.0", "method": "session/cancel", "params": { "sessionId": self.native() } }));
        Ok(frames)
    }

    pub(crate) fn closed(&mut self, w: &DomWriter, shutdown: bool) -> Result<Vec<Json>> {
        let frames = self.end_turn(w, TurnEnd::Closed { shutdown })?;
        self.ledger.close();
        Ok(frames)
    }

    pub(crate) fn session_update(&mut self, w: &DomWriter, params: &Json) -> Result<()> {
        let ours = match (&self.native, params["sessionId"].as_str()) {
            (Some(ours), Some(theirs)) => ours == theirs,
            _ => true,
        };
        match params.get("update") {
            Some(update) if ours && !self.replay => self.update(w, update.clone()),
            _ => Ok(()),
        }
    }

    pub fn answer(&mut self, decision: NodeId, answer: &Answer, w: &DomWriter) -> Result<Json> {
        let (rpc_id, options) = self.decisions.get(&decision).ok_or_else(|| Error::new(Errc::NotFound, format!("unknown decision {decision}")))?;
        let value = answer.values.first().ok_or_else(|| Error::new(Errc::Protocol, "the answer is empty"))?;
        let option = pick_option(options, value).ok_or_else(|| Error::new(Errc::Protocol, format!("`{value}` matches none of the offered options")))?;
        let (rpc_id, option_id, canonical) = (rpc_id.clone(), option.option_id.clone(), canonical(option.kind));
        self.decisions.remove(&decision);
        w.answer(decision, vec![canonical.to_owned()], &answer.by, answer.reason.as_deref())?;
        w.set(decision, X_OPTION, option_id.as_str())?;
        self.ledger.answered(decision);
        if let Some(turn) = self.ledger.turn().filter(|_| self.decisions.is_empty()) {
            w.set(turn.node, attr::STATUS, TurnStatus::Running)?;
        }
        Ok(respond(rpc_id, json!({ "outcome": { "optionId": option_id, "outcome": "selected" } })))
    }

    fn turn_node(&self) -> Option<NodeId> {
        self.ledger.turn().map(|t| t.node)
    }

    fn end_turn(&mut self, w: &DomWriter, end: TurnEnd) -> Result<Vec<Json>> {
        let Some(node) = self.turn_node() else { return Ok(Vec::new()) };
        let turn = std::mem::take(&mut self.turn);
        let cancelled = turn.interrupted || matches!(end, TurnEnd::Stop(StopReason::Cancelled) | TurnEnd::Closed { shutdown: true });
        let (turn_status, message_status) = match &end {
            _ if cancelled => (TurnStatus::Cancelled, MessageStatus::Cancelled),
            TurnEnd::Stop(StopReason::EndTurn) => (TurnStatus::Done, MessageStatus::Done),
            TurnEnd::Stop(_) => (TurnStatus::Error, MessageStatus::Done),
            TurnEnd::Failed(_) | TurnEnd::Closed { .. } => (TurnStatus::Error, MessageStatus::Error),
        };
        if let Some((message, ..)) = turn.message {
            w.set(message, attr::STATUS, message_status)?;
        }
        for call in turn.calls.values().filter(|c| matches!(c.status, CallStatus::Pending | CallStatus::Running)) {
            w.close(call.node, CallStatus::Cancelled)?;
        }
        let frames = self.cancel_decisions(w)?;
        match end {
            TurnEnd::Stop(StopReason::EndTurn) | TurnEnd::Closed { shutdown: true } => {}
            TurnEnd::Stop(reason) => w.set(node, X_STOP_REASON, reason.as_str())?,
            TurnEnd::Failed(message) => w.ext(node, HARNESS, "error", message).map(drop)?,
            TurnEnd::Closed { shutdown: false } => w.ext(node, HARNESS, "error", "the agent exited").map(drop)?,
        }
        self.ledger.end_turn(w, turn_status, |_| {})?;
        Ok(frames)
    }

    fn cancel_decisions(&mut self, w: &DomWriter) -> Result<Vec<Json>> {
        let mut frames = Vec::with_capacity(self.decisions.len());
        for (node, (rpc_id, _)) in self.decisions.drain() {
            w.close(node, DecisionStatus::Cancelled)?;
            self.ledger.answered(node);
            frames.push(cancelled(rpc_id));
        }
        if let Some(turn) = self.ledger.turn().filter(|_| !frames.is_empty()) {
            w.set(turn.node, attr::STATUS, TurnStatus::Running)?;
        }
        Ok(frames)
    }

    fn update(&mut self, w: &DomWriter, mut update: Json) -> Result<()> {
        let kind = update["sessionUpdate"].as_str().unwrap_or("malformed").to_owned();
        let parsed = match Update::deserialize(&update) {
            Ok(parsed) => parsed,
            Err(e) => return self.ext_here(w, &kind, &format!("{e}: {update}")),
        };
        match parsed {
            Update::AgentMessageChunk { content, message_id } => self.chunk(w, MessageKind::Text, &content, message_id, &update),
            Update::AgentThoughtChunk { content, message_id } => self.chunk(w, MessageKind::Thinking, &content, message_id, &update),
            Update::ToolCall(call) | Update::ToolCallUpdate(call) if self.turn_node().is_some() => self.tool_call(w, call).map(drop),
            Update::Plan { entries } => self.plan(w, entries),
            Update::CurrentModeUpdate { current_mode_id } => self.mode_changed(w, &current_mode_id),
            Update::ConfigOptionUpdate { config_options } => self.config_changed(w, config_options),
            Update::SessionInfoUpdate { title: Some(title) } => w.set(self.root(), attr::TITLE, title),
            Update::Other => {
                update.as_object_mut().map(|o| o.remove("sessionUpdate"));
                self.ext_here(w, &kind, &update)
            }
            _ => self.ext_here(w, &kind, &update),
        }
    }

    fn chunk(&mut self, w: &DomWriter, kind: MessageKind, content: &Json, message_id: Option<String>, update: &Json) -> Result<()> {
        let update_kind = update["sessionUpdate"].as_str().unwrap_or_default();
        let Some(text) = content["text"].as_str().filter(|_| content["type"] == "text") else { return self.ext_here(w, update_kind, update) };
        let Some(turn) = self.turn_node() else { return w.ext(self.root(), HARNESS, update_kind, text).map(drop) };
        let open = self.turn.message.as_ref().filter(|(_, k, id)| *k == kind && (message_id.is_none() || id.is_none() || *id == message_id));
        if let Some((node, ..)) = open {
            return w.append(*node, text);
        }
        if let Some((previous, ..)) = self.turn.message.take() {
            w.set(previous, attr::STATUS, MessageStatus::Done)?;
        }
        let mut attrs = vec![(attr::ROLE, Value::from(Role::Assistant)), (attr::STATUS, MessageStatus::Streaming.into())];
        attrs.extend((kind == MessageKind::Thinking).then(|| (attr::KIND, kind.into())));
        attrs.extend(self.model.as_deref().map(|m| (attr::MODEL, m.into())));
        attrs.extend(message_id.as_deref().map(|id| (attr::ID, id.into())));
        let node = w.insert(turn, E::Message, attrs, text)?;
        self.turn.message = Some((node, kind, message_id));
        Ok(())
    }

    fn tool_call(&mut self, w: &DomWriter, fields: ToolCall) -> Result<Option<NodeId>> {
        let Some(turn) = self.turn_node() else { return Ok(None) };
        let id = fields.tool_call_id;
        let tool = fields.name.as_deref().or(fields.kind.as_deref());
        let node = match self.turn.calls.get(&id) {
            Some(call) => {
                if let Some(title) = &fields.title {
                    w.set(call.node, attr::TITLE, title.as_str())?;
                }
                if let Some(tool) = tool {
                    w.set(call.node, attr::TOOL, tool)?;
                }
                call.node
            }
            None => {
                if let Some((message, ..)) = self.turn.message.take() {
                    w.set(message, attr::STATUS, MessageStatus::Done)?;
                }
                let title = fields.title.as_deref().unwrap_or(&id);
                let attrs = [(attr::TOOL, Value::from(tool.unwrap_or("other"))), (attr::CALL_ID, id.as_str().into()), (attr::TITLE, title.into()), (attr::STATUS, CallStatus::Pending.into()), (attr::STARTED, w.now().into())];
                let node = w.insert(turn, E::Call, attrs, "")?;
                self.turn.calls.insert(id.clone(), Call { node, input: None, status: CallStatus::Pending, content: Vec::new(), raw_output: None });
                node
            }
        };
        let Some(call) = self.turn.calls.get_mut(&id) else { return Ok(Some(node)) };
        if let Some(input) = fields.raw_input.filter(|v| !v.is_null()) {
            match call.input {
                Some(existing) => w.set(existing, TEXT, input.to_string())?,
                None => call.input = Some(w.insert(node, E::Input, [(attr::FORMAT, "json")], input.to_string())?),
            }
        }
        if let Some(content) = fields.content {
            call.content = content;
        }
        if let Some(output) = fields.raw_output.filter(|v| !v.is_null()) {
            call.raw_output = Some(output);
        }
        let status = match fields.status {
            None | Some(ToolCallStatus::Pending) => return Ok(Some(node)),
            Some(ToolCallStatus::InProgress) => CallStatus::Running,
            Some(ToolCallStatus::Completed) => CallStatus::Done,
            Some(ToolCallStatus::Failed) => CallStatus::Error,
        };
        if call.status == status || matches!(call.status, CallStatus::Done | CallStatus::Error) {
            return Ok(Some(node));
        }
        call.status = status;
        if status == CallStatus::Running {
            w.set(node, attr::STATUS, status)?;
        } else {
            finish_call(w, node, status, std::mem::take(&mut call.content), call.raw_output.take())?;
        }
        Ok(Some(node))
    }

    fn plan(&mut self, w: &DomWriter, entries: Vec<PlanEntry>) -> Result<()> {
        let kept = entries.len();
        for (index, entry) in entries.into_iter().enumerate() {
            let state = match entry.status {
                PlanStatus::Pending => TodoState::Pending,
                PlanStatus::InProgress => TodoState::InProgress,
                PlanStatus::Completed => TodoState::Done,
            };
            let Some(todo) = self.todos.get_mut(index) else {
                let mut attrs = vec![(attr::STATE, Value::from(state)), (attr::ORIGIN, "harness".into())];
                attrs.extend(entry.priority.as_deref().map(|p| (X_PRIORITY, p.into())));
                let node = w.insert(self.root(), E::Todo, attrs, entry.content.as_str())?;
                self.todos.push(Todo { node, text: entry.content, state, priority: entry.priority, legacy: false });
                continue;
            };
            if todo.legacy {
                w.set(todo.node, attr::ORIGIN, "harness")?;
            }
            if todo.text != entry.content {
                w.set(todo.node, TEXT, entry.content.as_str())?;
            }
            if todo.state != state {
                w.set(todo.node, attr::STATE, state)?;
            }
            if todo.priority != entry.priority {
                match &entry.priority {
                    Some(priority) => w.set(todo.node, X_PRIORITY, priority.as_str())?,
                    None => w.clear(todo.node, X_PRIORITY)?,
                }
            }
            *todo = Todo { node: todo.node, text: entry.content, state, priority: entry.priority, legacy: false };
        }
        for gone in self.todos.split_off(kept.min(self.todos.len())) {
            w.remove(gone.node)?;
        }
        Ok(())
    }

    pub fn permission(&mut self, w: &DomWriter, rpc_id: Json, params: &Json) -> Result<Vec<Json>> {
        let request = match PermissionRequest::deserialize(params) {
            Ok(request) => request,
            Err(e) => return Ok(vec![json!({ "jsonrpc": "2.0", "id": rpc_id, "error": { "code": crate::kit::jsonrpc::INVALID_PARAMS, "message": e.to_string() } })]),
        };
        let title = request.tool_call.title.clone();
        let input = request.tool_call.raw_input.as_ref().filter(|v| !v.is_null()).map(Json::to_string);
        let content = request.tool_call.content.clone().unwrap_or_default();
        let call = match self.turn.calls.get(&request.tool_call.tool_call_id) {
            Some(call) => Some(call.node),
            None => self.tool_call(w, request.tool_call)?,
        };
        let parent = call.or(self.turn_node()).unwrap_or(self.root());
        let options = &request.options;
        let list = |f: fn(&PermissionOption) -> String| Value::from(options.iter().map(f).collect::<Vec<_>>());
        let request_id = rpc_id.as_str().map_or_else(|| rpc_id.to_string(), str::to_owned);
        let offered = |a: &&str| options.iter().any(|o| canonical(o.kind) == *a);
        let canonical = [answer::ALLOW_ONCE, answer::ALLOW_SESSION, answer::DENY].into_iter().filter(offered).map(Value::from).collect();
        let mut attrs = vec![(attr::KIND, Value::from(DecisionKind::Approval)), (attr::STATUS, DecisionStatus::Waiting.into())];
        attrs.extend([(attr::OPTIONS, Value::List(canonical)), (X_OPTION_IDS, list(|o| o.option_id.clone())), (X_OPTION_KINDS, list(|o| o.kind.as_str().to_owned()))]);
        attrs.extend([(attr::REQUEST_ID, request_id.into()), (attr::CREATED, w.now().into())]);
        attrs.extend(call.map(|call| (attr::CALL, Value::from(call))));
        attrs.extend(title.map(|title| (attr::TITLE, title.into())));
        let node = w.insert(parent, E::Decision, attrs, input.unwrap_or_default())?;
        for mut item in content {
            item.sort_all_objects();
            w.ext(node, HARNESS, "tool_call_content", item)?;
        }
        if let Some(turn) = self.turn_node() {
            w.set(turn, attr::STATUS, TurnStatus::Waiting)?;
        }
        self.ledger.wait(node);
        self.decisions.insert(node, (rpc_id, request.options));
        Ok(Vec::new())
    }

    fn ext_here(&self, w: &DomWriter, kind: &str, raw: &(impl std::fmt::Display + ?Sized)) -> Result<()> {
        w.ext(self.turn_node().unwrap_or(self.root()), HARNESS, kind, raw).map(drop)
    }
}

pub(super) fn select_option<'a>(options: &'a Json, category: &str) -> Option<&'a Json> {
    options.as_array()?.iter().find(|o| o["type"] == "select" && (o["category"] == category || o["id"] == category))
}

pub(super) fn select_values(option: &Json) -> impl Iterator<Item = &Json> {
    option["options"].as_array().into_iter().flatten().flat_map(|value| {
        value["options"].as_array().map_or_else(|| std::slice::from_ref(value), Vec::as_slice)
    })
}

fn finish_call(w: &DomWriter, node: NodeId, status: CallStatus, content: Vec<Json>, raw_output: Option<Json>) -> Result<()> {
    let is_text = |item: &Json| item["type"] == "content" && item.pointer("/content/text").is_some_and(Json::is_string);
    let (texts, other): (Vec<Json>, Vec<Json>) = content.into_iter().partition(is_text);
    let mut text = texts.iter().filter_map(|item| item.pointer("/content/text").and_then(Json::as_str)).collect::<Vec<_>>().join("\n");
    let mut attrs = vec![(attr::IS_ERROR, Value::Bool(status == CallStatus::Error))];
    match raw_output.filter(|_| text.is_empty()) {
        Some(Json::String(output)) => text = output,
        Some(output) => {
            attrs.push((attr::FORMAT, "json".into()));
            text = output.to_string();
        }
        None => {}
    }
    w.insert(node, E::Result, attrs, text)?;
    for mut item in other {
        item.sort_all_objects();
        w.ext(node, HARNESS, "tool_call_content", item)?;
    }
    w.close(node, status)
}

fn canonical(kind: OptionKind) -> &'static str {
    match kind {
        OptionKind::AllowOnce => answer::ALLOW_ONCE,
        OptionKind::AllowAlways => answer::ALLOW_SESSION,
        OptionKind::RejectOnce | OptionKind::RejectAlways => answer::DENY,
    }
}

fn pick_option<'a>(options: &'a [PermissionOption], value: &str) -> Option<&'a PermissionOption> {
    let kinds: &[OptionKind] = match value {
        answer::ALLOW_ONCE => &[OptionKind::AllowOnce],
        answer::ALLOW_SESSION => &[OptionKind::AllowAlways],
        answer::DENY => &[OptionKind::RejectOnce, OptionKind::RejectAlways],
        _ => return options.iter().find(|o| o.option_id == value).or_else(|| options.iter().find(|o| o.name == value)),
    };
    kinds.iter().find_map(|kind| options.iter().find(|o| o.kind == *kind))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::kit::insert_root;
    use omgui_contracts::harness::SessionConfig;
    use omgui_core::MemorySink;

    #[test]
    fn current_todos_promote_retained_legacy_acp_rows_without_touching_plan_rows() {
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink);
        let root = insert_root(&w, HARNESS, &SessionConfig { session_id: "session".into(), ..SessionConfig::default() }).unwrap();
        let plan = w.insert(root, E::Todo, [(attr::ORIGIN, "plan"), (X_PRIORITY, "high")], "Plan note").unwrap();
        let ambiguous = w.insert(root, E::Todo, [(attr::STATE, "pending")], "Anonymous note").unwrap();
        let legacy = w.insert(root, E::Todo, [(X_PRIORITY, "high")], "Compile").unwrap();
        let temp = tempfile::tempdir().unwrap();
        let resume = || {
            let mut mapper = AcpMapper::new(root, None, Host::new(temp.path()).unwrap());
            mapper.adopt(&sink.dom());
            mapper
        };
        let mut mapper = resume();
        mapper.update(&w, json!({"sessionUpdate": "plan", "entries": [
            {"content": "Compile", "status": "completed"}, {"content": "Review", "status": "pending"}
        ]})).unwrap();

        let dom = sink.dom();
        let owned: Vec<_> = dom.children_of_kind(root, E::Todo).filter(|todo| todo.str_attr(attr::ORIGIN) == Some("harness")).collect();
        let [first, second] = owned.as_slice() else { panic!("expected two harness todos, got {}", owned.len()) };
        assert_eq!((first.id, first.str_attr(attr::STATE), first.attr(X_PRIORITY)), (legacy, Some("done"), None));
        assert_eq!(second.text, "Review");

        resume().update(&w, json!({"sessionUpdate": "plan", "entries": []})).unwrap();
        let dom = sink.dom();
        let remaining: Vec<_> = dom.children_of_kind(root, E::Todo).map(|todo| (todo.id, todo.text.as_str())).collect();
        assert_eq!(remaining, [(plan, "Plan note"), (ambiguous, "Anonymous note")]);
    }
}
