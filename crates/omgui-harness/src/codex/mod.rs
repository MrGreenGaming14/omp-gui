pub mod account;
mod mapper;
pub mod rollout;

use crate::kit::rpc::{STARTUP_TIMEOUT, Writer, startup_error};
use crate::kit::{Framing, Inbound, JsonRpc2, NativeCodec, RpcError, StdioRpc};
use async_trait::async_trait;
use omgui_contracts::harness::{
    Adapter, Answer, Capabilities, ContextDelivery, Feature, HarnessModel, HarnessSession, McpTransport, ModelSelection, ModelSwitch, Prompt,
    SessionConfig, SessionState, unsupported,
};
use omgui_contracts::tools::{self, CallCtx, ToolSpec};
use omgui_core::{DecisionKind, Dom, DomWriter, ElementKind, NodeId, PatchSink, SCHEMA_VERSION, SessionMode, attr};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use mapper::{Mapper, Reply};
use serde_json::{Value as Json, json};
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::process::ExitStatus;
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;
use tokio::sync::watch;

pub const HARNESS: &str = "codex";
pub const EXECUTABLE: &str = "codex";
const FRAMES: JsonRpc2 = JsonRpc2 { header: false };

fn str_at<'a>(value: &'a Json, key: &str) -> Option<&'a str> {
    value.get(key)?.as_str()
}

fn canonical(mut value: Json) -> String {
    value.sort_all_objects();
    value.to_string()
}

#[derive(Clone, Debug)]
pub struct CodexAdapter {
    executable: PathBuf,
    node: String,
}

impl CodexAdapter {
    pub fn new(node: impl Into<String>) -> Self {
        Self { executable: PathBuf::from(EXECUTABLE), node: node.into() }
    }

    pub fn with_executable(mut self, executable: impl Into<PathBuf>) -> Self {
        self.executable = executable.into();
        self
    }
}

fn native_thread(dom: &Dom) -> Result<&str> {
    let thread = dom.root().and_then(|root| root.str_attr(attr::NATIVE_ID));
    thread.ok_or_else(|| Error::new(Errc::Parse, "the session has no Codex thread id (`native_id`)"))
}

#[async_trait]
impl Adapter for CodexAdapter {
    fn harness(&self) -> &'static str {
        HARNESS
    }

    async fn availability(&self) -> omgui_contracts::harness::Availability {
        omgui_contracts::harness::Availability::probe(&self.executable, &["--version"]).await
    }

    fn capabilities(&self) -> Capabilities {
        Capabilities::builder()
            .schema(SCHEMA_VERSION)
            .features(&[Feature::Fork, Feature::Compaction, Feature::Subagents, Feature::PlanMode])
            .model_switch(ModelSwitch::PerTurn)
            .decisions(&[DecisionKind::Approval, DecisionKind::Question, DecisionKind::Form])
            .context(&[ContextDelivery::SystemPrompt])
            .host_tools()
            .mcp_servers()
            .effort()
            .import()
            .export()
            .build()
    }

    async fn start(&self, config: SessionConfig, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        let attach = config.clone();
        let session = CodexSession::open(self, config, sink, Open::Start, move |thread, model, w| Mapper::start(&attach, thread, model, w));
        Ok(Box::new(session.await?))
    }

    async fn resume(&self, config: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        let open = Open::Resume { thread_id: native_thread(dom)? };
        Ok(Box::new(CodexSession::open(self, config, sink, open, |_, _, w| Mapper::attach(dom, w)).await?))
    }

    async fn fork(&self, config: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        let thread_id = native_thread(dom)?;
        let Some(root) = dom.root().map(|r| r.id) else { return fail(Errc::Parse, "the session DOM is empty") };
        let last_turn_id = dom.children_of_kind(root, ElementKind::Turn).filter_map(|t| t.str_attr(attr::ID)).last();
        let session = CodexSession::open(self, config, sink, Open::Fork { thread_id, last_turn_id }, |thread, _, w| {
            w.set(root, attr::NATIVE_ID, thread)?;
            Mapper::attach(dom, w)
        });
        Ok(Box::new(session.await?))
    }

    fn import(&self, native: &Path, sink: &dyn PatchSink) -> Result<()> {
        rollout::import(std::io::BufReader::new(std::fs::File::open(native)?), sink, &self.node)
    }

    fn export(&self, dom: &Dom, out: &Path) -> Result<()> {
        rollout::CodexNative::export(dom, out)
    }
}

