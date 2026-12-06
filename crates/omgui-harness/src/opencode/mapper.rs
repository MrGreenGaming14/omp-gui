use crate::kit::{EndEvent, TurnLedger};
use omgui_contracts::harness::{Answer, Prompt, SessionConfig, SessionState};
use omgui_core::{
    CallStatus, DecisionKind, DecisionStatus, Dom, DomWriter, ElementKind as K, JobKind, JobStatus, MessageKind, MessageStatus, Node, NodeId, Role,
    SCHEMA_VERSION, TodoState, TurnStatus, Value, answer, attr,
};
use omgui_util::error::{Errc, Error, Result, fail};
use serde::Deserialize;
use serde_json::{Map, Value as Json, json};
use std::collections::{BTreeMap, HashMap};

pub const HARNESS: &str = "opencode";
pub(super) use omgui_core::schema::native_attr::{OPENCODE_MESSAGE as X_MESSAGE, OPENCODE_PART as X_PART, OPENCODE_RESIDUAL as X_OC};
use omgui_core::schema::native_attr::OPENCODE_CHILD_SESSION as X_NATIVE_SESSION;
const X_PRIORITY: &str = "x-priority";
const X_STATUS: &str = "x-status";
const X_INDEX: &str = "x-index";
const X_CUSTOM: &str = "x-custom";
use omgui_core::schema::native_attr::OPENCODE_REVERT as X_REVERT;
const X_REASONING_TOKENS: &str = "x-reasoning-tokens";
pub(super) const EXT_MESSAGE: &str = "message";
pub(super) const X_FILE: &str = "x-omgui-host-opencode-file";
pub(super) const EXT_PART: &str = "part";

const TEXT_FIELDS: &[&str] = &["/id", "/sessionID", "/messageID", "/type", "/text"];
const EXT_FIELDS: &[&str] = &["/id", "/sessionID", "/messageID"];
const TOOL_FIELDS: &[&str] = &["/id", "/sessionID", "/messageID", "/type", "/callID", "/tool", "/state/raw", "/state/title", "/state/output", "/state/error"];
const SESSION_FIELDS: &[&str] = &["/id", "/title", "/directory", "/time/created"];
const USER_FIELDS: &[&str] = &["/id", "/sessionID", "/role", "/time/created"];
const ASSISTANT_FIELDS: &[&str] = &["/id", "/sessionID"];

type Attrs<'a> = Vec<(&'a str, Value)>;

pub(super) fn str_at<'a>(v: &'a Json, ptr: &str) -> Option<&'a str> {
    v.pointer(ptr)?.as_str()
}

pub(super) fn int_at(v: &Json, ptr: &str) -> Option<i64> {
    let n = v.pointer(ptr)?;
    n.as_i64().or_else(|| n.as_f64().filter(|f| f.fract() == 0.0).map(|f| f as i64))
}

fn without(v: &Json, ptrs: &[&str]) -> Json {
    let mut copy = v.clone();
    for (parent, key) in ptrs.iter().filter_map(|p| p.rsplit_once('/')) {
        if let Some(Json::Object(map)) = copy.pointer_mut(parent) {
            map.remove(key);
        }
    }
    copy
}

fn rest(v: &Json, ptrs: &[&str]) -> String {
    match without(v, ptrs) {
        Json::Object(map) if map.is_empty() => String::new(),
        other => other.to_string(),
    }
}

pub(super) fn parse_object(text: &str) -> serde_json::Result<Json> {
    if text.is_empty() { Ok(Json::Object(Map::new())) } else { serde_json::from_str(text) }
}

