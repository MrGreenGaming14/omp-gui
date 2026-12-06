#[doc(hidden)]
pub mod child_decisions;
#[doc(hidden)]
pub mod launch_review;
#[doc(hidden)]
pub mod session_tools;

use omgui_ui_session::sessions::StateAccess as _;
use crate::tools::{StateAccess as _, jam};
use std::collections::{HashMap, HashSet, VecDeque};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use iced::{Subscription, Task};
use omgui_bus::{SessionId, SessionWriter};
use omgui_contracts::harness::{AccessLevel, LaunchReviewFile, Prompt, SessionConfig, check_delegation_limits, same_launch_review};
use omgui_contracts::tools::{CallCtx, ToolOutput, ToolSpec};
use omgui_core::{CallStatus, Dom, Draft, ElementKind, JobKind, JobStatus, MessageKind, Node, NodeId, PatchSink, Role, TurnStatus, Value, attr};
use omgui_mcp::{HttpHost, ToolServer};
use omgui_settings::app::ConfigStore;
use omgui_settings::models::selector::{Selector, THINKING_LEVELS};
use omgui_util::{LockExt, time::now_ms};
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};
use serde_json::{Value as Json, json};
use tokio::sync::{mpsc, oneshot, watch};

use omgui_ui_core::app::{App, Message};
use omgui_ui_session::sessions::{self, Change, Spawn, SpawnStart, Target};
use omgui_ui_core::watch::{PtrKey, Source};

#[derive(Clone, Debug, Default, Deserialize, Serialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum Isolation { #[default] Shared, Worktree }

#[derive(Clone, Debug, Default, Deserialize, Serialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum Mode { #[default] Wait, Async }

#[derive(Clone, Debug, Deserialize, Serialize, JsonSchema)]
#[serde(deny_unknown_fields)]
#[doc(hidden)]
pub struct Delegate {
    pub task: String,
    pub harness: String,
    pub title: Option<String>,
    pub model: Option<String>,
    pub effort: Option<String>,
    pub role: Option<String>,
    pub access: Option<String>,
    #[serde(default)]
    pub isolation: Isolation,
    #[serde(default)]
    pub mode: Mode,
    #[serde(default)]
    pub answer_by: child_decisions::AnswerBy,
    pub timeout_ms: Option<u64>,
    pub request_id: Option<String>,
}

#[derive(Clone, Debug)]
pub enum Operation { Capabilities, Delegate(Delegate), Status(String), Cancel(String), Answer(child_decisions::Args), Question(child_decisions::QuestionArgs), Session(session_tools::Operation), Jam(jam::Op), Wake(String, Arc<Mutex<Delivery>>), LaunchReview(String) }

pub type Outcome = Result<(String, watch::Receiver<Json>, Arc<Mutex<Delivery>>), &'static str>;