struct Shared {
    mapper: Mutex<Option<Mapper>>,
    sink: Arc<dyn PatchSink>,
    writer: OnceLock<Writer<JsonRpc2>>,
    state: watch::Sender<SessionState>,
    session_id: String,
    host_tools: Arc<[ToolSpec]>,
}

impl Shared {
    fn mapped<T>(&self, f: impl FnOnce(&mut Mapper, &DomWriter) -> Result<T>) -> Result<T> {
        let mut mapper = self.mapper.locked();
        let Some(mapper) = mapper.as_mut() else { return fail(Errc::Closed, "the Codex thread isn't open") };
        let out = f(mapper, &DomWriter::new(&*self.sink));
        if *self.state.borrow() != SessionState::Closed {
            self.state.send_replace(mapper.state());
        }
        out
    }

    fn writer(&self) -> Result<Writer<JsonRpc2>> {
        self.writer.get().cloned().ok_or_else(|| Error::new(Errc::Closed, "codex isn't running"))
    }

    fn reply(&self, reply: Reply) -> Result<()> {
        let (id, result) = match reply {
            Reply::Result { id, result } => (id, Ok(result)),
            Reply::Error { id, code, message } => (id, Err(RpcError::Command { command: String::new(), message, code: Some(code.to_string()) })),
            Reply::HostTool { id, tool, arguments } => {
                let (writer, tools, ctx) = (self.writer()?, self.host_tools.clone(), CallCtx { session_id: self.session_id.clone(), ..Default::default() });
                tokio::spawn(async move {
                    let (text, success) = match tools::call(&tools, ctx, &tool, arguments).await {
                        Ok(output) => (output.joined_text(), !output.is_error),
                        Err(error) => (error.msg, false),
                    };
                    let result = json!({ "contentItems": [{ "type": "inputText", "text": text }], "success": success });
                    if let Err(error) = writer.send(&FRAMES.response(id, "", Ok(result))) {
                        tracing::warn!(%error, "codex: couldn't return an app tool result");
                    }
                });
                return Ok(());
            }
        };
        Ok(self.writer()?.send(&FRAMES.response(id, "", result))?)
    }
}

#[async_trait]
impl Inbound for Shared {
    async fn on_request(&self, method: &str, _params: Json) -> std::result::Result<Json, RpcError> {
        Err(RpcError::Protocol(format!("{method} isn't served on its own task")))
    }

    fn defers_requests(&self) -> bool {
        true
    }

    async fn on_deferred(&self, id: Json, method: &str, params: Json) {
        let reply = match self.mapped(|m, w| m.handle(Some(id.clone()), method, &params, w)) {
            Ok(reply) => reply,
            Err(error) if error.code == Errc::Closed => Some(Reply::Error { id, code: crate::kit::jsonrpc::METHOD_NOT_FOUND, message: "not ready".to_owned() }),
            Err(error) => Some(Reply::Error { id, code: crate::kit::jsonrpc::INVALID_PARAMS, message: error.msg }),
        };
        if let Some(Err(error)) = reply.map(|r| self.reply(r)) {
            tracing::warn!(%error, "codex: couldn't answer a request");
        }
    }

    async fn on_notification(&self, method: &str, params: Json) {
        match self.mapped(|m, w| m.handle(None, method, &params, w)) {
            Err(error) if error.code != Errc::Closed => tracing::warn!(%error, "codex: couldn't record an event"),
            _ => {}
        }
    }

    async fn on_closed(&self, _status: Option<ExitStatus>, _stderr: &str) {
        if let Err(error) = self.mapped(|m, w| m.process_exited("codex exited", w)) {
            tracing::warn!(%error, "codex: couldn't record the exit");
        }
        self.state.send_replace(SessionState::Closed);
    }
}