#[derive(Deserialize)]
#[serde(untagged)]
pub enum Event {
    Known(Known),
    Other { #[serde(rename = "type")] kind: String, #[serde(default)] properties: Json },
}

#[derive(Deserialize)]
#[serde(tag = "type", content = "properties")]
pub enum Known {
    #[serde(rename = "session.created")] SessionCreated { info: Json },
    #[serde(rename = "session.updated")] SessionUpdated { info: Json },
    #[serde(rename = "session.status")] SessionStatus { #[serde(flatten)] at: Ref, status: Json },
    #[serde(rename = "session.idle")] SessionIdle(Ref),
    #[serde(rename = "session.error")] SessionError { #[serde(flatten)] at: Ref, error: Option<Json> },
    #[serde(rename = "message.updated")] MessageUpdated { #[serde(flatten)] at: Ref, info: Json },
    #[serde(rename = "message.removed")] MessageRemoved(Ref),
    #[serde(rename = "message.part.updated")] PartUpdated { #[serde(flatten)] at: Ref, part: Json },
    #[serde(rename = "message.part.delta")] PartDelta { #[serde(flatten)] at: Ref, field: String, delta: String },
    #[serde(rename = "message.part.removed")] PartRemoved(Ref),
    #[serde(rename = "todo.updated")] TodoUpdated { #[serde(flatten)] at: Ref, todos: Vec<Todo> },
    #[serde(rename = "permission.asked")] PermissionAsked(PermissionRequest),
    #[serde(rename = "permission.replied")] PermissionReplied { #[serde(flatten)] at: Ref, reply: String },
    #[serde(rename = "question.asked")] QuestionAsked(QuestionRequest),
    #[serde(rename = "question.replied")] QuestionReplied { #[serde(flatten)] at: Ref, answers: Vec<Vec<String>> },
    #[serde(rename = "question.rejected")] QuestionRejected(Ref),
}

#[derive(Default, Deserialize)]
#[serde(default)]
pub struct Ref {
    #[serde(rename = "sessionID")] session: String,
    #[serde(rename = "messageID")] message: String,
    #[serde(rename = "partID")] part: String,
    #[serde(rename = "requestID")] request: String,
}

#[derive(Clone, PartialEq, Deserialize)]
pub struct Todo {
    content: String,
    status: String,
    #[serde(default)] priority: String,
}

#[derive(Deserialize)]
pub struct ToolRef {
    #[serde(rename = "callID")] call_id: String,
}

#[derive(Deserialize)]
pub struct PermissionRequest {
    id: String,
    #[serde(rename = "sessionID")] session_id: String,
    permission: String,
    #[serde(default)] patterns: Vec<String>,
    #[serde(default)] metadata: Json,
    #[serde(default)] always: Vec<String>,
    #[serde(default)] tool: Option<ToolRef>,
}

#[derive(Deserialize)]
pub struct QuestionInfo {
    question: String,
    #[serde(default)] header: String,
    #[serde(default)] options: Vec<QuestionOption>,
    #[serde(default)] multiple: Option<bool>,
    #[serde(default)] custom: Option<bool>,
}

#[derive(Deserialize)]
pub struct QuestionOption {
    label: String,
}

#[derive(Deserialize)]
pub struct QuestionRequest {
    id: String,
    #[serde(rename = "sessionID")] session_id: String,
    questions: Vec<QuestionInfo>,
    #[serde(default)] tool: Option<ToolRef>,
}

impl Event {
    fn session_id(&self) -> Option<&str> {
        let id: &str = match self {
            Event::Other { properties, .. } => properties.get("sessionID")?.as_str()?,
            Event::Known(Known::SessionCreated { info } | Known::SessionUpdated { info }) => info.get("id")?.as_str()?,
            Event::Known(Known::PermissionAsked(PermissionRequest { session_id, .. }) | Known::QuestionAsked(QuestionRequest { session_id, .. })) => session_id,
            Event::Known(
                Known::SessionIdle(at) | Known::MessageRemoved(at) | Known::PartRemoved(at) | Known::QuestionRejected(at) | Known::SessionStatus { at, .. }
                | Known::SessionError { at, .. } | Known::MessageUpdated { at, .. } | Known::PartUpdated { at, .. } | Known::PartDelta { at, .. }
                | Known::TodoUpdated { at, .. } | Known::PermissionReplied { at, .. } | Known::QuestionReplied { at, .. },
            ) => &at.session,
        };
        Some(id).filter(|id| !id.is_empty())
    }
}

pub struct Reply {
    pub path: String,
    pub body: Option<Json>,
}

struct Msg {
    turn: NodeId,
    user: bool,
    ext: Option<NodeId>,
    oc: String,
    model: Option<String>,
    compacted: bool,
}

struct Call {
    node: NodeId,
    input: NodeId,
    input_text: String,
    result: Option<(NodeId, String)>,
    status: CallStatus,
    title: Option<String>,
    started: Option<i64>,
    ended: Option<i64>,
    job: Option<NodeId>,
}

enum PartKind {
    Text { node: NodeId, text: String, status: MessageStatus },
    Call(Call),
    Ext { node: NodeId, text: String },
}

impl PartKind {
    fn node(&self) -> NodeId {
        match self {
            PartKind::Text { node, .. } | PartKind::Ext { node, .. } | PartKind::Call(Call { node, .. }) => *node,
        }
    }
}

struct Part {
    turn: NodeId,
    message: String,
    oc: String,
    kind: PartKind,
}

struct ToolState<'a> {
    status: CallStatus,
    tool: &'a str,
    call_id: &'a str,
    title: Option<&'a str>,
    started: Option<i64>,
    ended: Option<i64>,
    input: String,
    oc: String,
    output: Option<(&'a str, bool)>,
}

type Usage = ([i64; 5], f64);

#[derive(Default)]
struct TurnState {
    steps: BTreeMap<String, Usage>,
    error: bool,
    aborted: bool,
    last_ts: i64,
    model: Option<String>,
}

enum RequestKind {
    Permission,
    Question { index: usize, count: usize },
}

struct Pending {
    request_id: String,
    kind: RequestKind,
    turn: Option<NodeId>,
    waiting: bool,
    answer: Option<Vec<String>>,
}

#[derive(Default)]
struct Child {
    job: Option<NodeId>,
    call: Option<NodeId>,
    turn: Option<NodeId>,
}

pub struct Mapper {
    root: NodeId,
    native_id: String,
    session_oc: String,
    title: Option<String>,
    revert: Option<String>,
    ledger: TurnLedger<String>,
    current: TurnState,
    turns: HashMap<String, NodeId>,
    turn_seq: Vec<NodeId>,
    covered: usize,
    bind: Option<(String, NodeId, String)>,
    messages: HashMap<String, Msg>,
    parts: HashMap<String, Part>,
    calls: HashMap<String, (NodeId, NodeId)>,
    decisions: BTreeMap<NodeId, Pending>,
    todos: Vec<(NodeId, Todo)>,
    children: HashMap<String, Child>,
    model: Option<String>,
}

fn model_at(v: &Json, provider: &str, model: &str) -> Option<String> {
    Some(format!("{}/{}", str_at(v, provider)?, str_at(v, model)?))
}

fn sync_text(w: &DomWriter, node: NodeId, current: &mut String, full: &str) -> Result<()> {
    match full.strip_prefix(current.as_str()) {
        Some("") => {}
        Some(tail) => {
            w.append(node, tail)?;
            current.push_str(tail);
        }
        None => {
            w.set_text(node, full)?;
            full.clone_into(current);
        }
    }
    Ok(())
}

fn sync_attr<T: PartialEq + Clone + Into<Value>>(w: &DomWriter, node: NodeId, name: &str, current: &mut T, value: T) -> Result<()> {
    if *current != value {
        w.set(node, name, value.clone())?;
        *current = value;
    }
    Ok(())
}

fn todo_state(status: &str) -> Option<TodoState> {
    if status == "completed" { Some(TodoState::Done) } else { TodoState::parse(status) }
}

fn unknown_decision(decision: NodeId) -> Error {
    Error::new(Errc::NotFound, format!("unknown decision {decision}"))
}

impl<'a> ToolState<'a> {
    fn of(part: &'a Json) -> Self {
        let state = part.get("state").unwrap_or(&Json::Null);
        let native = str_at(state, "/status").unwrap_or("pending");
        let status = match native {
            "pending" => CallStatus::Pending,
            "running" => CallStatus::Running,
            "error" => CallStatus::Error,
            _ => CallStatus::Done,
        };
        let mut residual = without(part, TOOL_FIELDS);
        let input = if native == "pending" {
            str_at(state, "/raw").unwrap_or_default().to_owned()
        } else {
            if let Some(Json::Object(state)) = residual.get_mut("state") {
                state.remove("input");
            }
            state.get("input").map_or_else(|| "{}".to_owned(), Json::to_string)
        };
        let output = match native {
            "completed" => Some((str_at(state, "/output").unwrap_or_default(), false)),
            "error" => Some((str_at(state, "/error").unwrap_or_default(), true)),
            _ => None,
        };
        let (tool, call_id) = (str_at(part, "/tool").unwrap_or_default(), str_at(part, "/callID").unwrap_or_default());
        let (title, started, ended) = (str_at(state, "/title"), int_at(state, "/time/start"), int_at(state, "/time/end"));
        ToolState { status, tool, call_id, title, started, ended, input, oc: rest(&residual, &[]), output }
    }
}

impl Mapper {
    fn new(root: NodeId, model: Option<String>, native_id: String, session_oc: String, title: Option<String>, revert: Option<String>) -> Self {
        let (turns, messages, parts, calls, children) = (HashMap::new(), HashMap::new(), HashMap::new(), HashMap::new(), HashMap::new());
        let (current, turn_seq, decisions, todos, ledger) = (TurnState::default(), Vec::new(), BTreeMap::new(), Vec::new(), TurnLedger::new(root));
        Mapper { root, native_id, session_oc, title, revert, ledger, current, turns, turn_seq, covered: 0, bind: None, messages, parts, calls, decisions, todos, children, model }
    }