#[derive(Clone, Debug)]
pub enum Reply { Capabilities(Json), Delegate(Outcome), Status(Result<Json, &'static str>), Cancel(Result<Json, &'static str>), Answer(Result<Json, &'static str>), Question(Result<Json, &'static str>), Session(Result<session_tools::Answer, &'static str>), Jam(Result<String, String>) }

use omgui_ui_session::sessions::delegation::{DelegatedSend, Delivery};

#[derive(Clone, Debug)]
pub struct Request {
    pub session: String,
    pub operation: Operation,
    pub reply: Arc<Mutex<Option<oneshot::Sender<Reply>>>>,
    pub retries: u8,
}

impl Request {
    fn reply(&self, value: Reply) -> bool {
        self.reply.locked().take().is_some_and(|reply| reply.send(value).is_ok())
    }

    fn has_listener(&self) -> bool {
        self.reply.locked().as_ref().is_some_and(|reply| !reply.is_closed())
    }
}

pub struct Requests(Arc<tokio::sync::Mutex<mpsc::Receiver<Request>>>);

impl Source for Requests {
    type Item = Request;
    async fn next(&mut self) -> Option<Request> { self.0.lock().await.recv().await }
}

pub struct Child {
    parent: String,
    job: NodeId,
    writer: ParentJournal,
    pub status: watch::Sender<Json>,
    delivery: Arc<Mutex<Delivery>>,
    answer_by: child_decisions::AnswerBy,
    opening_send: bool,
    pub follow_up: bool,
    previous_turn: Option<NodeId>,
    announced: HashSet<NodeId>,
    pub question: Option<(NodeId, Request)>,
    board_join: Option<(String, String)>,
}

pub struct PendingResult { id: String, delivery: Arc<Mutex<Delivery>> }

pub struct Interop {
    pub host: Option<Arc<HttpHost>>,
    callers: Arc<Mutex<HashMap<String, CallCtx>>>,
    send: mpsc::Sender<Request>,
    pub recv: Arc<tokio::sync::Mutex<mpsc::Receiver<Request>>>,
    pub live: HashMap<String, Child>,
    pub idle: HashMap<String, Child>,
    pub pending: HashMap<String, VecDeque<PendingResult>>,
    launches: HashMap<String, launch_review::Pending>,
    session_tools: session_tools::State,
}

impl Default for Interop {
    fn default() -> Self {
        let (send, recv) = mpsc::channel(32);
        Self { host: None, callers: Default::default(), send, recv: Arc::new(tokio::sync::Mutex::new(recv)), live: HashMap::new(), idle: HashMap::new(), pending: HashMap::new(), launches: HashMap::new(), session_tools: Default::default() }
    }
}

pub fn response(value: Json) -> ToolOutput { ToolOutput::text(value.to_string()) } // lint:allow MCP tool response payload
pub fn problem(code: &str) -> ToolOutput { ToolOutput::error(json!({"code":code}).to_string()) }

pub async fn submit(send: mpsc::Sender<Request>, session: String, operation: Operation) -> Option<Reply> {
    let (reply, recv) = oneshot::channel();
    let request = Request { session, operation, reply: Arc::new(Mutex::new(Some(reply))), retries: 0 };
    send.try_send(request).ok()?;
    recv.await.ok()
}

pub fn working(id: &str) -> Json { json!({"id": id, "status": "working"}) }

pub fn terminal(result: &Json) -> bool { matches!(result["status"].as_str(), Some("done" | "failed" | "cancelled" | "detached")) }

#[doc(hidden)]
pub async fn delegate_result(send: mpsc::Sender<Request>, parent: String, id: String, mut status: watch::Receiver<Json>, delivery: Arc<Mutex<Delivery>>, mode: Mode, timeout: Duration) -> Json {
    if matches!(mode, Mode::Async) {
        let current = status.borrow();
        if terminal(&current) {
            *delivery.locked() = Delivery::Acknowledged;
            return current.clone();
        }
        return working(&id);
    }
    let result = match tokio::time::timeout(timeout, status.wait_for(|value| {
        terminal(value) || value["status"] == "waiting_for_input"
    })).await {
        Ok(Ok(result)) => result.clone(),
        _ => working(&id),
    };
    if terminal(&result) {
        *delivery.locked() = Delivery::Acknowledged;
        return result;
    }
    {
        let mut delivery = delivery.locked();
        if *delivery != Delivery::Waiting { return result; }
        *delivery = Delivery::Wake;
    }
    let request = Request { session: parent, operation: Operation::Wake(id.clone(), delivery), reply: Default::default(), retries: 0 };
    // Hand off even if the ordinary tool queue is full, without extending the caller's wait.
    if let Err(mpsc::error::TrySendError::Full(request)) = send.try_send(request) {
        tokio::spawn(async move { let _ = send.send(request).await; });
    }
    result
}

impl Interop {
    pub fn server(&self, config: ConfigStore) -> ToolServer {
        ToolServer::new(self.tools(config), "loa")
    }

    pub fn tools(&self, config: ConfigStore) -> Vec<ToolSpec> {
        let callers = Arc::clone(&self.callers);
        let info = ToolSpec {
            name: "session_info".into(),
            description: "Read the calling session's identity, harness, approval mode and parent.".into(),
            input_schema: json!({"type":"object","properties":{},"additionalProperties":false}),
            read_only: true,
            destructive: false,
            run: Arc::new(move |caller, _| {
                let ctx = callers.locked().get(&caller.session_id).cloned();
                let output = match ctx {
                    Some(ref ctx) if !config.load().is_ok_and(|config| {
                        ctx.harness.as_deref().is_some_and(|harness| config.interop.inject(harness))
                    }) => problem("interop_disabled"),
                    Some(ctx) => response(json!({
                        "session": ctx.session_id, "harness": ctx.harness,
                        "approval_mode": ctx.approval_mode, "parent": ctx.parent,
                    })),
                    None => problem("parent_not_active"),
                };
                Box::pin(async move { Ok(output) })
            }),
        };
        let send = self.send.clone();
        let caps = ToolSpec::typed("interop_capabilities", "List available delegation targets, known models and grantable access.", move |ctx, _: NoArgs| {
            let send = send.clone();
            async move {
                let result = submit(send, ctx.session_id, Operation::Capabilities).await;
                Ok(match result {
                    Some(Reply::Capabilities(value)) if value.get("code").is_some() => ToolOutput::error(value.to_string()),
                    Some(Reply::Capabilities(value)) => response(value),
                    _ => problem("interop_busy"),
                })
            }
        }).read_only();
        let send = self.send.clone();
        let delegate = ToolSpec::typed("delegate", "Start a child session in your project to run a task. Use interop_capabilities to see available targets and access. Set answer_by to parent to receive and answer the child’s questions.", move |ctx, args: Delegate| {
            let send = send.clone();
            async move {
                let timeout = Duration::from_millis(args.timeout_ms.unwrap_or(45_000).min(45_000));
                let mode = args.mode.clone();
                let result = submit(send.clone(), ctx.session_id.clone(), Operation::Delegate(args)).await;
                let output = match result {
                    Some(Reply::Delegate(Ok((id, status, delivery)))) => {
                        response(delegate_result(send, ctx.session_id, id, status, delivery, mode, timeout).await)
                    }
                    Some(Reply::Delegate(Err(code))) => problem(code),
                    _ => problem("interop_busy"),
                };
                Ok(output)
            }
        });
        let send = self.send.clone();
        let status = ToolSpec::typed("task_status", "Read a delegated task’s status and acknowledge its result when it finishes.", move |ctx, args: TaskId| {
            let send = send.clone();
            async move { Ok(match submit(send, ctx.session_id, Operation::Status(args.id)).await {
                Some(Reply::Status(Ok(value))) => response(value),
                Some(Reply::Status(Err(code))) => problem(code),
                _ => problem("interop_busy"),
            }) }
        }).read_only();
        let send = self.send.clone();
        let cancel = ToolSpec::typed("task_cancel", "Interrupt and close a task you delegated, including its descendants.", move |ctx, args: TaskId| {
            let send = send.clone();
            async move { Ok(match submit(send, ctx.session_id, Operation::Cancel(args.id)).await {
                Some(Reply::Cancel(Ok(value))) => response(value),
                Some(Reply::Cancel(Err(code))) => problem(code),
                _ => problem("interop_busy"),
            }) }
        }).destructive();
        let mut tools = vec![info, caps, delegate, status, cancel, child_decisions::spec(&self.send)];
        tools.extend(session_tools::specs(&self.send));
        tools.extend(jam::specs(&self.send));
        tools
    }

    pub fn delegated_tools(&self, config: ConfigStore) -> Vec<ToolSpec> {
        let mut tools = self.tools(config);
        tools.push(child_decisions::question_spec(&self.send));
        tools
    }

    pub fn register(&self, config: &mut SessionConfig, target: &Target<'_>, parent: Option<String>, settings: ConfigStore) {
        let approval_mode = config.delegated_access.map(|access| access.as_str().to_owned()).or_else(|| config.approval_mode.clone());
        let ctx = CallCtx {
            session_id: config.session_id.clone(),
            harness: Some(target.harness.to_owned()),
            approval_mode,
            parent,
        };
        self.callers.locked().insert(ctx.session_id.clone(), ctx.clone());
        if target.capabilities.mcp_servers && let Some(host) = &self.host {
            host.forget(&ctx.session_id);
            config.mcp_servers.push(host.spec("loa", "loa", &host.token(ctx)));
            config.allowed_tools.extend(self.tools(settings).into_iter()
                .filter(|tool| tool.read_only)
                .map(|tool| format!("mcp__loa__{}", tool.name)));
        }
    }

    pub fn forget(&self, session: &str) {
        self.callers.locked().remove(session);
        if let Some(host) = &self.host { host.forget(session); }
    }

    pub fn subscription(&self) -> Subscription<Message> {
        let recv = Arc::clone(&self.recv);
        omgui_ui_core::watch::watch(PtrKey(&self.recv), move || Requests(recv), |request| Some(Message::from(super::Msg::Interop(request))))
    }
}

#[derive(Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct NoArgs {}

#[derive(Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct TaskId { id: String }

pub fn source_access(mode: Option<&str>, harness: &str, dom: &Dom) -> AccessLevel {
    use AccessLevel::{Ask, Edits, Full, ReadOnly};
    let Some(root) = dom.root() else { return ReadOnly; };
    if root.attr(attr::MODE).is_some() && root.str_attr(attr::MODE) != Some("normal") { return ReadOnly; }
    if root.attr(attr::DELEGATED_ACCESS).is_some() {
        return root.str_attr(attr::DELEGATED_ACCESS).and_then(|access| AccessLevel::parse(access).ok()).unwrap_or(ReadOnly);
    }
    // A fork has a parent session but is not a delegation. Incomplete delegation
    // lineage, on the other hand, must not fall back to the user's broader mode.
    if root.attr(attr::PARENT_CALL).is_some() || (root.attr(attr::PARENT_SESSION).is_some() && root.attr(attr::FORKED_AT).is_none()) { return ReadOnly; }
    // Only OMP uses the app's approval setting. Other source modes are harness-owned.
    match (harness, mode) {
        ("omp", Some("yolo")) => Full,
        ("omp", Some("write")) => Edits,
        ("omp", Some("always-ask" | "always-ask-cached") | None) => Ask,
        _ => ReadOnly,
    }
}

#[doc(hidden)]
pub fn caller_access(app: &App, id: &str, config: Option<&omgui_settings::app::Config>) -> Result<AccessLevel, &'static str> {
    let caller = app.tools().interop.callers.locked().get(id).cloned().ok_or("parent_not_active")?;
    let session = app.sessions().get(id).filter(|session| session.is_local() && session.harness.is_some()).ok_or("parent_not_active")?;
    let harness = caller.harness.as_deref().ok_or("parent_not_active")?;
    if !config.is_some_and(|config| config.interop.inject(harness)) { return Err("interop_disabled"); }
    Ok(session.with_journal(|dom| source_access(caller.approval_mode.as_deref(), harness, dom)))
}

pub fn handle(app: &mut App, request: Request) -> Task<Message> {
    if let Operation::Wake(id, delivery) = &request.operation {
        return queue_result(app, &request.session, id, delivery.clone());
    }
    if let Operation::LaunchReview(id) = &request.operation {
        return launch_review::settle(app, id);
    }
    let config = app.services.config.load().ok();
    if let Operation::Answer(args) = &request.operation {
        let result = caller_access(app, &request.session, config.as_ref())
            .and_then(|access| child_decisions::answer(app, &request, args, access));
        return match result {
            Ok(task) => task,
            Err(code) => { request.reply(Reply::Answer(Err(code))); Task::none() }
        };
    }
    if let Operation::Question(args) = &request.operation {
        if let Err(code) = caller_access(app, &request.session, config.as_ref())
            .and_then(|_| child_decisions::raise(app, &request, args))
        {
            request.reply(Reply::Question(Err(code)));
        }
        return Task::none();
    }
    let mut request = match request {
        Request { session, operation: Operation::Jam(op), reply, .. } => {
            let (result, task) = match caller_access(app, &session, config.as_ref()) {
                Ok(_) => jam::handle(app, &session, op),
                Err(code) => (Err(code.to_owned()), Task::none()),
            };
            if let Some(reply) = reply.locked().take() { let _ = reply.send(Reply::Jam(result)); }
            return task;
        }
        request => request,
    };
    let result = (|| {
        let access = caller_access(app, &request.session, config.as_ref())?;
        let policy = &config.as_ref().ok_or("interop_disabled")?.interop;
        match &request.operation {
            Operation::Capabilities => {
                let targets: Vec<_> = app.services.harnesses.list.iter().filter(|h| h.available && policy.target(&h.id)).filter_map(|target| {
                    let levels: Vec<_> = target.adapter.delegation_access().iter().copied().filter(|level| *level <= access).map(AccessLevel::as_str).collect();
                    (!levels.is_empty()).then(|| json!({
                        "harness": target.id, "access": levels,
                        "models": omgui_ui_session::hooks::delegation_models(app, &target.id),
                    }))
                }).collect();
                Ok((Reply::Capabilities(json!({"caller_access":access.as_str(),"targets":targets})), Task::none()))
            }
            Operation::Delegate(args) => start(app, &request.session, args, policy, access),
            Operation::Status(id) => task_status(app, &request.session, id, access).map(|status| (Reply::Status(Ok(status)), Task::none())),
            Operation::Cancel(id) => task_cancel(app, &request.session, id, access).map(|(status, task)| (Reply::Cancel(Ok(status)), task)),
            Operation::Session(operation) => session_tools::handle(app, &request.session, operation, access).map(|(answer, task)| (Reply::Session(Ok(answer)), task)),
            Operation::Wake(..) | Operation::Answer(..) | Operation::Question(..) | Operation::Jam(..) | Operation::LaunchReview(..) => unreachable!(),
        }
    })();
    match result {
        Ok((reply, task)) => { request.reply(reply); task }
        Err("parent_call_pending") if request.retries < 80 => {
            request.retries += 1;
            Task::perform(tokio::time::sleep(Duration::from_millis(25)), move |()| Message::from(super::Msg::Interop(request.clone())))
        }
        Err(code) => {
            request.reply(match &request.operation {
                Operation::Delegate(_) => Reply::Delegate(Err(code)),
                Operation::Capabilities => Reply::Capabilities(json!({"code":code})),
                Operation::Status(_) => Reply::Status(Err(code)),
                Operation::Cancel(_) => Reply::Cancel(Err(code)),
                Operation::Session(_) => Reply::Session(Err(code)),
                Operation::Wake(..) | Operation::Answer(..) | Operation::Question(..) | Operation::Jam(..) | Operation::LaunchReview(..) => unreachable!(),
            });
            Task::none()
        }
    }
}

pub fn start(app: &mut App, parent_id: &str, args: &Delegate, policy: &omgui_settings::app::InteropSettings, caller_access: AccessLevel) -> Result<(Reply, Task<Message>), &'static str> {
    let parent = app.sessions().get(parent_id).ok_or("parent_not_active")?;
    let writer = parent.writer.clone().ok_or("parent_not_active")?;
    if let Some(session) = args.request_id.as_deref().and_then(|id| writer.with_dom(|dom| prior_request(dom, id))) {
        let (updates, delivery) = match app.tools().interop.live.get(&session).filter(|child| !child.follow_up && child.parent == parent_id) {
            Some(child) => (child.status.subscribe(), child.delivery.clone()),
            None => {
                let status = acknowledge_opening_result(app, &writer, parent_id, &session)?;
                (watch::channel(status).1, Arc::new(Mutex::new(Delivery::Acknowledged)))
            }
        };
        return Ok((Reply::Delegate(Ok((session, updates, delivery))), Task::none()));
    }
    let (reply, task) = start_job(app, parent_id, ParentJournal::Open(writer), false, args, None, policy, caller_access, |app, _, role| {
        let mut prompt = format!("Act as the {role} sub-agent.\n\n{}", args.task.trim());
        append_jam_prompt(&mut prompt, super::jam::first_prompt(app, parent_id));
        Ok(prompt)
    })?;
    if let Some(root) = super::jam::root_of(app, parent_id) {
        let label = super::jam::label_slug(args.role.as_deref().or(args.title.as_deref()).unwrap_or("agent"));
        app.tools_mut().interop.live.get_mut(&reply.0).unwrap().board_join = Some((root, label));
    }
    Ok((Reply::Delegate(Ok(reply)), task))
}