struct TurnSettings {
    model: Option<String>,
    effort: Option<String>,
    mode: Option<SessionMode>,
}

struct CodexSession {
    shared: Arc<Shared>,
    rpc: StdioRpc<JsonRpc2>,
    thread_id: String,
    settings: Mutex<TurnSettings>,
}

enum Open<'a> {
    Start,
    Resume { thread_id: &'a str },
    Fork { thread_id: &'a str, last_turn_id: Option<&'a str> },
}

fn toml_table(entries: &BTreeMap<String, String>) -> String {
    let body: Vec<String> = entries.iter().map(|(k, v)| format!("{}={}", Json::from(k.as_str()), Json::from(v.as_str()))).collect();
    format!("{{{}}}", body.join(","))
}

fn mcp_overrides(config: &SessionConfig) -> Vec<String> {
    let mut args = Vec::new();
    for server in &config.mcp_servers {
        let name: String = server.name.chars().map(|c| if c.is_ascii_alphanumeric() || c == '_' || c == '-' { c } else { '_' }).collect();
        let key = format!("mcp_servers.{name}");
        if server.name == "loa" { args.push(format!("{key}.tool_timeout_sec=90")); }
        match &server.transport {
            McpTransport::Stdio { command, args: command_args, env } => {
                args.push(format!("{key}.command={}", Json::from(command.as_str())));
                args.push(format!("{key}.args={}", Json::from(command_args.clone())));
                args.extend((!env.is_empty()).then(|| format!("{key}.env={}", toml_table(env))));
            }
            McpTransport::Http { url, headers } => {
                args.push(format!("{key}.url={}", Json::from(url.as_str())));
                args.extend((!headers.is_empty()).then(|| format!("{key}.http_headers={}", toml_table(headers))));
            }
        }
    }
    args.into_iter().flat_map(|a| ["-c".to_owned(), a]).collect()
}

fn turn_input(prompt: &Prompt) -> Json {
    let text = |text: &str| json!({ "type": "text", "text": text, "text_elements": [] });
    let mut input = vec![text(&prompt.text)];
    input.extend(prompt.context.iter().map(|context| text(context.text())));
    for attachment in &prompt.attachments {
        let path = attachment.path.to_string_lossy();
        input.push(match attachment.image_mime().is_some() {
            true => json!({ "type": "localImage", "path": path }),
            false => text(&format!("Attached file: {path}")),
        });
    }
    Json::Array(input)
}

fn listed_model(entry: &Json) -> Option<HarnessModel> {
    if entry.get("hidden").and_then(Json::as_bool) == Some(true) {
        return None;
    }
    let id = entry.get("model").or_else(|| entry.get("id")).and_then(Json::as_str)?.to_owned();
    let name = entry.get("displayName").and_then(Json::as_str).unwrap_or(&id).to_owned();
    let levels = entry.get("supportedReasoningEfforts").and_then(Json::as_array).into_iter().flatten();
    let efforts = levels.filter_map(|level| level.get("reasoningEffort").unwrap_or(level).as_str().map(str::to_owned)).collect();
    Some(HarnessModel { id, name, provider: "openai".to_owned(), efforts })
}

fn open_request(config: &SessionConfig, open: &Open<'_>) -> (&'static str, Json) {
    let mut params = json!({ "cwd": config.cwd.to_string_lossy() });
    if let Some(model) = &config.model {
        params["model"] = model.as_str().into();
    }
    if let Some(context) = &config.context {
        params["developerInstructions"] = context.as_str().into();
    }
    let (method, thread_id, last_turn_id) = match *open {
        Open::Start => {
            params["approvalPolicy"] = "on-request".into();
            params["sandbox"] = "workspace-write".into();
            if !config.host_tools.is_empty() {
                let tools = config.host_tools.iter().map(|t| json!({ "type": "function", "name": t.name, "description": t.description, "inputSchema": t.input_schema }));
                params["dynamicTools"] = Json::Array(tools.collect());
            }
            return ("thread/start", params);
        }
        Open::Resume { thread_id } => ("thread/resume", thread_id, None),
        Open::Fork { thread_id, last_turn_id } => ("thread/fork", thread_id, last_turn_id),
    };
    params["threadId"] = thread_id.into();
    params["excludeTurns"] = true.into();
    if let Some(turn) = last_turn_id {
        params["lastTurnId"] = turn.into();
    }
    (method, params)
}