    pub fn start(w: &DomWriter, config: &SessionConfig, native: Json) -> Result<Self> {
        let native_id = str_at(&native, "/id").unwrap_or_default().to_owned();
        let created = int_at(&native, "/time/created").unwrap_or_else(|| w.now());
        let title = str_at(&native, "/title").map(str::to_owned);
        let cwd = Some(config.cwd.to_string_lossy().into_owned()).filter(|cwd| !cwd.is_empty()).or_else(|| str_at(&native, "/directory").map(str::to_owned));
        let session_oc = rest(&native, SESSION_FIELDS);
        let revert = native.get("revert").filter(|r| !r.is_null()).map(Json::to_string);
        let mut attrs: Attrs = vec![(attr::ID, config.session_id.as_str().into()), (attr::HARNESS, HARNESS.into()), (attr::NODE, config.node.as_str().into())];
        attrs.extend([(attr::CREATED, created.into()), (attr::SCHEMA, i64::from(SCHEMA_VERSION).into())]);
        let (native, oc) = (Some(native_id.clone()).filter(|id| !id.is_empty()), Some(session_oc.clone()).filter(|oc| !oc.is_empty()));
        let optional = [(attr::CWD, cwd), (attr::PROJECT, config.project.clone()), (attr::MODEL, config.model.clone()), (attr::MODEL_ROLE, config.model_role.clone())];
        let optional = optional.into_iter().chain([(attr::EFFORT, config.effort.clone()), (attr::TITLE, title.clone()), (attr::NATIVE_ID, native), (X_OC, oc), (X_REVERT, revert.clone())]);
        attrs.extend(optional.filter_map(|(k, v)| Some((k, Value::Str(v?)))));
        attrs.extend(config.mode.map(|mode| (attr::MODE, mode.into())));
        let root = w.at(created).insert(NodeId::DOCUMENT, K::Session, attrs, "")?;
        Ok(Self::new(root, config.model.clone(), native_id, session_oc, title, revert))
    }

    pub fn root(&self) -> NodeId {
        self.root
    }

    pub fn native_id(&self) -> &str {
        &self.native_id
    }

    pub fn set_native_id(&mut self, w: &DomWriter, native_id: &str) -> Result<()> {
        self.native_id = native_id.to_owned();
        w.set(self.root, attr::NATIVE_ID, native_id)
    }

    pub fn model(&self) -> Option<&str> {
        self.model.as_deref()
    }

    pub fn set_model(&mut self, w: &DomWriter, model: &str) -> Result<()> {
        self.model = Some(model.to_owned());
        w.set(self.root, attr::MODEL, model)
    }

    pub fn state(&self) -> SessionState {
        self.ledger.state()
    }

    fn active(&self) -> Option<NodeId> {
        self.ledger.turn().map(|turn| turn.node)
    }

    fn insert_turn(&mut self, w: &DomWriter, id: Option<&str>, started: i64) -> Result<NodeId> {
        let mut attrs: Attrs = vec![(attr::STATUS, TurnStatus::Running.into()), (attr::STARTED, started.into())];
        attrs.extend(id.map(|id| (attr::ID, id.into())));
        let turn = w.at(started).insert(self.root, K::Turn, attrs, "")?;
        if let Some(id) = id {
            self.turns.insert(id.to_owned(), turn);
        }
        self.turn_seq.push(turn);
        self.current = TurnState { last_ts: started, model: id.and(self.model.clone()), ..TurnState::default() };
        self.ledger.adopt(turn);
        Ok(turn)
    }

    pub fn begin_turn(&mut self, w: &DomWriter, message_id: &str, prompt: &Prompt) -> Result<NodeId> {
        if self.active().is_some() {
            return fail(Errc::Busy, "a turn is already running");
        }
        let turn = self.insert_turn(w, Some(message_id), w.now())?;
        let mut attrs: Attrs = vec![(attr::ROLE, Role::User.into()), (attr::STATUS, MessageStatus::Done.into()), (X_MESSAGE, message_id.into())];
        attrs.extend((!prompt.by.is_empty()).then(|| (attr::BY, prompt.by.as_str().into())));
        let message = w.commit(prompt.journal_message(turn, attrs)?)?;
        self.bind = Some((message_id.to_owned(), message, prompt.text.clone()));
        Ok(turn)
    }

    pub fn fail_turn(&mut self, w: &DomWriter, turn: NodeId, message: &str) -> Result<()> {
        w.ext(turn, HARNESS, "error", message)?;
        self.close_active(w, Some(TurnStatus::Error))
    }

    pub fn cancel_turn(&mut self, w: &DomWriter) -> Result<()> {
        self.close_active(w, Some(TurnStatus::Cancelled))
    }

    pub fn finish(&mut self, w: &DomWriter) -> Result<()> {
        self.close_active(&w.at(self.current.last_ts.max(w.now())), None)
    }

    pub fn apply_event(&mut self, w: &DomWriter, event: Event) -> Result<()> {
        let Some(sid) = event.session_id().map(str::to_owned) else { return Ok(()) };
        let child = (sid != self.native_id).then_some(sid.as_str());
        let known = match event {
            Event::Known(Known::SessionCreated { info }) if child.is_some() => {
                if str_at(&info, "/parentID") == Some(self.native_id.as_str()) {
                    self.children.entry(sid.clone()).or_default();
                }
                return Ok(());
            }
            _ if child.is_some_and(|c| !self.children.contains_key(c)) => return Ok(()),
            Event::Known(known) => known,
            Event::Other { .. } if child.is_some() => return Ok(()),
            Event::Other { kind, .. } if kind.starts_with("session.next.") || matches!(kind.as_str(), "session.diff" | "command.executed" | "session.compacted") => {
                return Ok(());
            }
            Event::Other { kind, properties } => return w.ext(self.root, HARNESS, &kind, properties).map(drop),
        };
        match known {
            Known::PermissionAsked(request) => self.permission_asked(w, &request, child),
            Known::QuestionAsked(request) => self.question_asked(w, &request, child),
            Known::PermissionReplied { at, reply } => {
                let value = match reply.as_str() {
                    "once" => answer::ALLOW_ONCE,
                    "always" => answer::ALLOW_SESSION,
                    _ => answer::DENY,
                };
                self.replied(w, &at.request, |_| vec![value.to_owned()])
            }
            Known::QuestionReplied { at, answers } => self.replied(w, &at.request, |index| answers.get(index).cloned().unwrap_or_default()),
            Known::QuestionRejected(at) => self.request_closed(w, &at.request),
            _ if child.is_some() => Ok(()),
            Known::SessionCreated { .. } => Ok(()),
            Known::SessionUpdated { info } => self.session_updated(w, &info),
            Known::SessionStatus { status, .. } => match str_at(&status, "/type") {
                Some("idle") => self.close_active(w, None),
                Some("retry") => w.ext(self.active().unwrap_or(self.root), HARNESS, "session.status", status).map(drop),
                _ => Ok(()),
            },
            Known::SessionIdle(_) => self.close_active(w, None),
            Known::SessionError { error, .. } => self.session_error(w, error),
            Known::MessageUpdated { info, .. } => self.message_updated(w, &info),
            Known::MessageRemoved(at) => self.message_removed(w, &at.message),
            Known::PartUpdated { part, .. } => self.part_updated(w, &part),
            Known::PartDelta { at, field, delta } => match self.parts.get_mut(&at.part) {
                Some(Part { kind: PartKind::Text { node, text, .. }, .. }) if field == "text" => {
                    text.push_str(&delta);
                    w.append(*node, delta)
                }
                _ => Ok(()),
            },
            Known::PartRemoved(at) => self.parts.remove(&at.part).map_or(Ok(()), |part| w.remove(part.kind.node())),
            Known::TodoUpdated { todos, .. } => self.sync_todos(w, &todos),
        }
    }

