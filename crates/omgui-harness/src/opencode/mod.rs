pub mod mapper;
mod native;

pub use mapper::HARNESS;
pub use native::OpenCodeNative;

use crate::kit::NativeCodec;
use async_trait::async_trait;
use omgui_contracts::harness::{
    Adapter, Answer, Availability, AvailabilityStatus, Capabilities, ContextDelivery, Feature, HarnessModel, HarnessSession, McpTransport,
    ModelSelection, ModelSwitch, Prompt, SessionConfig, SessionState, unsupported,
};
use omgui_core::{DecisionKind, Dom, DomWriter, NodeId, PatchSink, SCHEMA_VERSION, SessionMode, attr};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use mapper::{Event, Mapper};
use reqwest::{Method, Response, StatusCode};
use serde::de::DeserializeOwned;
use serde_json::{Value as Json, json};
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::sync::Notify;
use tokio::task::JoinHandle;

pub const DEFAULT_URL: &str = "http://127.0.0.1:4096";
const PROBE_TIMEOUT: Duration = Duration::from_secs(2);

const CONTEXT_PART: &str = "prompt-context";

fn context_notes(context: &[omgui_contracts::harness::ContextBlock]) -> Option<Json> {
    use omgui_contracts::harness::with_context;
    let text = with_context("", context.iter().filter_map(|block| match block {
        omgui_contracts::harness::ContextBlock::Note(text) => Some(text.as_str()),
        _ => None,
    }));
    (!text.is_empty()).then(|| json!({ "type": "text", "text": text, "synthetic": true, "metadata": { "omguiTurnContext": true } }))
}

fn protocol(what: &str, error: impl std::fmt::Display) -> Error {
    Error::new(Errc::Protocol, format!("{what}: {error}"))
}

struct Client {
    http: reqwest::Client,
    base: String,
    directory: String,
}

impl Client {
    fn new(base: &str, directory: &str) -> Self {
        Client { http: reqwest::Client::new(), base: base.trim_end_matches('/').to_owned(), directory: directory.to_owned() }
    }

    fn request(&self, method: Method, path: &str) -> reqwest::RequestBuilder {
        self.http.request(method, format!("{}{path}", self.base)).header("x-opencode-directory", &self.directory)
    }

    async fn endpoint(&self, method: Method, path: &str, body: Option<Json>) -> Result<Response> {
        let what = format!("{method} {path}");
        let request = self.request(method, path);
        let request = match body {
            Some(body) => request.json(&body),
            None => request,
        };
        let resp = request.send().await.map_err(|e| protocol(&what, e))?;
        let status = resp.status();
        if status.is_success() {
            return Ok(resp);
        }
        fail(Errc::Protocol, format!("{what}: HTTP {status}: {}", resp.text().await.unwrap_or_default()))
    }

    async fn json<T: DeserializeOwned>(&self, method: Method, path: &str, body: Option<Json>) -> Result<T> {
        self.endpoint(method, path, body).await?.json().await.map_err(|e| protocol(path, e))
    }

    async fn probe(&self, path: &str) -> reqwest::Result<(StatusCode, Json)> {
        let resp = self.request(Method::GET, path).timeout(PROBE_TIMEOUT).send().await?;
        Ok((resp.status(), resp.json().await.unwrap_or(Json::Null)))
    }
}

#[derive(Clone)]
pub struct OpenCodeAdapter {
    base: String,
}

impl OpenCodeAdapter {
    pub fn new(base: impl Into<String>) -> Self {
        Self { base: base.into() }
    }

    async fn attach(&self, config: SessionConfig, sink: Arc<dyn PatchSink>, mapper: impl AsyncFnOnce(&Client, &DomWriter) -> Result<Mapper>) -> Result<Box<dyn HarnessSession>> {
        let client = Client::new(&self.base, &config.cwd.to_string_lossy());
        let events = client.endpoint(Method::GET, "/event", None).await?;
        let mapper = Mutex::new(mapper(&client, &DomWriter::new(&*sink)).await?);
        let mode = Mutex::new(config.mode.unwrap_or(SessionMode::Normal));
        let inner = Arc::new(Inner { client, sink, mapper, notify: Notify::new(), context: config.context, mode, closed: AtomicBool::new(false) });
        let worker = tokio::spawn(read_events(inner.clone(), events));
        Ok(Box::new(OpenCodeSession { inner, worker }))
    }
}