impl CodexSession {
    async fn open(
        adapter: &CodexAdapter,
        config: SessionConfig,
        sink: Arc<dyn PatchSink>,
        open: Open<'_>,
        attach: impl FnOnce(&str, Option<&str>, &DomWriter) -> Result<Mapper>,
    ) -> Result<Self> {
        let boot = async move {
            let mut command = crate::kit::proc::session_command(&config, &adapter.executable);
            command.args(mcp_overrides(&config)).args(["app-server", "--listen", "stdio://"]);
            let (method, params) = open_request(&config, &open);
            let (state, session_id) = (watch::Sender::new(SessionState::Idle), config.session_id.clone());
            let shared = Arc::new(Shared { mapper: Mutex::new(None), sink, writer: OnceLock::new(), state, session_id, host_tools: config.host_tools.into() });
            let rpc = StdioRpc::spawn(command, FRAMES, shared.clone()).map_err(|error| startup_error("Codex", "spawn", error))?;
            let _ = shared.writer.set(rpc.writer());
            let settings = Mutex::new(TurnSettings { model: None, effort: config.effort, mode: config.mode });
            let mut session = Self { shared, rpc, thread_id: String::new(), settings };
            let client = json!({
                "clientInfo": { "name": "omgui", "title": "Oh My GUI", "version": env!("CARGO_PKG_VERSION") },
                "capabilities": { "experimentalApi": true },
            });
            session.request_raw("initialize", client).await.map_err(|error| startup_error("Codex", "initialize", error))?;
            session.rpc.notify("initialized", Json::Null).map_err(|error| startup_error("Codex", "initialized", error))?;
            let opened = session.request_raw(method, params).await.map_err(|error| startup_error("Codex", method, error))?;
            let Some(thread) = opened.pointer("/thread/id").and_then(Json::as_str) else { return fail(Errc::Protocol, format!("{method} returned no thread id")) };
            session.thread_id = thread.to_owned();
            let mapper = attach(thread, opened.get("model").and_then(Json::as_str), &DomWriter::new(&*session.shared.sink))?;
            session.settings.locked().model = mapper.model().map(str::to_owned);
            session.shared.state.send_replace(mapper.state());
            *session.shared.mapper.locked() = Some(mapper);
            Ok(session)
        };
        match tokio::time::timeout(STARTUP_TIMEOUT, boot).await {
            Ok(result) => result,
            Err(_) => Err(startup_error("Codex", "startup", RpcError::StartTimeout(STARTUP_TIMEOUT))),
        }
    }

    async fn request_raw(&self, method: &str, params: Json) -> std::result::Result<Json, RpcError> {
        self.rpc.request_as(self.rpc.next_id().into(), method, params).await
    }

    async fn request(&self, method: &str, params: Json) -> Result<Json> {
        self.request_raw(method, params).await.map_err(|error| match error {
            RpcError::Command { message, .. } => Error::new(Errc::Protocol, format!("{method}: {message}")),
            other => other.into(),
        })
    }

    fn turn_params(&self, prompt: &Prompt) -> Json {
        let mut params = json!({ "threadId": self.thread_id, "input": turn_input(prompt) });
        let settings = self.settings.locked();
        if let Some(model) = &settings.model {
            params["model"] = model.as_str().into();
        }
        if let Some(effort) = &settings.effort {
            params["effort"] = effort.as_str().into();
        }
        if let (Some(mode), Some(model)) = (settings.mode, &settings.model) {
            params["collaborationMode"] = json!({
                "mode": if mode == SessionMode::Plan { "plan" } else { "default" },
                "settings": { "model": model, "reasoning_effort": settings.effort, "developer_instructions": null },
            });
        }
        params
    }
}