    fn session_updated(&mut self, w: &DomWriter, info: &Json) -> Result<()> {
        if let Some(title) = str_at(info, "/title").filter(|t| Some(*t) != self.title.as_deref()) {
            w.set(self.root, attr::TITLE, title)?;
            self.title = Some(title.to_owned());
        }
        let revert = info.get("revert").filter(|r| !r.is_null()).map(Json::to_string);
        if revert != self.revert {
            match &revert {
                Some(r) => w.set(self.root, X_REVERT, r.as_str())?,
                None => w.clear(self.root, X_REVERT)?,
            }
            self.revert = revert;
        }
        sync_attr(w, self.root, X_OC, &mut self.session_oc, rest(info, SESSION_FIELDS))
    }

    fn session_error(&mut self, w: &DomWriter, error: Option<Json>) -> Result<()> {
        let Some(error) = error else { return Ok(()) };
        let aborted = str_at(&error, "/name") == Some("MessageAbortedError");
        if self.active().is_some() {
            if aborted { self.current.aborted = true } else { self.current.error = true }
        }
        if aborted {
            return Ok(());
        }
        w.ext(self.active().unwrap_or(self.root), HARNESS, "session.error", error).map(drop)
    }

    pub(super) fn message_updated(&mut self, w: &DomWriter, info: &Json) -> Result<()> {
        let Some(id) = str_at(info, "/id") else { return fail(Errc::Protocol, "message without id") };
        if str_at(info, "/role") == Some("user") { self.user_message(w, id, info) } else { self.assistant_message(w, id, info) }
    }

    fn user_message(&mut self, w: &DomWriter, id: &str, info: &Json) -> Result<()> {
        let oc = rest(info, USER_FIELDS);
        if let Some(msg) = self.messages.get_mut(id) {
            return sync_attr(w, msg.turn, X_OC, &mut msg.oc, oc);
        }
        let created = int_at(info, "/time/created");
        let turn = match self.turns.get(id).copied() {
            Some(turn) => {
                if let Some(created) = created {
                    w.set(turn, attr::STARTED, created)?;
                }
                turn
            }
            None => {
                self.close_active(&w.at(self.current.last_ts), None)?;
                self.insert_turn(w, Some(id), created.unwrap_or_else(|| w.now()))?
            }
        };
        if !oc.is_empty() {
            w.set(turn, X_OC, oc.as_str())?;
        }
        if let Some(model) = model_at(info, "/model/providerID", "/model/modelID").filter(|_| self.active() == Some(turn)) {
            self.current.model = Some(model);
        }
        self.messages.insert(id.to_owned(), Msg { turn, user: true, ext: None, oc, model: None, compacted: false });
        Ok(())
    }

    fn assistant_message(&mut self, w: &DomWriter, id: &str, info: &Json) -> Result<()> {
        let model = model_at(info, "/providerID", "/modelID");
        if model.is_some() {
            self.model.clone_from(&model);
        }
        let text = rest(info, ASSISTANT_FIELDS);
        let turn = match self.messages.get_mut(id) {
            Some(msg) => {
                if let Some(ext) = msg.ext.filter(|_| msg.oc != text) {
                    w.set_text(ext, text.as_str())?;
                    msg.oc = text;
                }
                if model.is_some() {
                    msg.model = model;
                }
                msg.turn
            }
            None => {
                let parent = str_at(info, "/parentID").and_then(|p| self.turns.get(p)).copied();
                let turn = match parent.or(self.active()) {
                    Some(turn) => turn,
                    None => self.insert_turn(w, None, w.now())?,
                };
                let attrs = [(attr::HARNESS, HARNESS), (attr::TYPE, EXT_MESSAGE), (X_MESSAGE, id)];
                let ext = w.at(int_at(info, "/time/created").unwrap_or_else(|| w.now())).insert(turn, K::Ext, attrs, text.as_str())?;
                self.messages.insert(id.to_owned(), Msg { turn, user: false, ext: Some(ext), oc: text, model, compacted: false });
                turn
            }
        };
        let completed = int_at(info, "/time/completed");
        if self.active() == Some(turn) {
            let st = &mut self.current;
            if let Some(model) = self.messages.get(id).and_then(|m| m.model.clone()) {
                st.model = Some(model);
            }
            st.last_ts = st.last_ts.max(completed.unwrap_or(i64::MIN));
            match str_at(info, "/error/name") {
                Some("MessageAbortedError") => st.aborted = true,
                Some(_) => st.error = true,
                None => {}
            }
        }
        if info.pointer("/summary").and_then(Json::as_bool) == Some(true) && completed.is_some() {
            self.record_compaction(w, id, turn)?;
        }
        Ok(())
    }

    fn record_compaction(&mut self, w: &DomWriter, message_id: &str, turn: NodeId) -> Result<()> {
        let Some(msg) = self.messages.get_mut(message_id).filter(|m| !m.compacted) else { return Ok(()) };
        msg.compacted = true;
        let model = msg.model.clone();
        let mut texts: Vec<(NodeId, &str)> = (self.parts.values().filter(|p| p.message == message_id))
            .filter_map(|p| if let PartKind::Text { node, text, .. } = &p.kind { Some((*node, text.as_str())) } else { None })
            .collect();
        texts.sort_by_key(|(node, _)| *node);
        let summary = texts.into_iter().map(|(_, t)| t).collect::<Vec<_>>().join("\n\n");
        let at = self.turn_seq.iter().position(|t| *t == turn).unwrap_or(self.turn_seq.len());
        let covers = self.turn_seq[self.covered.min(at)..at].iter().map(|t| Value::from(*t)).collect();
        self.covered = at;
        let mut attrs = vec![(attr::COVERS, Value::List(covers)), (attr::CREATED, w.now().into())];
        attrs.extend(model.map(|model| (attr::MODEL, model.into())));
        w.insert(self.root, K::Compaction, attrs, summary).map(drop)
    }

    fn message_removed(&mut self, w: &DomWriter, message_id: &str) -> Result<()> {
        let Some(msg) = self.messages.remove(message_id) else { return Ok(()) };
        if msg.user {
            w.remove(msg.turn)?;
            self.turns.remove(message_id);
            self.turn_seq.retain(|t| *t != msg.turn);
            self.covered = self.covered.min(self.turn_seq.len());
            self.messages.retain(|_, m| m.turn != msg.turn);
            self.parts.retain(|_, p| p.turn != msg.turn);
            self.calls.retain(|_, (_, turn)| *turn != msg.turn);
            self.decisions.retain(|_, d| d.turn != Some(msg.turn));
            if self.active() == Some(msg.turn) {
                self.ledger = TurnLedger::new(self.root);
            }
            return Ok(());
        }
        let ids: Vec<String> = self.parts.iter().filter(|(_, p)| p.message == message_id).map(|(id, _)| id.clone()).collect();
        let mut doomed: Vec<NodeId> = msg.ext.into_iter().chain(ids.iter().filter_map(|id| self.parts.remove(id)).map(|p| p.kind.node())).collect();
        doomed.sort();
        doomed.into_iter().try_for_each(|node| w.remove(node))
    }