pub(super) fn start_run_node(
    app: &mut App, root: &str, args: &Delegate, cwd: Option<&str>, policy: &omgui_settings::app::InteropSettings,
    prompt: impl FnOnce(&mut App, &str) -> Result<String, &'static str>,
) -> Result<(String, Task<Message>), &'static str> {
    if args.harness != "omp" { return Err("target_access_unsupported"); }
    if !policy.inject("omp") { return Err("target_disabled"); }
    if app.sessions().get(root).is_some_and(|session| !session.is_local() || session.writer.is_none()) {
        return Err("parent_not_active");
    }
    let board = app.services.boards.load(root).map_err(|_| "board_unavailable")?;
    let board_cap = match board.permissions.as_deref() {
        None | Some("ask") => AccessLevel::Ask,
        Some("tools") => AccessLevel::Edits,
        Some("full") => AccessLevel::Full,
        Some(_) => return Err("unknown_board_permissions"),
    };
    let writer = ParentJournal::Stored(Arc::clone(&app.services.library), root.to_owned());
    let ((id, _, _), task) = start_job(app, root, writer, true, args, cwd, policy, board_cap, |app, id, _| prompt(app, id))?;
    Ok((id, task))
}

fn run_source_access(app: &App, id: &str, dom: &Dom, root: &Node) -> AccessLevel {
    let harness = root.str_attr(attr::HARNESS).unwrap_or_default();
    let configured = omgui_ui_session::harness::configured_access(app, harness);
    let configured = source_access(configured.map(|preference| preference.mode.as_str()), harness, dom);
    // Disk-only leads use the current explicit app preference and their saved session restrictions.
    // A live lead must also have launched with that much authority; a pending upgrade isn't enough.
    let Some(live) = app.sessions().get(id).and_then(sessions::Session::live_harness) else {
        return configured;
    };
    if live.harness() != harness { return AccessLevel::ReadOnly; }
    let callers = app.tools().interop.callers.locked();
    let Some(caller) = callers.get(id).filter(|caller| caller.harness.as_deref() == Some(harness)) else {
        return AccessLevel::ReadOnly;
    };
    configured.min(source_access(caller.approval_mode.as_deref(), harness, dom))
}

pub(super) fn append_jam_prompt(prompt: &mut String, board: Option<String>) {
    if let Some(board) = board {
        prompt.push_str("\n\n");
        prompt.push_str(&board);
    }
}

// Graphs can run before their root is opened. Leave normal session recovery to the lifecycle.
enum ParentJournal {
    Open(Arc<SessionWriter>),
    Stored(Arc<omgui_session::library::Library>, String),
}