#[async_trait]
impl HarnessSession for CodexSession {
    async fn send(&self, prompt: Prompt) -> Result<()> {
        if self.state() == SessionState::Closed {
            return fail(Errc::Closed, "the session is closed");
        }
        self.shared.mapped(|m, w| m.begin_turn(&prompt, w))?;
        let outcome = self.request("turn/start", self.turn_params(&prompt)).await;
        self.shared.mapped(|m, w| match &outcome {
            Ok(result) => result.pointer("/turn/id").and_then(Json::as_str).map_or(Ok(()), |id| m.turn_accepted(id, w)),
            Err(error) => m.turn_rejected(&error.msg, w),
        })?;
        outcome.map(drop)
    }

    async fn interrupt(&self) -> Result<()> {
        let Some(turn_id) = self.shared.mapped(|m, _| Ok(m.turn_id().map(str::to_owned)))? else { return Ok(()) };
        self.request("turn/interrupt", json!({ "threadId": self.thread_id, "turnId": turn_id })).await.map(drop)
    }

    async fn answer(&self, decision: NodeId, answer: Answer) -> Result<()> {
        match self.shared.mapped(|m, w| m.answer(decision, &answer, w))? {
            Some(reply) => self.shared.reply(reply),
            None => Ok(()),
        }
    }

    async fn set_model(&self, selection: ModelSelection) -> Result<()> {
        if selection.role.is_some() {
            return Err(unsupported(HARNESS, "model roles"));
        }
        self.settings.locked().model = Some(selection.model.clone());
        self.shared.mapped(|m, w| m.set_model(&selection.model, w))
    }

    async fn set_mode(&self, mode: SessionMode) -> Result<()> {
        self.settings.locked().mode = Some(mode);
        self.shared.mapped(|m, w| w.set(m.root(), attr::MODE, mode))
    }

    async fn models(&self) -> Result<Vec<HarnessModel>> {
        let mut models = Vec::new();
        let mut cursor: Option<String> = None;
        loop {
            let page = self.request("model/list", cursor.as_ref().map_or_else(|| json!({}), |c| json!({ "cursor": c }))).await?;
            let Some(data) = page.get("data").and_then(Json::as_array) else { return fail(Errc::Protocol, "model/list returned no data") };
            models.extend(data.iter().filter_map(listed_model));
            match page.get("nextCursor").and_then(Json::as_str) {
                Some(next) if cursor.as_deref() != Some(next) => cursor = Some(next.to_owned()),
                _ => return Ok(models),
            }
        }
    }

    async fn set_effort(&self, effort: String) -> Result<()> {
        self.settings.locked().effort = Some(effort.clone());
        self.shared.mapped(|m, w| w.set(m.root(), attr::EFFORT, effort.as_str()))
    }

    async fn compact(&self, instructions: Option<String>) -> Result<()> {
        if instructions.is_some() {
            return Err(unsupported(HARNESS, "compaction instructions"));
        }
        self.request("thread/compact/start", json!({ "threadId": self.thread_id })).await.map(drop)
    }

    fn harness(&self) -> &'static str {
        HARNESS
    }

    fn state(&self) -> SessionState {
        *self.shared.state.borrow()
    }

    async fn wait_idle(&self) -> Result<()> {
        let mut state = self.shared.state.subscribe();
        let idle = state.wait_for(|s| matches!(s, SessionState::Idle | SessionState::Closed)).await;
        idle.map(drop).map_err(|_| Error::new(Errc::Closed, "the session is closed"))
    }

    async fn shutdown(&self) -> Result<()> {
        self.rpc.shutdown(Duration::from_secs(5)).await;
        self.shared.state.send_replace(SessionState::Closed);
        Ok(())
    }
}

pub(crate) fn home(user_home: &Path) -> PathBuf {
    crate::kit::native::tool_home("CODEX_HOME", user_home, ".codex")
}