    pub(super) fn part_updated(&mut self, w: &DomWriter, part: &Json) -> Result<()> {
        let protocol = |what: String| Error::new(Errc::Protocol, what);
        let id = str_at(part, "/id").ok_or_else(|| protocol("part without id".into()))?;
        let message = str_at(part, "/messageID").ok_or_else(|| protocol(format!("part {id} has no message")))?;
        let msg = self.messages.get(message).ok_or_else(|| protocol(format!("part {id} of unknown message {message}")))?;
        let (turn, user, model) = (msg.turn, msg.user, msg.model.clone());
        match str_at(part, "/type") {
            Some("text") if part.pointer("/synthetic").and_then(Json::as_bool) != Some(true) => self.text_part(w, id, message, part, (turn, user, model), false),
            Some("reasoning") => self.text_part(w, id, message, part, (turn, user, model), true),
            Some("tool") => self.tool_part(w, id, message, part, turn),
            _ => self.ext_part(w, id, message, part, turn),
        }
    }

    fn text_part(&mut self, w: &DomWriter, id: &str, message: &str, part: &Json, (turn, user, model): (NodeId, bool, Option<String>), thinking: bool) -> Result<()> {
        let full = str_at(part, "/text").unwrap_or_default();
        let oc = rest(part, TEXT_FIELDS);
        let status = if user || int_at(part, "/time/end").is_some() { MessageStatus::Done } else { MessageStatus::Streaming };
        match self.parts.get_mut(id) {
            Some(Part { kind: PartKind::Text { node, text, status: current }, oc: old, .. }) => {
                sync_text(w, *node, text, full)?;
                sync_attr(w, *node, X_OC, old, oc)?;
                if *current == MessageStatus::Streaming && status == MessageStatus::Done {
                    sync_attr(w, *node, attr::STATUS, current, status)?;
                }
                return Ok(());
            }
            Some(_) => return Ok(()),
            None => {}
        }
        let node = match self.bind.take_if(|bind| user && !thinking && bind.0 == message) {
            Some((_, node, mut text)) => {
                w.set(node, attr::ID, id)?;
                if !oc.is_empty() {
                    w.set(node, X_OC, oc.as_str())?;
                }
                sync_text(w, node, &mut text, full)?;
                node
            }
            None => {
                let role = if user { Role::User } else { Role::Assistant };
                let mut attrs: Attrs = vec![(attr::ROLE, role.into()), (attr::ID, id.into()), (attr::STATUS, status.into()), (X_MESSAGE, message.into())];
                attrs.extend(thinking.then(|| (attr::KIND, MessageKind::Thinking.into())));
                attrs.extend(model.filter(|_| !user).map(|model| (attr::MODEL, model.into())));
                attrs.extend((!oc.is_empty()).then(|| (X_OC, oc.as_str().into())));
                w.at(int_at(part, "/time/start").unwrap_or_else(|| w.now())).insert(turn, K::Message, attrs, full)?
            }
        };
        let kind = PartKind::Text { node, text: full.to_owned(), status };
        self.parts.insert(id.to_owned(), Part { turn, message: message.to_owned(), oc, kind });
        Ok(())
    }

    fn tool_part(&mut self, w: &DomWriter, id: &str, message: &str, part: &Json, turn: NodeId) -> Result<()> {
        let tool = ToolState::of(part);
        match self.parts.get_mut(id) {
            Some(Part { kind: PartKind::Call(call), oc, .. }) => update_call(w, call, oc, &tool)?,
            Some(_) => {}
            None => {
                let call = new_call(w, turn, id, message, &tool)?;
                self.calls.insert(tool.call_id.to_owned(), (call.node, turn));
                self.parts.insert(id.to_owned(), Part { turn, message: message.to_owned(), oc: tool.oc.clone(), kind: PartKind::Call(call) });
            }
        }
        let state = part.get("state").unwrap_or(&Json::Null);
        match tool.tool {
            "task" => self.task_job(w, id, turn, state),
            "todowrite" if tool.status == CallStatus::Done && tool.output.is_some_and(|(_, error)| !error) => {
                match state.pointer("/input/todos").map(|t| serde_json::from_value::<Vec<Todo>>(t.clone())) {
                    Some(Ok(todos)) => self.sync_todos(&w.at(tool.ended.unwrap_or_else(|| w.now())), &todos),
                    _ => Ok(()),
                }
            }
            _ => Ok(()),
        }
    }

    fn task_job(&mut self, w: &DomWriter, part: &str, turn: NodeId, state: &Json) -> Result<()> {
        let Some(Part { kind: PartKind::Call(call), .. }) = self.parts.get_mut(part) else { return Ok(()) };
        let job = match call.job {
            Some(job) => job,
            None => {
                let Some(child) = str_at(state, "/metadata/sessionId") else { return Ok(()) };
                let started = call.started.unwrap_or_else(|| w.now());
                let mut attrs: Attrs = vec![(attr::KIND, JobKind::Subagent.into()), (attr::STATUS, JobStatus::Running.into()), (attr::CALL, call.node.into())];
                attrs.extend([(attr::STARTED, started.into()), (X_NATIVE_SESSION, child.into())]);
                attrs.extend(str_at(state, "/title").or_else(|| str_at(state, "/input/description")).map(|title| (attr::TITLE, title.into())));
                attrs.extend(str_at(state, "/input/subagent_type").map(|agent| (attr::AGENT, agent.into())));
                let entry = self.children.entry(child.to_owned()).or_default();
                let job = w.at(started).insert(call.node, K::Job, attrs, "")?;
                (entry.job, entry.call, entry.turn, call.job) = (Some(job), Some(call.node), Some(turn), Some(job));
                job
            }
        };
        let status = match call.status {
            CallStatus::Done => JobStatus::Done,
            CallStatus::Error => JobStatus::Error,
            CallStatus::Cancelled => JobStatus::Cancelled,
            CallStatus::Pending | CallStatus::Running => return Ok(()),
        };
        let ended = call.ended;
        if let Some(child) = self.children.values_mut().find(|c| c.job == Some(job) && c.turn.is_some()) {
            child.turn = None;
            w.set(job, attr::STATUS, status)?;
            w.set(job, attr::ENDED, ended.unwrap_or_else(|| w.now()))?;
        }
        Ok(())
    }

    fn ext_part(&mut self, w: &DomWriter, id: &str, message: &str, part: &Json, turn: NodeId) -> Result<()> {
        let payload = without(part, EXT_FIELDS).to_string();
        let context = part.pointer("/metadata/omguiTurnContext").and_then(Json::as_bool) == Some(true) && str_at(part, "/type") == Some("text");
        let file = str_at(part, "/type") == Some("file");
        let private = context || file;
        let text = if context { "" } else if file { omgui_contracts::session::FILE_PART_PLACEHOLDER } else { &payload };
        if str_at(part, "/type") == Some("step-finish") && self.active() == Some(turn) {
            let tokens = ["input", "output", "reasoning", "cache/read", "cache/write"].map(|key| int_at(part, &format!("/tokens/{key}")).unwrap_or(0));
            self.current.steps.insert(id.to_owned(), (tokens, part.pointer("/cost").and_then(Json::as_f64).unwrap_or(0.0)));
        }
        match self.parts.get_mut(id) {
            Some(Part { kind: PartKind::Ext { node, text: current }, oc, .. }) => {
                if private && *oc != payload {
                    w.set(*node, X_FILE, payload.as_str())?;
                    oc.clone_from(&payload);
                } else if !private && !oc.is_empty() {
                    w.clear(*node, X_FILE)?;
                    oc.clear();
                }
                if current.as_str() != text {
                    w.set_text(*node, text)?;
                    *current = text.to_owned();
                }
            }
            Some(_) => {}
            None => {
                let mut attrs = vec![(attr::HARNESS, HARNESS), (attr::TYPE, if context { super::CONTEXT_PART } else { EXT_PART }), (X_PART, id), (X_MESSAGE, message)];
                if private { attrs.push((X_FILE, &payload)); }
                let node = w.insert(turn, K::Ext, attrs, text)?;
                self.parts.insert(id.to_owned(), Part { turn, message: message.to_owned(), kind: PartKind::Ext { node, text: text.to_owned() },
                    oc: if private { payload } else { String::new() } });
            }
        }
        Ok(())
    }