fn resumed(dom: &Dom) -> Result<(Mapper, String)> {
    let mapper = Mapper::from_dom(dom)?;
    let id = mapper.native_id().to_owned();
    if id.is_empty() {
        return fail(Errc::Parse, "the session has no OpenCode native_id");
    }
    Ok((mapper, id))
}

#[async_trait]
impl Adapter for OpenCodeAdapter {
    fn harness(&self) -> &'static str {
        HARNESS
    }

    async fn availability(&self) -> Availability {
        let directory = std::env::current_dir().map(|dir| dir.to_string_lossy().into_owned()).unwrap_or_default();
        let client = Client::new(&self.base, &directory);
        let base = &client.base;
        let unreachable = |error: reqwest::Error| {
            let reason = match error.is_connect() || error.is_timeout() {
                true => format!("no OpenCode server at {base}; start `opencode serve`"),
                false => format!("no OpenCode server at {base} (start `opencode serve`): {error}"),
            };
            Availability::unavailable(AvailabilityStatus::Unreachable, reason)
        };
        let ready = |version: Option<String>| Availability { detail: Some(version.clone().unwrap_or_else(|| base.clone())), ..Availability::ready(None, version) };
        match client.probe("/global/health").await {
            Err(error) => unreachable(error),
            Ok((status, health)) if status.is_success() => ready(health.get("version").and_then(Json::as_str).map(str::to_owned)),
            Ok(_) => match client.probe("/config/providers").await {
                Err(error) => unreachable(error),
                Ok((status, _)) if status.is_success() => ready(None),
                Ok((status, _)) => Availability::unavailable(AvailabilityStatus::Incompatible, format!("the server at {base} answered HTTP {status}")),
            },
        }
    }

    fn capabilities(&self) -> Capabilities {
        Capabilities::builder()
            .schema(SCHEMA_VERSION)
            .features(&[Feature::Fork, Feature::Rewind, Feature::Compaction, Feature::Subagents, Feature::PlanMode])
            .model_switch(ModelSwitch::PerTurn)
            .decisions(&[DecisionKind::Approval, DecisionKind::Question])
            .context(&[ContextDelivery::SystemPrompt])
            .mcp_servers()
            .import()
            .export()
            .build()
    }

    async fn start(&self, config: SessionConfig, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        if !config.host_tools.is_empty() || !config.disabled_tools.is_empty() {
            return Err(unsupported(HARNESS, "host tools or disabled tools"));
        }
        let start = config.clone();
        self.attach(config, sink, async move |client: &Client, w: &DomWriter| {
            let native = client.json(Method::POST, "/session", Some(json!({}))).await?;
            for server in &start.mcp_servers {
                let config = match &server.transport {
                    McpTransport::Http { url, headers } => json!({ "type": "remote", "url": url, "headers": headers }),
                    McpTransport::Stdio { command, args, env } => {
                        json!({ "type": "local", "command": std::iter::once(command).chain(args).collect::<Vec<_>>(), "environment": env })
                    }
                };
                client.endpoint(Method::POST, "/mcp", Some(json!({ "name": server.name, "config": config }))).await?;
            }
            Mapper::start(w, &start, native)
        })
        .await
    }

    async fn resume(&self, config: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        let (mut mapper, id) = resumed(dom)?;
        self.attach(config, sink, async move |client: &Client, w: &DomWriter| {
            client.endpoint(Method::GET, &format!("/session/{id}"), None).await?;
            mapper.cancel_turn(w)?;
            Ok(mapper)
        })
        .await
    }

    async fn fork(&self, config: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        let (mut mapper, source) = resumed(dom)?;
        self.attach(config, sink, async move |client: &Client, w: &DomWriter| {
            let native: Json = client.json(Method::POST, &format!("/session/{source}/fork"), Some(json!({}))).await?;
            let Some(id) = native.get("id").and_then(Json::as_str) else { return fail(Errc::Protocol, "the fork response has no id") };
            mapper.set_native_id(w, id)?;
            mapper.cancel_turn(w)?;
            Ok(mapper)
        })
        .await
    }

    fn import(&self, path: &Path, sink: &dyn PatchSink) -> Result<()> {
        OpenCodeNative::import(path, sink)
    }

    fn export(&self, dom: &Dom, path: &Path) -> Result<()> {
        OpenCodeNative::export(dom, path)
    }
}