impl ParentJournal {
    fn read<T>(&self, read: impl FnOnce(&Dom) -> T) -> omgui_util::error::Result<T> {
        match self {
            Self::Open(writer) => Ok(writer.with_dom(read)),
            Self::Stored(library, id) => match library.live(id) {
                Some(live) => Ok(live.writer.with_dom(read)),
                None => Ok(read(library.load(id)?.as_ref())),
            },
        }
    }

    fn with_dom<T: Default>(&self, read: impl FnOnce(&Dom) -> T) -> T {
        self.read(read).unwrap_or_default()
    }

    fn commit(&self, draft: Draft) -> omgui_util::error::Result<omgui_core::Patch> {
        match self {
            Self::Open(writer) => writer.commit(draft),
            Self::Stored(library, id) => library.commit(id, draft),
        }
    }
}

fn start_job(
    app: &mut App, parent_id: &str, writer: ParentJournal, graph: bool, args: &Delegate, dir: Option<&str>,
    policy: &omgui_settings::app::InteropSettings, access_cap: AccessLevel,
    make_prompt: impl FnOnce(&mut App, &str, &str) -> Result<String, &'static str>,
) -> Result<((String, watch::Receiver<Json>, Arc<Mutex<Delivery>>), Task<Message>), &'static str> {
    if !policy.target(&args.harness) { return Err("target_disabled"); }
    let adapter = app.services.harnesses.runnable(&args.harness).ok_or("target_unavailable")?;
    let requested = match args.access.as_deref() {
        Some(value) => {
            let level = AccessLevel::parse(value).map_err(|_| "unknown_access_level")?;
            if graph && level.as_str() != value { return Err("unknown_access_level"); }
            Some(level)
        }
        None => graph.then_some(AccessLevel::ReadOnly),
    };
    let (access, call, container, cwd, project) = writer.read(|dom| -> Result<_, &'static str> {
        let root = dom.root().ok_or("parent_not_active")?;
        let limit = if graph { access_cap.min(run_source_access(app, parent_id, dom, root)) } else { access_cap };
        let access = limit.for_child(requested, adapter.delegation_access()).map_err(|error|
            if error.msg == "access_escalation_denied" { "access_escalation_denied" } else { "target_access_unsupported" })?;
        validate(args)?;
        let call = if graph { None } else { Some(call_node(dom, args).ok_or("parent_call_pending")?) };
        let cwd = root.str_attr(attr::CWD).filter(|cwd| !cwd.is_empty()).ok_or("parent_cwd_unavailable")?;
        Ok((access, call, call.unwrap_or(root.id), PathBuf::from(cwd), root.str_attr(attr::PROJECT).map(str::to_owned)))
    }).map_err(|_| "parent_not_active")??;
    if !cwd.is_absolute() || !cwd.is_dir() { return Err("parent_cwd_unavailable"); }
    if app.sessions().starting.is_some() { return Err("session_starting"); }
    let id = sessions::new_session_id();
    check_capacity(app, parent_id, &id, policy, graph)?;
    let role = args.role.as_deref().unwrap_or("general");
    let title = args.title.as_deref().map(str::trim).filter(|title| !title.is_empty()).unwrap_or(role);
    let config = SessionConfig {
        session_id: id.clone(), node: app.services.node.key.clone(), cwd: cwd.clone(), project,
        private_dir: Some(app.services.dirs.delegated_harness(&id)),
        executable: app.services.harnesses.get(&args.harness).and_then(|h| h.executable.clone()),
        model: args.model.clone(), effort: args.effort.clone(), delegated_access: Some(access), named: true,
        ..Default::default()
    };
    let text = make_prompt(app, &id, role)?;
    let prompt = Prompt { text, by: if graph { "jam" } else { "delegate" }.into(), ..Default::default() };
    // Review the folder the child will actually start in: `dir` moves it to another checkout of the repository.
    let review_cwd = dir.and_then(|dir| repository_checkout(&cwd, dir).ok()).unwrap_or_else(|| cwd.clone());
    let review = adapter.launch_review(&review_cwd).map_err(|_| "launch_review_failed")?;
    let decision = (!review.is_empty()).then(|| launch_review::raise(app, &writer, parent_id, &args.harness, &review)).transpose()?;
    let mut attrs = vec![(attr::KIND, JobKind::Subagent.into()), (attr::STATUS, JobStatus::Running.into()),
        (attr::ID, Value::from(id.as_str())), (attr::SESSION, id.as_str().into()), (attr::DELEGATED_ACCESS, access.as_str().into()), (attr::TITLE, title.into()), (attr::AGENT, role.into()), (attr::STARTED, now_ms().into())];
    attrs.push((attr::HARNESS, args.harness.as_str().into()));
    attrs.extend(args.model.as_deref().map(|model| (attr::MODEL, model.into())));
    attrs.extend(call.map(|call| (attr::CALL, call.into())));
    attrs.extend(args.request_id.as_deref().map(|value| (attr::REQUEST_ID, value.into())));
    let job = writer.commit(Draft::insert(container, ElementKind::Job, attrs, "")).map_err(|_| "parent_journal_unavailable")?.node;
    let (status, updates) = watch::channel(working(&id));
    let delivery = Arc::new(Mutex::new(if graph { Delivery::Acknowledged } else if matches!(args.mode, Mode::Async) { Delivery::Wake } else { Delivery::Waiting }));
    app.tools_mut().interop.live.insert(id.clone(), Child { parent: parent_id.to_owned(), job, writer, status, delivery: delivery.clone(), answer_by: args.answer_by, opening_send: true, follow_up: false, previous_turn: None, announced: HashSet::new(), question: None, board_join: None });
    let Some(decision) = decision else {
        let start = start_child(app, &args.isolation, dir.map(str::to_owned), parent_id, call.unwrap_or(job), title, adapter, Vec::new());
        let task = sessions::spawn(app, Spawn { id: SessionId::from(id.as_str()), harness: args.harness.clone(), start, prompt: Some(prompt), delegated: Some((config, parent_id.to_owned())) });
        return Ok(((id, updates, delivery), task));
    };
    let pending = launch_review::Pending {
        parent: parent_id.to_owned(), id: id.clone(), decision, harness: args.harness.clone(), adapter,
        isolation: args.isolation.clone(), dir: dir.map(str::to_owned), call: call.unwrap_or(job), title: title.to_owned(),
        config, prompt, cwd: review_cwd, files: review, answer: None,
    };
    app.tools_mut().interop.launches.insert(id.clone(), pending);
    Ok(((id, updates, delivery), Task::none()))
}

fn runner_job(dom: &Dom, job: &Node) -> bool {
    dom.root().is_some_and(|root| job.parent == root.id) && job.attr(attr::CALL).is_none()
}

pub(super) fn runner_child(app: &App, parent: &str, child: &str) -> bool {
    session_tools::with_local_dom(app, parent, |dom| task_job(dom, child).is_some_and(|job| runner_job(dom, job))).unwrap_or(false)
}

fn runner_child_live(child: &Child) -> bool {
    child.writer.with_dom(|dom| dom.get(child.job).is_some_and(|job| runner_job(dom, job)))
}

pub(super) fn recover_graph_jobs(app: &App, parent: &str) {
    for child in app.tools().interop.live.values().filter(|child| child.parent == parent && !child.follow_up) {
        if child.writer.with_dom(|dom| dom.get(child.job).is_some_and(|job|
            runner_job(dom, job) && job.str_attr(attr::STATUS) == Some(JobStatus::Cancelled.as_str())
        )) {
            let _ = child.writer.commit(Draft::set(child.job, attr::STATUS, JobStatus::Running));
            let _ = child.writer.commit(Draft::clear(child.job, attr::ENDED));
        }
    }
}