    fn close_active(&mut self, w: &DomWriter, forced: Option<TurnStatus>) -> Result<()> {
        let Some(turn) = self.active() else { return Ok(()) };
        let st = std::mem::take(&mut self.current);
        let status = forced.unwrap_or(if st.error { TurnStatus::Error } else if st.aborted { TurnStatus::Cancelled } else { TurnStatus::Done });
        let mut parts: Vec<&mut Part> = self.parts.values_mut().filter(|p| p.turn == turn).collect();
        parts.sort_by_key(|p| p.kind.node());
        for part in parts {
            match &mut part.kind {
                PartKind::Text { node, status: current, .. } if *current == MessageStatus::Streaming => {
                    *current = if status == TurnStatus::Cancelled { MessageStatus::Cancelled } else { MessageStatus::Done };
                    w.set(*node, attr::STATUS, *current)?;
                }
                PartKind::Call(call) if matches!(call.status, CallStatus::Pending | CallStatus::Running) => {
                    call.status = CallStatus::Cancelled;
                    w.set(call.node, attr::STATUS, CallStatus::Cancelled)?;
                    if call.ended.is_none() {
                        w.set(call.node, attr::ENDED, w.now())?;
                        call.ended = Some(w.now());
                    }
                    if let Some(job) = call.job
                        && let Some(child) = self.children.values_mut().find(|c| c.job == Some(job) && c.turn.is_some())
                    {
                        child.turn = None;
                        w.close(job, JobStatus::Cancelled)?;
                    }
                }
                _ => {}
            }
        }
        let decisions = &mut self.decisions;
        self.ledger.end_turn(w, status, |event| {
            if let EndEvent::Decision(node) = event
                && let Some(pending) = decisions.get_mut(&node)
            {
                pending.waiting = false;
            }
        })?;
        if let Some((tokens, cost)) = st.steps.values().copied().reduce(|(a, ac), (b, bc)| (std::array::from_fn(|i| a[i] + b[i]), ac + bc)) {
            let names = [attr::INPUT_TOKENS, attr::OUTPUT_TOKENS, X_REASONING_TOKENS, attr::CACHE_READ_TOKENS, attr::CACHE_WRITE_TOKENS];
            let mut attrs: Attrs = names.into_iter().zip(tokens).map(|(name, n)| (name, n.into())).collect();
            attrs.push((attr::COST, cost.into()));
            attrs.extend(st.model.map(|model| (attr::MODEL, model.into())));
            w.insert(turn, K::Usage, attrs, "")?;
        }
        if self.bind.as_ref().is_some_and(|b| self.turns.get(&b.0) == Some(&turn)) {
            self.bind = None;
        }
        Ok(())
    }

    fn sync_todos(&mut self, w: &DomWriter, todos: &[Todo]) -> Result<()> {
        for (i, todo) in todos.iter().enumerate() {
            let state = todo_state(&todo.status);
            let Some((node, current)) = self.todos.get_mut(i) else {
                let mut attrs: Attrs = vec![(attr::STATE, state.unwrap_or(TodoState::Pending).into())];
                attrs.extend(state.is_none().then(|| (X_STATUS, todo.status.as_str().into())));
                attrs.extend((!todo.priority.is_empty()).then(|| (X_PRIORITY, todo.priority.as_str().into())));
                let node = w.insert(self.root, K::Todo, attrs, todo.content.as_str())?;
                self.todos.push((node, todo.clone()));
                continue;
            };
            if current.content != todo.content {
                w.set_text(*node, todo.content.as_str())?;
            }
            if current.status != todo.status {
                w.set(*node, attr::STATE, state.unwrap_or(TodoState::Pending))?;
                match state {
                    Some(_) if todo_state(&current.status).is_none() => w.clear(*node, X_STATUS)?,
                    Some(_) => {}
                    None => w.set(*node, X_STATUS, todo.status.as_str())?,
                }
            }
            if current.priority != todo.priority {
                w.set(*node, X_PRIORITY, todo.priority.as_str())?;
            }
            *current = todo.clone();
        }
        for (node, _) in self.todos.drain(todos.len().min(self.todos.len())..) {
            w.remove(node)?;
        }
        Ok(())
    }

    #[allow(clippy::too_many_arguments)]
    fn decide(&mut self, w: &DomWriter, request_id: &str, tool: Option<&ToolRef>, child: Option<&str>, mut attrs: Attrs, text: &str, kind: RequestKind) -> Result<()> {
        let running_child = child.and_then(|c| self.children.get(c)).and_then(|c| Some((c.call?, c.turn?)));
        let (parent, call, turn) = match running_child.or_else(|| tool.and_then(|t| self.calls.get(&t.call_id)).copied()) {
            Some((call, turn)) => (call, Some(call), Some(turn)),
            None => self.active().map_or((self.root, None, None), |turn| (turn, None, Some(turn))),
        };
        let decision = if matches!(kind, RequestKind::Permission) { DecisionKind::Approval } else { DecisionKind::Question };
        attrs.extend([(attr::KIND, decision.into()), (attr::STATUS, DecisionStatus::Waiting.into()), (attr::REQUEST_ID, request_id.into()), (attr::CREATED, w.now().into())]);
        attrs.extend(call.map(|call| (attr::CALL, call.into())));
        let node = w.insert(parent, K::Decision, attrs, text)?;
        self.decisions.insert(node, Pending { request_id: request_id.to_owned(), kind, turn, waiting: true, answer: None });
        if let Some(open) = turn.filter(|t| Some(*t) == self.active()) {
            self.ledger.wait(node);
            w.set(open, attr::STATUS, TurnStatus::Waiting)?;
        }
        Ok(())
    }

    fn permission_asked(&mut self, w: &DomWriter, request: &PermissionRequest, child: Option<&str>) -> Result<()> {
        if self.decisions.values().any(|d| d.request_id == request.id) {
            return Ok(());
        }
        let title = if request.patterns.is_empty() { request.permission.clone() } else { format!("{}: {}", request.permission, request.patterns.join(", ")) };
        let body = ["/command", "/diff", "/filepath"].iter().find_map(|p| str_at(&request.metadata, p)).map_or_else(|| request.patterns.join("\n"), str::to_owned);
        let oc = json!({ "permission": request.permission, "patterns": request.patterns, "always": request.always, "metadata": request.metadata });
        let session = (!request.always.is_empty()).then_some(answer::ALLOW_SESSION);
        let options = Value::List([Some(answer::ALLOW_ONCE), session, Some(answer::DENY)].into_iter().flatten().map(Into::into).collect());
        let attrs = vec![(attr::TITLE, title.into()), (attr::OPTIONS, options), (X_OC, oc.to_string().into())];
        self.decide(w, &request.id, request.tool.as_ref(), child, attrs, &body, RequestKind::Permission)
    }