struct Inner {
    client: Client,
    sink: Arc<dyn PatchSink>,
    mapper: Mutex<Mapper>,
    notify: Notify,
    context: Option<String>,
    mode: Mutex<SessionMode>,
    closed: AtomicBool,
}

impl Inner {
    fn id(&self) -> String {
        self.mapper.locked().native_id().to_owned()
    }

    fn write<T>(&self, f: impl FnOnce(&mut Mapper, &DomWriter) -> Result<T>) -> Result<T> {
        let result = f(&mut self.mapper.locked(), &DomWriter::new(&*self.sink));
        self.notify.notify_waiters();
        result
    }

    fn model(&self) -> Result<Json> {
        let mapper = self.mapper.locked();
        let Some(model) = mapper.model() else { return fail(Errc::InvalidArgument, "no provider/model is selected") };
        let Some((provider, model)) = omgui_settings::models::selector::ModelRef::split(model) else { return fail(Errc::InvalidArgument, "the model must be provider/model") };
        Ok(json!({ "providerID": provider, "modelID": model }))
    }

    fn event(&self, data: &str) {
        match serde_json::from_str::<Event>(data) {
            Ok(event) => {
                if let Err(error) = self.write(|mapper, w| mapper.apply_event(w, event)) {
                    tracing::error!(%error, "OpenCode event mapping failed");
                }
            }
            Err(error) => tracing::warn!("undecodable OpenCode event: {error}: {data}"),
        }
    }
}

async fn read_events(inner: Arc<Inner>, mut events: Response) {
    let (mut buf, mut data) = (Vec::new(), None::<String>);
    loop {
        let chunk = match events.chunk().await {
            Ok(Some(chunk)) => chunk,
            Ok(None) => break,
            Err(error) => {
                tracing::error!(%error, "OpenCode event stream failed");
                break;
            }
        };
        buf.extend_from_slice(&chunk);
        let mut start = 0;
        while let Some(end) = buf[start..].iter().position(|b| *b == b'\n') {
            let line = &buf[start..start + end];
            start += end + 1;
            let line = line.strip_suffix(b"\r").unwrap_or(line);
            if line.is_empty() {
                if let Some(data) = data.take() {
                    inner.event(&data);
                }
            } else if let Some(value) = if line == b"data" { Some(&b""[..]) } else { line.strip_prefix(b"data:") } {
                let value = String::from_utf8_lossy(value.strip_prefix(b" ").unwrap_or(value));
                match &mut data {
                    Some(data) => {
                        data.push('\n');
                        data.push_str(&value);
                    }
                    None => data = Some(value.into_owned()),
                }
            }
        }
        buf.drain(..start);
    }
    inner.closed.store(true, Ordering::Relaxed);
    inner.notify.notify_waiters();
}

struct OpenCodeSession {
    inner: Arc<Inner>,
    worker: JoinHandle<()>,
}

impl Drop for OpenCodeSession {
    fn drop(&mut self) {
        self.worker.abort();
    }
}

impl OpenCodeSession {
    fn open(&self) -> Result<&Inner> {
        if self.inner.closed.load(Ordering::Relaxed) { fail(Errc::Closed, "the session is closed") } else { Ok(&self.inner) }
    }

    fn idle(&self) -> Result<()> {
        if self.state() == SessionState::Idle { Ok(()) } else { fail(Errc::Busy, "a turn is running") }
    }
}