pub fn running_counts(app: &App, parent_id: &str, id: &str) -> (usize, usize) {
    let live = &app.tools().interop.live;
    let mut total = live.len();
    let mut siblings = live.values().filter(|child| child.parent == parent_id && !runner_child_live(child)).count();
    // A reminder uses the node's existing slot; new turns may not take it while queued.
    let count_queued = !super::jam::runner::has_queued_ask(app, id);
    // Reopened and user-detached sessions can run without an owner in this process.
    for (session_id, session) in &app.sessions().open {
        if session_id.as_str() == id || live.contains_key(session_id.as_str()) || !session.is_local() { continue; }
        if count_queued && super::jam::runner::has_queued_ask(app, session_id.as_str()) {
            total += 1;
            continue;
        }
        if app.tools().interop.idle.contains_key(session_id.as_str()) && session.live_harness().is_some() { continue; }
        if session.with_journal(|dom| dom.root().is_some_and(|root| root.attr(attr::DELEGATED_ACCESS).is_some())
            && (session.busy() || (session.live_harness().is_some() && sessions::dom_busy(dom)))) {
            total += 1;
            if is_active_child(app, parent_id, session_id.as_str()) && !runner_child(app, parent_id, session_id.as_str()) { siblings += 1; }
        }
    }
    (siblings, total)
}

fn check_capacity(app: &App, parent_id: &str, id: &str, policy: &omgui_settings::app::InteropSettings, graph: bool) -> Result<(), &'static str> {
    let ancestors = ancestors(app, parent_id)?;
    let ancestor_refs: Vec<_> = ancestors.iter().map(String::as_str).collect();
    let (siblings, total) = running_counts(app, if graph { "" } else { parent_id }, id);
    check_delegation_limits(&ancestor_refs, id, siblings, total, policy.max_depth,
        if graph { usize::MAX } else { policy.max_children }, policy.max_live)
        .map_err(|error| match error.msg.as_str() {
            "depth_exceeded" => "depth_exceeded",
            "too_many_children" => "too_many_children",
            "ancestor_loop" => "ancestor_loop",
            _ => "parent_not_active",
        })
}

// The app update loop serializes the capacity check and the move into the running set.
// The opening delegation owns its result and wake. Explicit later sends own separate turns.
#[doc(hidden)]
pub fn reserve_turn(app: &mut App, id: &str) -> Result<(), &'static str> {
    let Some(session) = app.sessions().get(id) else { return Ok(()) };
    if let Some(reason) = session.binding_send_block() { return Err(reason); }
    if app.tools().interop.live.contains_key(id) { return Ok(()) }
    if !session.with_journal(|dom| dom.root().is_some_and(|root| root.attr(attr::DELEGATED_ACCESS).is_some())) { return Ok(()) }
    if !app.tools().interop.idle.contains_key(id) && (session.sent || session.with_journal(sessions::dom_busy)) { return Ok(()) }
    let config = app.services.config.load().map_err(|_| "interop_disabled")?;
    let Some(child) = app.tools().interop.idle.get(id) else {
        // A reopened child still belongs to the parent recorded in its journal, unless detached.
        let parent = session.with_journal(|dom| dom.root()?.str_attr(attr::PARENT_SESSION).map(str::to_owned));
        if let Some(parent) = parent.filter(|parent| is_active_child(app, parent, id)) {
            return check_capacity(app, &parent, id, &config.interop, runner_child(app, &parent, id));
        }
        return if running_counts(app, "", id).1 < config.interop.max_live { Ok(()) } else { Err("too_many_children") };
    };
    check_capacity(app, &child.parent, id, &config.interop, runner_child_live(child))?;
    if session.live_harness().is_none() { return Ok(()) }
    let previous = session.with_journal(|dom| sessions::turns(dom).filter(|turn| !turn.is_open_turn()).last().map(|turn| turn.id));
    let Some(mut child) = app.tools_mut().interop.idle.remove(id) else { return Ok(()) };
    child.opening_send = true;
    child.follow_up = true;
    child.previous_turn = previous;
    child.status = watch::channel(working(id)).0;
    child.delivery = Arc::new(Mutex::new(Delivery::Acknowledged));
    app.tools_mut().interop.live.insert(id.to_owned(), child);
    Ok(())
}

/// The send to a live delegated child `id`, holding the delivery of the turn it opens: [`DelegatedSend::begin`].
pub fn begin_send(app: &mut App, id: &str) -> Option<DelegatedSend> {
    let child = app.tools_mut().interop.live.get_mut(id)?;
    Some(DelegatedSend(std::mem::take(&mut child.opening_send).then(|| child.delivery.clone())))
}

/// Whether `send` opened the child's current turn: [`DelegatedSend::opens_current_turn`].
pub fn opens_current_turn(send: &DelegatedSend, app: &App, id: &str) -> bool {
    app.tools().interop.live.get(id).is_some_and(|child|
        send.0.as_ref().is_some_and(|delivery| Arc::ptr_eq(delivery, &child.delivery)))
}

pub fn validate(args: &Delegate) -> Result<(), &'static str> {
    if args.task.trim().is_empty() || args.task.len() > 128 * 1024 { return Err("invalid_task"); }
    if args.model.as_deref().is_some_and(|model| Selector::parse_launch(model).is_err()) { return Err("invalid_model"); }
    if args.effort.as_deref().is_some_and(|effort| effort == "inherit" || !THINKING_LEVELS.contains(&effort)) {
        return Err("invalid_effort");
    }
    if args.role.as_deref().is_some_and(|role| role.trim().is_empty() || role.len() > 128 || role.chars().any(char::is_control)) {
        return Err("invalid_role");
    }
    if args.request_id.as_ref().is_some_and(|id| id.trim().is_empty() || id.len() > 256) { return Err("invalid_request_id"); }
    if args.title.as_ref().is_some_and(|title| title.len() > 256) { return Err("invalid_title"); }
    Ok(())
}

pub fn call_node(dom: &Dom, args: &Delegate) -> Option<NodeId> {
    let expected = serde_json::to_value(args).ok()?;
    let mut calls = dom.iter().filter(|node| {
        node.kind == ElementKind::Call
            && matches!(node.str_attr(attr::TOOL), Some("delegate" | "mcp__loa__delegate" | "loa/delegate" | "loa_delegate"))
            && node.str_attr(attr::STATUS) == Some(CallStatus::Running.as_str())
            && dom.children_of_kind(node.id, ElementKind::Job).next().is_none()
            && dom.children_of_kind(node.id, ElementKind::Input).any(|input| {
                serde_json::from_str::<Delegate>(&input.text).ok().and_then(|actual| serde_json::to_value(actual).ok()).as_ref() == Some(&expected)
            })
    }).map(|node| node.id);
    // Equivalent retries share a child. Anchor it to the oldest matching call.
    if args.request_id.is_some() { return calls.min(); }
    let call = calls.next()?;
    calls.next().is_none().then_some(call)
}

pub fn prior_request(dom: &Dom, request_id: &str) -> Option<String> {
    let job = delegations(dom).find(|node| node.str_attr(attr::REQUEST_ID) == Some(request_id))?;
    job.str_attr(attr::SESSION).map(str::to_owned)
}

#[doc(hidden)]
pub fn delegations(dom: &Dom) -> impl Iterator<Item = &Node> {
    dom.iter().filter(|node| node.kind == ElementKind::Job && node.str_attr(attr::KIND) == Some(JobKind::Subagent.as_str())
        && node.str_attr(attr::DELEGATED_ACCESS).is_some())
}

pub fn task_job<'a>(dom: &'a Dom, id: &str) -> Option<&'a Node> {
    delegations(dom).find(|job| job.str_attr(attr::SESSION) == Some(id))
}