    fn question_asked(&mut self, w: &DomWriter, request: &QuestionRequest, child: Option<&str>) -> Result<()> {
        if self.decisions.values().any(|d| d.request_id == request.id) {
            return Ok(());
        }
        let count = request.questions.len();
        for (index, q) in request.questions.iter().enumerate() {
            let options = Value::List(q.options.iter().map(|o| Value::Str(o.label.clone())).collect());
            let mut attrs: Attrs = vec![(attr::OPTIONS, options), (attr::MULTI, q.multiple.unwrap_or(false).into()), (X_INDEX, i64::try_from(index).unwrap_or(i64::MAX).into())];
            attrs.extend((!q.header.is_empty()).then(|| (attr::TITLE, q.header.as_str().into())));
            attrs.extend(q.custom.map(|custom| (X_CUSTOM, custom.into())));
            self.decide(w, &request.id, request.tool.as_ref(), child, attrs, &q.question, RequestKind::Question { index, count })?;
        }
        Ok(())
    }

    pub fn plan_reply(&self, decision: NodeId, answer: &Answer) -> Result<Option<Reply>> {
        let pending = self.decisions.get(&decision).filter(|d| d.waiting).ok_or_else(|| unknown_decision(decision))?;
        let id = &pending.request_id;
        let RequestKind::Question { index, count } = pending.kind else {
            let reply = match answer.values.first().map(String::as_str) {
                Some(answer::ALLOW_ONCE) => "once",
                Some(answer::ALLOW_SESSION) => "always",
                Some(answer::DENY) => "reject",
                other => return fail(Errc::InvalidArgument, format!("an approval takes allow_once, allow_session or deny, not {other:?}")),
            };
            let mut body = json!({ "reply": reply });
            if let Some(message) = answer.reason.as_ref().filter(|_| reply == "reject") {
                body["message"] = json!(message);
            }
            return Ok(Some(Reply { path: format!("/permission/{id}/reply"), body: Some(body) }));
        };
        if answer.values.is_empty() {
            return Ok(Some(Reply { path: format!("/question/{id}/reject"), body: None }));
        }
        let mut answers = vec![Vec::new(); count];
        for d in self.decisions.values().filter(|d| &d.request_id == id) {
            if let RequestKind::Question { index: i, .. } = d.kind
                && let Some(slot) = answers.get_mut(i)
            {
                match (&d.answer, i == index) {
                    (_, true) => slot.clone_from(&answer.values),
                    (Some(a), false) => slot.clone_from(a),
                    (None, false) => return Ok(None),
                }
            }
        }
        Ok(Some(Reply { path: format!("/question/{id}/reply"), body: Some(json!({ "answers": answers })) }))
    }

    pub fn record_answer(&mut self, w: &DomWriter, decision: NodeId, answer: &Answer) -> Result<()> {
        let pending = self.decisions.get_mut(&decision).filter(|d| d.waiting).ok_or_else(|| unknown_decision(decision))?;
        let rejected = answer.values.is_empty() && matches!(pending.kind, RequestKind::Question { .. });
        pending.waiting = false;
        pending.answer = Some(answer.values.clone());
        let (turn, request_id) = (pending.turn, pending.request_id.clone());
        self.ledger.answered(decision);
        if rejected {
            if !answer.by.is_empty() {
                w.set(decision, attr::BY, answer.by.as_str())?;
            }
            w.close(decision, DecisionStatus::Cancelled)?;
            return self.request_closed(w, &request_id);
        }
        w.answer(decision, answer.values.clone(), &answer.by, answer.reason.as_deref())?;
        self.resume_turn(w, turn)
    }

    fn resume_turn(&self, w: &DomWriter, turn: Option<NodeId>) -> Result<()> {
        match turn {
            Some(node) if turn == self.active() && !self.decisions.values().any(|d| d.waiting && d.turn == turn) => w.set(node, attr::STATUS, TurnStatus::Running),
            _ => Ok(()),
        }
    }

    fn waiting_on(&self, request_id: &str) -> Vec<NodeId> {
        self.decisions.iter().filter(|(_, d)| d.waiting && d.request_id == request_id).map(|(n, _)| *n).collect()
    }

    fn replied(&mut self, w: &DomWriter, request_id: &str, values: impl Fn(usize) -> Vec<String>) -> Result<()> {
        for node in self.waiting_on(request_id) {
            let index = if let RequestKind::Question { index, .. } = self.decisions[&node].kind { index } else { 0 };
            let answer = values(index);
            if !answer.is_empty() {
                self.record_answer(w, node, &Answer { values: answer, reason: None, by: String::new() })?;
            }
        }
        Ok(())
    }

    fn request_closed(&mut self, w: &DomWriter, request_id: &str) -> Result<()> {
        let mut turns = Vec::new();
        for node in self.waiting_on(request_id) {
            w.close(node, DecisionStatus::Cancelled)?;
            let pending = self.decisions.get_mut(&node).expect("listed");
            pending.waiting = false;
            turns.push(pending.turn);
            self.ledger.answered(node);
        }
        turns.into_iter().try_for_each(|turn| self.resume_turn(w, turn))
    }

    pub fn from_dom(dom: &Dom) -> Result<Self> {
        let Some(root) = dom.root() else { return fail(Errc::Parse, "the session DOM is empty") };
        let s = |a: &str| root.str_attr(a).map(str::to_owned);
        let mut m = Mapper::new(root.id, s(attr::MODEL), s(attr::NATIVE_ID).unwrap_or_default(), s(X_OC).unwrap_or_default(), s(attr::TITLE), s(X_REVERT));
        m.ledger = TurnLedger::from_dom(dom);
        for child in dom.children(root.id) {
            match child.kind {
                K::Turn => m.index_turn(dom, child),
                K::Todo => {
                    let status = child.str_attr(X_STATUS).map(str::to_owned).unwrap_or_else(|| match child.str_attr(attr::STATE) {
                        Some("done") => "completed".to_owned(),
                        other => other.unwrap_or("pending").to_owned(),
                    });
                    let priority = child.str_attr(X_PRIORITY).unwrap_or_default().to_owned();
                    m.todos.push((child.id, Todo { content: child.text.clone(), status, priority }));
                }
                K::Compaction => {
                    let last = child.attr(attr::COVERS).and_then(Value::as_list).and_then(|l| l.iter().filter_map(Value::as_int).max());
                    if let Some(at) = last.and_then(|n| m.turn_seq.iter().position(|t| Value::from(*t) == Value::Int(n))) {
                        m.covered = at + 1;
                    }
                }
                _ => {}
            }
        }
        if let Some(turn) = m.active().and_then(|turn| dom.get(turn)) {
            m.current.last_ts = turn.int_attr(attr::STARTED).unwrap_or(0);
        }
        Ok(m)
    }