#[async_trait]
impl HarnessSession for OpenCodeSession {
    async fn send(&self, prompt: Prompt) -> Result<()> {
        let inner = self.open()?;
        let id = native::ascending("msg", omgui_util::time::now_ms());
        let mut parts = vec![json!({ "type": "text", "text": prompt.text })];
        for attachment in &prompt.attachments {
            let Ok(url) = reqwest::Url::from_file_path(&attachment.path) else { return fail(Errc::InvalidArgument, "an attachment needs an absolute file path") };
            let filename = attachment.path.file_name().map(|name| name.to_string_lossy().into_owned()).unwrap_or_default();
            parts.push(json!({ "type": "file", "url": url.as_str(), "filename": filename, "mime": attachment.mime.as_deref().unwrap_or("application/octet-stream") }));
        }
        parts.extend(context_notes(&prompt.context));
        let mut body = json!({ "messageID": id, "parts": parts });
        if inner.mapper.locked().model().is_some() {
            body["model"] = inner.model()?;
        }
        use omgui_contracts::harness::with_context;
        let system = with_context(inner.context.as_deref().unwrap_or_default(), prompt.context.iter().filter_map(|block| block.instruction()));
        if inner.context.is_some() || !system.is_empty() {
            body["system"] = json!(system);
        }
        if *inner.mode.locked() == SessionMode::Plan {
            body["agent"] = json!("plan");
        }
        let turn = inner.write(|mapper, w| mapper.begin_turn(w, &id, &prompt))?;
        if let Err(error) = inner.client.endpoint(Method::POST, &format!("/session/{}/prompt_async", inner.id()), Some(body)).await {
            inner.write(|mapper, w| mapper.fail_turn(w, turn, &error.msg))?;
            return Err(error);
        }
        Ok(())
    }

    async fn interrupt(&self) -> Result<()> {
        let inner = self.open()?;
        if self.state() == SessionState::Idle {
            return Ok(());
        }
        inner.client.endpoint(Method::POST, &format!("/session/{}/abort", inner.id()), None).await?;
        inner.write(|mapper, w| mapper.cancel_turn(w))
    }

    async fn answer(&self, decision: NodeId, answer: Answer) -> Result<()> {
        let inner = self.open()?;
        let reply = inner.mapper.locked().plan_reply(decision, &answer)?;
        if let Some(reply) = reply {
            inner.client.endpoint(Method::POST, &reply.path, reply.body).await?;
        }
        inner.write(|mapper, w| mapper.record_answer(w, decision, &answer))
    }

    async fn set_model(&self, selection: ModelSelection) -> Result<()> {
        if selection.role.is_some() {
            return Err(unsupported(HARNESS, "model roles"));
        }
        if !selection.model.contains('/') {
            return fail(Errc::InvalidArgument, "the model must be provider/model");
        }
        self.idle()?;
        self.inner.write(|mapper, w| mapper.set_model(w, &selection.model))
    }

    async fn models(&self) -> Result<Vec<HarnessModel>> {
        let providers: Json = self.inner.client.json(Method::GET, "/config/providers", None).await?;
        let providers = providers.get("providers").and_then(Json::as_array).into_iter().flatten();
        let providers = providers.filter_map(|provider| Some((provider.get("id")?.as_str()?, provider.get("models")?.as_object()?)));
        let models = providers.flat_map(|(provider, models)| {
            models.iter().map(move |(key, model)| {
                let id = model.get("id").and_then(Json::as_str).unwrap_or(key);
                let name = model.get("name").and_then(Json::as_str).unwrap_or(id).to_owned();
                HarnessModel { id: format!("{provider}/{id}"), name, provider: provider.to_owned(), efforts: Vec::new() }
            })
        });
        Ok(models.collect())
    }

    async fn set_mode(&self, mode: SessionMode) -> Result<()> {
        self.idle()?;
        *self.inner.mode.locked() = mode;
        self.inner.write(|mapper, w| w.set(mapper.root(), attr::MODE, mode))
    }

    async fn compact(&self, instructions: Option<String>) -> Result<()> {
        if instructions.is_some() {
            return Err(unsupported(HARNESS, "custom compaction instructions"));
        }
        let body = self.inner.model()?;
        self.inner.client.endpoint(Method::POST, &format!("/session/{}/summarize", self.inner.id()), Some(body)).await.map(drop)
    }

    fn harness(&self) -> &'static str {
        HARNESS
    }

    fn state(&self) -> SessionState {
        if self.inner.closed.load(Ordering::Relaxed) { SessionState::Closed } else { self.inner.mapper.locked().state() }
    }

    async fn wait_idle(&self) -> Result<()> {
        loop {
            let notified = self.inner.notify.notified();
            match self.state() {
                SessionState::Idle => return Ok(()),
                SessionState::Closed => return fail(Errc::Closed, "the session is closed"),
                _ => notified.await,
            }
        }
    }

    async fn shutdown(&self) -> Result<()> {
        self.inner.closed.store(true, Ordering::Relaxed);
        self.worker.abort();
        self.inner.notify.notify_waiters();
        Ok(())
    }
}