pub fn stored_result(id: &str, job: &Node) -> Json {
    if job.bool_attr(attr::DELEGATION_DETACHED) == Some(true) { return json!({"id":id, "status":"detached"}); }
    let status = job.str_attr(attr::STATUS).and_then(JobStatus::parse).unwrap_or(JobStatus::Cancelled);
    // A running record without a live entry belongs to a previous app run.
    let status = if status == JobStatus::Running { JobStatus::Cancelled } else { status };
    result(id, status, &job.text, job.bool_attr(attr::TRUNCATED).unwrap_or_default())
}

pub fn result(id: &str, status: JobStatus, text: &str, truncated: bool) -> Json {
    let status = match status {
        JobStatus::Done => "done",
        JobStatus::Error => "failed",
        JobStatus::Cancelled => "cancelled",
        JobStatus::Running => "working",
    };
    json!({"id": id, "status": status, "text": text, "truncated": truncated, "read": {"id": id}})
}

pub fn ancestors(app: &App, parent: &str) -> Result<Vec<String>, &'static str> {
    let mut ancestors = Vec::new();
    let mut current = Some(parent.to_owned());
    while let Some(id) = current {
        if ancestors.contains(&id) { return Err("ancestor_loop"); }
        let read = |dom: &Dom| dom.root().filter(|root| root.bool_attr(attr::DELEGATION_DETACHED) != Some(true)).and_then(|r| r.int_attr(attr::PARENT_CALL).and_then(|_| r.str_attr(attr::PARENT_SESSION))).map(str::to_owned);
        current = match app.sessions().get(&id) {
            Some(session) => session.with_journal(read),
            None => match app.services.library.live(&id) {
                Some(live) => live.writer.with_dom(read),
                None => read(app.services.library.load(&id).map_err(|_| "parent_not_active")?.as_ref()),
            },
        };
        ancestors.push(id);
    }
    Ok(ancestors)
}

/// `approved` are the launch-review files the user approved (empty when there were none). The child's
/// own checkout is reviewed again right before the harness starts, so a worktree or a late edit can't
/// slip in startup files the user didn't see.
fn start_child(app: &App, isolation: &Isolation, dir: Option<String>, parent: &str, call: NodeId, title: &str, adapter: Arc<dyn omgui_contracts::harness::Adapter>, approved: Vec<LaunchReviewFile>) -> SpawnStart {
    let library = Arc::clone(&app.services.library);
    let worktree = matches!(isolation, Isolation::Worktree).then(|| app.services.dirs.data.join("delegations"));
    let (parent, title) = (parent.to_owned(), title.to_owned());
    Arc::new(move |mut config| {
        let (library, worktree, dir, parent, title, adapter, approved) = (library.clone(), worktree.clone(), dir.clone(), parent.clone(), title.clone(), Arc::clone(&adapter), approved.clone());
        Box::pin(async move {
            let checkout = if let Some(worktree) = worktree {
                let (cwd, child) = (config.cwd.clone(), config.session_id.clone());
                let checkout = tokio::task::spawn_blocking(move || Worktree::create(&cwd, &worktree.join(child))).await
                    .map_err(|error| error.to_string())??;
                config.cwd = checkout.cwd.clone();
                Some(checkout)
            } else {
                if let Some(dir) = dir {
                    let source = config.cwd.clone();
                    config.cwd = tokio::task::spawn_blocking(move || repository_checkout(&source, &dir)).await
                        .map_err(|error| error.to_string())??;
                }
                None
            };
            let found = adapter.launch_review(&config.cwd).map_err(|_| "launch_review_failed")?;
            if !same_launch_review(&found, &approved) {
                return Err("launch_review_changed".into());
            }
            let id = config.session_id.clone();
            let access = config.delegated_access.ok_or("target_access_unsupported")?;
            let writer = library.create(&id).map_err(|error| error.to_string())?.writer;
            let harness = adapter.start(config, Arc::clone(&writer) as Arc<dyn PatchSink>).await.map_err(|error| error.to_string())?;
            if let Err(error) = record_lineage(&writer, &parent, call, &title, access) {
                let _ = harness.shutdown().await;
                return Err(error);
            }
            if let Some(checkout) = checkout { checkout.keep(); }
            Ok(Arc::from(harness))
        })
    })
}

pub fn record_lineage(writer: &SessionWriter, parent: &str, call: NodeId, title: &str, access: AccessLevel) -> Result<(), String> {
    let root = writer.with_dom(|dom| dom.root().map(|root| root.id)).ok_or("child_journal_unavailable")?;
    for (name, value) in [(attr::PARENT_SESSION, Value::from(parent)), (attr::PARENT_CALL, call.into()),
        (attr::TITLE, title.into()), (attr::DELEGATED_ACCESS, access.as_str().into())] {
        writer.commit(Draft::set(root, name, value)).map_err(|error| error.to_string())?;
    }
    Ok(())
}

/// `dir`, resolved against `source`, when it is the root of an existing checkout of `source`'s Git repository.
pub fn repository_checkout(source: &Path, dir: &str) -> Result<PathBuf, String> {
    if dir.trim().is_empty() { return Err("cwd must not be empty".into()); }
    let path = omgui_util::fs::canonicalize(source.join(dir)).map_err(|error| format!("cwd {dir}: {error}"))?;
    if !path.is_dir() { return Err(format!("cwd {dir} is not a directory")); }
    let git_path = |cwd: &Path, args: &[&str]| git(cwd, args, None)
        .and_then(|dir| omgui_util::fs::canonicalize(dir.trim_end_matches(['\r', '\n'])).map_err(|error| error.to_string()));
    if !git_path(&path, &["rev-parse", "--show-toplevel"]).is_ok_and(|root| root == path) {
        return Err(format!("cwd {dir} is not a Git checkout"));
    }
    let common = |cwd: &Path| git_path(cwd, &["rev-parse", "--path-format=absolute", "--git-common-dir"]);
    let checkout = common(&path).map_err(|_| format!("cwd {dir} is not a Git checkout"))?;
    if checkout != common(source)? { return Err(format!("cwd {dir} is not a checkout of the lead's repository")); }
    Ok(path)
}

#[doc(hidden)]
pub struct Worktree { source: PathBuf, root: PathBuf, pub cwd: PathBuf, keep: bool }

pub fn git(cwd: &Path, args: &[&str], path: Option<&Path>) -> Result<String, String> {
    use omgui_util::exec::NoWindow;
    let mut command = std::process::Command::new("git");
    command.no_window().current_dir(cwd).args(args).args(path);
    let output = command.output().map_err(|error| format!("worktree_unavailable: {error}"))?;
    if !output.status.success() { return Err(format!("worktree_unavailable: {}", String::from_utf8_lossy(&output.stderr).trim())); }
    String::from_utf8(output.stdout).map_err(|error| format!("worktree_unavailable: {error}"))
}

impl Worktree {
    pub fn create(cwd: &Path, path: &Path) -> Result<Self, String> {
        let cwd = cwd.canonicalize().map_err(|error| error.to_string())?;
        let source = PathBuf::from(git(&cwd, &["rev-parse", "--show-toplevel"], None)?.trim_end_matches(['\r', '\n']));
        let source = source.canonicalize().map_err(|error| error.to_string())?;
        let relative = cwd.strip_prefix(&source).map_err(|error| error.to_string())?;
        let parent = path.parent().ok_or("worktree_unavailable")?;
        std::fs::create_dir_all(parent).map_err(|error| error.to_string())?;
        let parent = omgui_util::fs::canonicalize(parent).map_err(|error| error.to_string())?;
        let root = parent.join(path.file_name().ok_or("worktree_unavailable")?);
        let disabled_hooks = tempfile::tempdir_in(&parent).map_err(|error| error.to_string())?;
        let no_hooks = format!("core.hooksPath={}", disabled_hooks.path().display());
        // With a single positional path, a detached worktree uses HEAD.
        git(&source, &["-c", &no_hooks, "worktree", "add", "--detach", "--"], Some(&root))?;
        let worktree = Self { source, cwd: root.join(relative), root, keep: false };
        let resolved = worktree.cwd.canonicalize().map_err(|error| error.to_string())?;
        if !resolved.starts_with(worktree.root.canonicalize().map_err(|error| error.to_string())?) || !resolved.is_dir() {
            return Err("worktree_cwd_unavailable".into());
        }
        let mut worktree = worktree;
        worktree.cwd = resolved;
        Ok(worktree)
    }