    fn index_turn(&mut self, dom: &Dom, turn: &Node) {
        self.turn_seq.push(turn.id);
        if let Some(id) = turn.str_attr(attr::ID) {
            self.turns.insert(id.to_owned(), turn.id);
            let oc = turn.str_attr(X_OC).unwrap_or_default().to_owned();
            self.messages.insert(id.to_owned(), Msg { turn: turn.id, user: true, ext: None, oc, model: None, compacted: true });
        }
        for node in dom.children(turn.id) {
            let message = node.str_attr(X_MESSAGE).unwrap_or_default().to_owned();
            let oc = node.str_attr(X_OC).unwrap_or_default().to_owned();
            let (id, oc, kind) = match node.kind {
                K::Ext if node.str_attr(attr::TYPE) == Some(EXT_MESSAGE) => {
                    let model = model_at(&parse_object(&node.text).unwrap_or(Json::Null), "/providerID", "/modelID");
                    self.messages.insert(message, Msg { turn: turn.id, user: false, ext: Some(node.id), oc: node.text.clone(), model, compacted: true });
                    continue;
                }
                K::Ext if matches!(node.str_attr(attr::TYPE), Some(EXT_PART | super::CONTEXT_PART)) => (node.str_attr(X_PART), node.str_attr(X_FILE).unwrap_or_default().to_owned(), PartKind::Ext { node: node.id, text: node.text.clone() }),
                K::Message => {
                    let status = node.str_attr(attr::STATUS).and_then(MessageStatus::parse).unwrap_or(MessageStatus::Done);
                    (node.str_attr(attr::ID), oc, PartKind::Text { node: node.id, text: node.text.clone(), status })
                }
                K::Call => {
                    let Some(input) = dom.children_of_kind(node.id, K::Input).next() else { continue };
                    let job = dom.children_of_kind(node.id, K::Job).next();
                    if let Some(call_id) = node.str_attr(attr::CALL_ID) {
                        self.calls.insert(call_id.to_owned(), (node.id, turn.id));
                    }
                    if let Some(job) = job
                        && let Some(child) = job.str_attr(X_NATIVE_SESSION)
                    {
                        let running = job.str_attr(attr::STATUS) == Some("running");
                        let entry = self.children.entry(child.to_owned()).or_default();
                        (entry.job, entry.call, entry.turn) = (Some(job.id), Some(node.id), running.then_some(turn.id));
                    }
                    dom.children_of_kind(node.id, K::Decision).for_each(|decision| self.index_decision(decision, turn.id));
                    let result = dom.children_of_kind(node.id, K::Result).next().map(|r| (r.id, r.text.clone()));
                    let status = node.str_attr(attr::STATUS).and_then(CallStatus::parse).unwrap_or(CallStatus::Done);
                    let (title, started, ended) = (node.str_attr(attr::TITLE).map(str::to_owned), node.int_attr(attr::STARTED), node.int_attr(attr::ENDED));
                    let call = Call { node: node.id, input: input.id, input_text: input.text.clone(), result, status, title, started, ended, job: job.map(|j| j.id) };
                    (node.str_attr(X_PART), oc, PartKind::Call(call))
                }
                K::Decision => {
                    self.index_decision(node, turn.id);
                    continue;
                }
                _ => continue,
            };
            if let Some(id) = id {
                self.parts.insert(id.to_owned(), Part { turn: turn.id, message, oc, kind });
            }
        }
    }

    fn index_decision(&mut self, node: &Node, turn: NodeId) {
        let Some(request_id) = node.str_attr(attr::REQUEST_ID) else { return };
        let kind = match node.str_attr(attr::KIND) {
            Some("question") => RequestKind::Question { index: node.int_attr(X_INDEX).and_then(|i| usize::try_from(i).ok()).unwrap_or(0), count: 0 },
            _ => RequestKind::Permission,
        };
        let answer = node.attr(attr::ANSWER).map(|a| a.str_items().map(str::to_owned).collect());
        let waiting = node.str_attr(attr::STATUS) == Some("waiting");
        self.decisions.insert(node.id, Pending { request_id: request_id.to_owned(), kind, turn: Some(turn), waiting, answer });
        let count = self.decisions.values().filter(|d| d.request_id == request_id).count();
        for d in self.decisions.values_mut().filter(|d| d.request_id == request_id) {
            if let RequestKind::Question { count: c, .. } = &mut d.kind {
                *c = count;
            }
        }
    }
}

fn new_call(w: &DomWriter, turn: NodeId, id: &str, message: &str, tool: &ToolState) -> Result<Call> {
    let at = tool.started.unwrap_or_else(|| w.now());
    let mut attrs: Attrs = vec![(attr::TOOL, tool.tool.into()), (attr::CALL_ID, tool.call_id.into()), (attr::STATUS, tool.status.into())];
    attrs.extend([(attr::STARTED, at.into()), (X_PART, id.into()), (X_MESSAGE, message.into())]);
    attrs.extend(tool.title.map(|title| (attr::TITLE, title.into())));
    attrs.extend(tool.ended.map(|ended| (attr::ENDED, ended.into())));
    attrs.extend((!tool.oc.is_empty()).then(|| (X_OC, tool.oc.as_str().into())));
    let w = w.at(at);
    let node = w.insert(turn, K::Call, attrs, "")?;
    let input = w.insert(node, K::Input, Attrs::new(), tool.input.as_str())?;
    let result = tool.output.map(|(text, is_error)| Ok::<_, Error>((insert_result(&w.at(tool.ended.unwrap_or(at)), node, text, is_error)?, text.to_owned()))).transpose()?;
    let title = tool.title.map(str::to_owned);
    Ok(Call { node, input, input_text: tool.input.clone(), result, status: tool.status, title, started: Some(at), ended: tool.ended, job: None })
}

fn insert_result(w: &DomWriter, call: NodeId, text: &str, is_error: bool) -> Result<NodeId> {
    let attrs: Attrs = is_error.then(|| (attr::IS_ERROR, Value::Bool(true))).into_iter().collect();
    w.insert(call, K::Result, attrs, text)
}

fn update_call(w: &DomWriter, call: &mut Call, oc: &mut String, tool: &ToolState) -> Result<()> {
    sync_text(w, call.input, &mut call.input_text, &tool.input)?;
    if let Some(title) = tool.title.filter(|t| Some(*t) != call.title.as_deref()) {
        w.set(call.node, attr::TITLE, title)?;
        call.title = Some(title.to_owned());
    }
    if let Some(started) = tool.started.filter(|s| Some(*s) != call.started) {
        w.set(call.node, attr::STARTED, started)?;
        call.started = Some(started);
    }
    match (tool.output, &mut call.result) {
        (Some((text, _)), Some((node, current))) => sync_text(w, *node, current, text)?,
        (Some((text, is_error)), result @ None) => *result = Some((insert_result(&w.at(tool.ended.unwrap_or_else(|| w.now())), call.node, text, is_error)?, text.to_owned())),
        (None, _) => {}
    }
    if let Some(ended) = tool.ended.filter(|e| Some(*e) != call.ended) {
        w.set(call.node, attr::ENDED, ended)?;
        call.ended = Some(ended);
    }
    if call.status != CallStatus::Cancelled {
        sync_attr(w, call.node, attr::STATUS, &mut call.status, tool.status)?;
    }
    if *oc != tool.oc {
        w.set(call.node, X_OC, tool.oc.as_str())?;
        oc.clone_from(&tool.oc);
    }
    Ok(())
}