    fn keep(mut self) { self.keep = true; }
}

impl Drop for Worktree {
    fn drop(&mut self) {
        if !self.keep { let _ = git(&self.source, &["worktree", "remove", "--"], Some(&self.root)); }
    }
}

pub const MAX_RESULT_CHARS: usize = 16_384;

pub fn finish(app: &mut App, id: &str, status: JobStatus, mut text: String) -> Task<Message> {
    let Some(mut child) = app.tools_mut().interop.live.remove(id) else { return Task::none() };
    let cut = text.char_indices().nth(MAX_RESULT_CHARS).map(|(index, _)| index);
    if let Some(cut) = cut {
        text.truncate(cut);
        if !child.follow_up { let _ = child.writer.commit(Draft::set(child.job, attr::TRUNCATED, true)); }
    }
    let text = text.trim();
    if !child.follow_up && !text.is_empty() { let _ = child.writer.commit(Draft::append(child.job, text)); }
    child_decisions::cancel_question(app, id, child.question.take().as_ref());
    child_decisions::set_notice(&child, false);
    if !child.follow_up {
        let _ = child.writer.commit(Draft::set(child.job, attr::ENDED, now_ms()));
        let _ = child.writer.commit(Draft::set(child.job, attr::STATUS, status));
    }
    child.status.send_replace(result(id, status, text, cut.is_some()));
    app.tools().interop.session_tools.notify();
    let wake = queue_result(app, &child.parent, id, child.delivery.clone());
    if app.sessions().get(id).is_some() { app.tools_mut().interop.idle.insert(id.to_owned(), child); }
    wake
}

#[doc(hidden)]
pub fn queue_result(app: &mut App, parent: &str, id: &str, delivery: Arc<Mutex<Delivery>>) -> Task<Message> {
    if *delivery.locked() != Delivery::Wake || app.tools().interop.live.get(id).is_some_and(|child| !child.follow_up)
        || app.sessions().get(parent).is_none()
    {
        return Task::none();
    }
    let pending = app.tools_mut().interop.pending.entry(parent.to_owned()).or_default();
    if !pending.iter().any(|result| result.id == id) {
        pending.push_back(PendingResult { id: id.to_owned(), delivery });
    }
    release_results(app, &SessionId::from(parent))
}

#[doc(hidden)]
pub fn release_results(app: &mut App, parent: &SessionId) -> Task<Message> {
    if let Some(task) = child_decisions::release(app, parent) { return task; }
    let Some(session) = app.sessions().get(parent.as_str()) else { return Task::none() };
    let Some(writer) = session.writer.clone().filter(|_| session.live_harness().is_some()) else { return Task::none() };
    if session.busy() || session.with_journal(sessions::dom_busy) { return Task::none(); }
    let Some(mut pending) = app.tools_mut().interop.pending.remove(parent.as_str()) else { return Task::none() };
    while let Some(PendingResult { id, delivery }) = pending.pop_front() {
        let mut state = delivery.locked();
        if *state != Delivery::Wake { continue; }
        let Some((job, value)) = writer.with_dom(|dom| {
            let job = task_job(dom, &id)?;
            (!job.bool_attr(attr::RESULT_ACKNOWLEDGED).unwrap_or_default()).then(|| (job.id, stored_result(&id, job)))
        }) else { continue };
        let sender = sessions::reserve_notice(app, parent).and_then(|send|
            reserve_turn(app, parent.as_str()).map(|()| send).map_err(|_| Task::none()));
        let sender = match sender {
            Ok(send) => send,
            Err(wait) => {
                drop(state);
                pending.push_front(PendingResult { id, delivery });
                app.tools_mut().interop.pending.insert(parent.as_str().to_owned(), pending);
                return wait;
            }
        };
        if writer.commit(Draft::set(job, attr::RESULT_ACKNOWLEDGED, true)).is_err() { continue; }
        *state = Delivery::Acknowledged;
        if !pending.is_empty() { app.tools_mut().interop.pending.insert(parent.as_str().to_owned(), pending); }
        let mut text = format!("Delegated task result from the app. The `text` field contains the child's output.\n\n{value}");
        jam::pings::append_notice(app, parent.as_str(), &mut text);
        return sessions::send_notice(app, parent.clone(), Prompt { text, by: "delegate".into(), ..Default::default() }, sender);
    }
    Task::none()
}

pub fn release_ready(app: &mut App, id: &SessionId) -> Task<Message> {
    let mut parents = HashSet::from([id.as_str().to_owned()]);
    parents.extend(app.tools().interop.pending.keys().cloned());
    parents.extend(app.tools().interop.live.values().filter(|child| child.answer_by == child_decisions::AnswerBy::Parent).map(|child| child.parent.clone()));
    let mut tasks: Vec<_> = parents.into_iter().map(|parent| release_results(app, &SessionId::from(parent.as_str()))).collect();
    let queued: Vec<_> = app.tools().interop.session_tools.queued_sessions().cloned().collect();
    tasks.extend(queued.into_iter().map(|id| session_tools::release(app, &SessionId::from(id.as_str()))));
    Task::batch(tasks)
}

pub fn task_status(app: &mut App, parent: &str, id: &str, access: AccessLevel) -> Result<Json, &'static str> {
    let writer = app.sessions().get(parent).and_then(|session| session.writer.clone()).ok_or("parent_not_active")?;
    if app.tools().interop.live.get(id).is_some_and(|child| child.parent == parent) {
        if !writer.with_dom(|dom| task_job(dom, id).is_some()) { return Err("task_not_found"); }
        return Ok(child_decisions::status(app, id, Some(access)));
    }
    let status = acknowledge_opening_result(app, &writer, parent, id)?;
    Ok(app.tools().interop.idle.get(id).filter(|child| child.follow_up && child.parent == parent).map_or(status, |child| child.status.borrow().clone()))
}

pub fn acknowledge_opening_result(app: &mut App, writer: &SessionWriter, parent: &str, id: &str) -> Result<Json, &'static str> {
    let (job, status, acknowledged) = writer.with_dom(|dom| {
        task_job(dom, id).map(|job| (job.id, stored_result(id, job), job.bool_attr(attr::RESULT_ACKNOWLEDGED).unwrap_or_default()))
    }).ok_or("task_not_found")?;
    if !acknowledged {
        writer.commit(Draft::set(job, attr::RESULT_ACKNOWLEDGED, true)).map_err(|_| "parent_journal_unavailable")?;
    }
    if let Some(pending) = app.tools_mut().interop.pending.get_mut(parent) {
        pending.retain(|result| {
            if result.id != id { return true; }
            *result.delivery.locked() = Delivery::Acknowledged;
            false
        });
    }
    Ok(status)
}

pub fn changed(app: &mut App, change: &Change) -> Task<Message> {
    let decisions = child_decisions::changed(app, change);
    if matches!(change, Change::Loaded(_) | Change::TurnStarted { .. } | Change::TurnEnded { .. } | Change::Closed(_)
        | Change::DecisionWaiting { .. } | Change::DecisionAnswered { .. }) {
        app.tools().interop.session_tools.notify();
    }
    if let Change::Closed(id) = change { return Task::batch([decisions, release_ready(app, id)]); }
    let id = match change {
        Change::TurnEnded { session, .. } | Change::Loaded(session) => session.as_str(),
        _ => return decisions,
    };
    if matches!(change, Change::Loaded(_))
        && let Some((root, label)) = app.tools_mut().interop.live.get_mut(id).and_then(|child| child.board_join.take())
        && let Err(error) = super::jam::join_as(app, &root, id, &label)
    {
        app.notify(error);
    }
    let Some(child) = app.tools().interop.live.get(id) else { return decisions };
    let terminal = app.sessions().get(id).and_then(|session| session.with_journal(|dom| {
        let turn = match change {
            Change::TurnEnded { turn, .. } => dom.get(*turn)?,
            _ => sessions::turns(dom).last()?,
        };
        if child.previous_turn.is_some_and(|previous| turn.id <= previous) { return None; }
        let status = match turn.str_attr(attr::STATUS).and_then(TurnStatus::parse)? {
            TurnStatus::Done => JobStatus::Done,
            TurnStatus::Cancelled => JobStatus::Cancelled,
            TurnStatus::Error => JobStatus::Error,
            _ => return None,
        };
        let text = dom.children_of_kind(turn.id, ElementKind::Message)
            .filter(|message| message.str_attr(attr::ROLE) == Some(Role::Assistant.as_str())
                && message.str_attr(attr::KIND).is_none_or(|kind| kind == MessageKind::Text.as_str()))
            .enumerate().flat_map(|(index, message)| (index > 0).then_some('\n').into_iter().chain(message.text.chars()))
            .take(MAX_RESULT_CHARS + 1).collect::<String>();
        Some((status, text))
    }));
    Task::batch([decisions, terminal.map_or_else(Task::none, |(status, text)| finish(app, id, status, text))])
}

pub fn detach(app: &mut App, parent: &str, id: &str) -> Task<Message> {
    if !app.sessions().get(id).is_some_and(|session| session.is_local()) || !is_active_child(app, parent, id) {
        return Task::none();
    }
    let Some(writer) = app.sessions().get(parent).and_then(|s| s.writer.clone()) else { return Task::none() };
    let Some(job) = writer.with_dom(|dom| task_job(dom, id).map(|job| job.id)) else { return Task::none() };
    let Some(child_writer) = app.sessions().get(id).and_then(|s| s.writer.clone()) else { return Task::none() };
    let Some(root) = child_writer.with_dom(|dom| dom.root().map(|root| root.id)) else { return Task::none() };
    if let Err(error) = child_writer.commit(Draft::set(root, attr::DELEGATION_DETACHED, true)) {
        app.notify(format!("Can't detach this session: {error}"));
        return Task::none();
    }
    if let Err(error) = writer.commit(Draft::set(job, attr::DELEGATION_DETACHED, true)) {
        let _ = child_writer.commit(Draft::clear(root, attr::DELEGATION_DETACHED));
        app.notify(format!("Can't detach this session: {error}"));
        return Task::none();
    }
    if let Some(child) = app.tools_mut().interop.live.remove(id).or_else(|| app.tools_mut().interop.idle.remove(id)) {
        *child.delivery.locked() = Delivery::Acknowledged;
        child_decisions::cancel_question(app, id, child.question.as_ref());
        child_decisions::set_notice(&child, false);
        child.status.send_replace(json!({"id":id, "status":"detached"}));
    }
    if let Some(pending) = app.tools_mut().interop.pending.get_mut(parent) {
        pending.retain(|result| {
            if result.id != id { return true; }
            *result.delivery.locked() = Delivery::Acknowledged;
            false
        });
    }
    app.tools().interop.session_tools.notify();
    sessions::open(app, SessionId::from(id))
}

pub fn closing(app: &mut App, id: &str) -> Task<Message> {
    app.tools_mut().interop.pending.remove(id);
    app.tools_mut().interop.session_tools.close(id);
    let children = active_children(app, id);
    let mut tasks = vec![finish(app, id, JobStatus::Cancelled, String::new())];
    app.tools_mut().interop.idle.remove(id);
    for child in children {
        if let Some(child) = app.tools().interop.live.get(&child) { *child.delivery.locked() = Delivery::Acknowledged; }
        tasks.push(cancel(app, id, &child));
    }
    Task::batch(tasks)
}

pub fn cancel(app: &mut App, parent: &str, id: &str) -> Task<Message> {
    if !is_active_child(app, parent, id) || runner_child(app, parent, id) { return Task::none(); }
    if launch_review::cancel(app, parent, id) { return finish(app, id, JobStatus::Cancelled, String::new()); }
    if app.sessions().starting.as_ref().is_some_and(|starting| starting.as_str() == id) {
        app.tools().interop.forget(id);
        finish(app, id, JobStatus::Cancelled, String::new())
    } else {
        sessions::interrupt_and_close(app, id)
    }
}

pub fn is_active_child(app: &App, parent: &str, id: &str) -> bool {
    if app.sessions().get(parent).is_some_and(|s| s.with_journal(|dom| task_job(dom, id)
        .is_some_and(|job| job.bool_attr(attr::DELEGATION_DETACHED) == Some(true)))) { return false; }
    app.tools().interop.live.get(id).is_some_and(|child| child.parent == parent)
        || app.sessions().get(id).is_some_and(|session| session.is_local() && session.with_journal(|dom| {
            dom.root().is_some_and(|root| root.bool_attr(attr::DELEGATION_DETACHED) != Some(true) && root.str_attr(attr::PARENT_SESSION) == Some(parent)
                && root.str_attr(attr::DELEGATED_ACCESS).is_some())
        }))
}

pub fn active_children(app: &App, parent: &str) -> Vec<String> {
    app.sessions().get(parent).map_or_else(Vec::new, |session| {
        let ids = session.with_journal(|dom| delegations(dom).filter(|job| !runner_job(dom, job))
            .filter_map(|job| job.str_attr(attr::SESSION).map(str::to_owned)).collect::<Vec<_>>());
        ids.into_iter().filter(|id| is_active_child(app, parent, id)).collect()
    })
}

#[doc(hidden)]
pub fn task_cancel(app: &mut App, parent: &str, id: &str, caller_access: AccessLevel) -> Result<(Json, Task<Message>), &'static str> {
    if runner_child(app, parent, id) { return Err("graph_node_use_jam_cancel"); }
    let mut tasks = vec![(parent.to_owned(), id.to_owned())];
    let mut seen = HashSet::from([parent.to_owned()]);
    while let Some((parent, child)) = tasks.pop() {
        if !seen.insert(child.clone()) { return Err("ancestor_loop"); }
        let access = app.sessions().get(&parent).and_then(|session| session.with_journal(|dom| {
            let job = task_job(dom, &child)?;
            if job.bool_attr(attr::DELEGATION_DETACHED) == Some(true) { return None; }
            AccessLevel::parse(job.str_attr(attr::DELEGATED_ACCESS)?).ok()
        })).ok_or("task_not_found")?;
        if access > caller_access { return Err("access_escalation_denied"); }
        tasks.extend(active_children(app, &child).into_iter().map(|id| (child.clone(), id)));
    }
    let status = if let Some(child) = app.tools().interop.live.get(id) {
        child.writer.commit(Draft::set(child.job, attr::RESULT_ACKNOWLEDGED, true)).map_err(|_| "parent_journal_unavailable")?;
        *child.delivery.locked() = Delivery::Acknowledged;
        result(id, JobStatus::Cancelled, "", false)
    } else {
        task_status(app, parent, id, caller_access)?
    };
    let task = cancel(app, parent, id);
    Ok((status, task))
}

pub fn starting_child(app: &App, id: &str) -> bool { app.tools().interop.live.contains_key(id) }
