mod account;
mod availability;
mod audio;
mod capabilities;
mod delegation;
pub use delegation::{AccessLevel, check_delegation_limits};
mod editor_files;

pub use account::{
    CommandSpec, HarnessAccount, HarnessTraits, LoginControl, LoginKind, LoginStrategy, LoginUpdate, ModelSettings,
    SignInMethod, SignInState, UrlOpener,
};
pub use audio::{AudioCommand, AudioEvent, AudioResponse, AudioRequest, LivePhase, LiveRole};
pub use availability::{Availability, AvailabilityStatus};
pub use editor_files::DraftAttachments;
pub use capabilities::{Capabilities, CapsBuilder, ContextDelivery, Feature, ModelSwitch};

use crate::tools::ToolSpec;
use async_trait::async_trait;
use omgui_core::{Dom, Draft, Node, NodeId, PatchSink, SessionMode, TodoState, attr, is_harness_root_todo};
use omgui_util::error::{Errc, Error, Result};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::future::Future;
use std::path::{Path, PathBuf};
use std::pin::Pin;
use std::sync::Arc;

pub fn unsupported(harness: &str, what: &str) -> Error {
    Error::new(Errc::Unsupported, format!("{harness} doesn't support {what}"))
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RewindBinding {
    pub session_id: String,
    pub operation_id: String,
    pub target: NodeId,
}

impl RewindBinding {
    pub fn matches_session(&self, source: &Dom, running_session: &str) -> bool {
        !self.operation_id.is_empty() && self.session_id == running_session
            && source.root().and_then(|node| node.str_attr(omgui_core::attr::ID)) == Some(running_session)
    }
}

/// Native changes to apply with the confirmed journal truncation.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RewindReceipt {
    pub binding: RewindBinding,
    pub editor_text: String,
    pub root_attrs: Vec<(String, Option<String>)>,
}

/// An adapter receipt extension, not a session attribute. An empty snapshot clears the list.
pub const OMP_REWIND_TODOS_ATTR: &str = "x-omp-rewind-todos";

/// A row in OMP's ordered current-todo snapshot: text, state, and optional phase.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct OmpRewindTodo(pub String, pub TodoState, pub Option<String>);

/// Current OMP todos, in root sibling order, including the legacy unmarked numeric slots.
pub fn omp_root_todos(dom: &Dom) -> impl Iterator<Item = &Node> {
    dom.root().filter(|root| root.str_attr(attr::HARNESS) == Some("omp")).into_iter()
        .flat_map(move |root| dom.children(root.id).filter(move |node| is_harness_root_todo(root, node)))
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum RewindOutcome {
    Confirmed(RewindReceipt),
    Unchanged(Error),
    Unknown(Error),
}

/// Persist the confirmation before the adapter updates its local projection.
pub type RewindRecorder = dyn Fn(&RewindReceipt) -> Result<()> + Send + Sync;

pub type CheckpointFork = Pin<Box<dyn Future<Output = Result<Box<dyn HarnessSession>>> + Send>>;
pub type LaunchRewindFork = Box<dyn FnOnce(SessionConfig, Dom, Arc<dyn PatchSink>) -> CheckpointFork + Send>;
type PrepareRewindFork = dyn Fn(&SessionConfig, &Dom) -> Result<PreparedRewindFork> + Send + Sync;

/// The initial journal changes and their corresponding native fork launch.
pub struct PreparedRewindFork {
    drafts: Vec<Draft>,
    launch: LaunchRewindFork,
}

impl PreparedRewindFork {
    pub fn new(drafts: Vec<Draft>, launch: impl FnOnce(SessionConfig, Dom, Arc<dyn PatchSink>) -> CheckpointFork + Send + 'static) -> Self {
        Self { drafts, launch: Box::new(launch) }
    }

    pub fn into_parts(self) -> (Vec<Draft>, LaunchRewindFork) { (self.drafts, self.launch) }
}

/// Adapter-owned proof of a native fork at one exact retained prefix.
#[derive(Clone)]
pub struct VerifiedRewindCheckpoint(Arc<PrepareRewindFork>);

impl VerifiedRewindCheckpoint {
    pub fn new(prepare: impl Fn(&SessionConfig, &Dom) -> Result<PreparedRewindFork> + Send + Sync + 'static) -> Self {
        Self(Arc::new(prepare))
    }

    /// Prepare the fork's journal changes without launching the native process.
    pub fn prepare(&self, config: &SessionConfig, dom: &Dom) -> Result<PreparedRewindFork> {
        (self.0)(config, dom)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum McpTransport {
    Stdio { command: String, args: Vec<String>, env: BTreeMap<String, String> },
    Http { url: String, headers: BTreeMap<String, String> },
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct McpServerSpec {
    pub name: String,
    pub transport: McpTransport,
}

#[derive(Clone)]
pub struct McpAuthChallenge {
    pub url: String,
    pub callback_expected: bool,
}

#[derive(Clone)]
pub struct McpAuthStatus {
    pub required: Vec<String>,
    pub connected: Vec<String>,
}

/// A UI snapshot from a successful MCP tool result in this live local session.
pub struct McpApp {
    /// The live provider supports app-initiated calls scoped to this server.
    pub server_tools: bool,
    pub result: NodeId,
    pub server: String,
    pub tool: String,
    pub uri: String,
    pub html: String,
    pub input: serde_json::Value,
    pub output: serde_json::Value,
}

/// A native permission request from the harness while an MCP app tool is running.
pub struct McpAppPermission {
    pub view: u64,
    pub result: NodeId,
    pub request_id: String,
    pub tool: String,
    pub arguments: serde_json::Value,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum QueueKind {
    Steering,
    FollowUp,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "camelCase", default)]
pub struct BtwTurn {
    pub question: String,
    pub answer: String,
    pub status: String,
    pub error: Option<String>,
}

#[derive(Clone, Debug, Default, PartialEq, Deserialize)]
#[serde(rename_all = "camelCase", default)]
pub struct BtwRecord {
    pub id: String,
    pub question: String,
    pub answer: String,
    pub status: String,
    pub error: Option<String>,
    pub follow_ups: Vec<BtwTurn>,
    pub updated_at: f64,
}

impl BtwRecord {
    pub fn running(&self) -> bool {
        self.follow_ups.last().map_or(self.status.as_str(), |turn| turn.status.as_str()) == "running"
    }
}

#[derive(Clone, Debug, PartialEq)]
pub enum SessionEvent {
    QueueUpdate { steering: Vec<String>, follow_up: Vec<String> },
    DictationState { capture_id: String, state: String },
    DictationTranscript { capture_id: String, text: String },
    DictationEnd { capture_id: String, text: String, error: Option<String> },
    BtwRecord(BtwRecord),
    BtwDelta { record_id: String, delta: String },
    Notice(String),
    McpAuthChanged,
    NativeTitleReady,
}

#[derive(Clone, Default)]
pub struct SessionConfig {
    pub session_id: String,
    pub node: String,
    pub cwd: PathBuf,
    pub project: Option<String>,
    pub model: Option<String>,
    pub model_role: Option<String>,
    pub effort: Option<String>,
    pub mode: Option<SessionMode>,
    pub approval_mode: Option<String>,
    pub delegated_access: Option<AccessLevel>,
    /// The original caller's working directory for delegated policy, not the worker's checkout.
    /// Only filled from local OMP lineage; this path does not itself grant tool access.
    pub delegation_source_cwd: Option<PathBuf>,
    /// An app-owned folder for a delegated child's private harness state (settings, scratch files).
    /// The adapter may create anything inside it and keeps it between launches of the same child.
    pub private_dir: Option<PathBuf>,
    pub approval_selection: Option<String>,
    pub context: Option<String>,
    pub instructions: Option<String>,
    pub mcp_servers: Vec<McpServerSpec>,
    pub host_tools: Vec<ToolSpec>,
    pub disabled_tools: Vec<String>,
    /// Tools the harness may run without asking, in its native naming.
    pub allowed_tools: Vec<String>,
    pub env: BTreeMap<String, String>,
    pub executable: Option<PathBuf>,
    pub named: bool,
    pub session_events: Option<tokio::sync::mpsc::UnboundedSender<SessionEvent>>,
}

impl std::fmt::Debug for SessionConfig {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let mut d = f.debug_struct("SessionConfig");
        d.field("session_id", &self.session_id).field("node", &self.node).field("cwd", &self.cwd);
        d.field("project", &self.project).field("model", &self.model).field("mode", &self.mode);
        d.field("approval_mode", &self.approval_mode).field("host_tools", &self.host_tools.len());
        d.field("mcp_servers", &self.mcp_servers.len()).finish_non_exhaustive()
    }
}

/// A file the harness loads and runs at startup without asking, shown to the user before a delegated launch.
/// Two reviews match only when every file has the same `level`, file name and full `content`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LaunchReviewFile {
    pub path: PathBuf,
    /// How many folders above the session folder the file's `.agents` folder sits (0 = the session folder).
    pub level: usize,
    /// The file's full content; files too large or unreadable to show refuse the launch instead.
    pub content: String,
}

impl LaunchReviewFile {
    /// Whether `other` is the same startup file: same place relative to the session folder, same name, same bytes.
    pub fn same(&self, other: &Self) -> bool {
        self.level == other.level && self.path.file_name() == other.path.file_name() && self.content == other.content
    }
}

/// Whether two launch reviews list the same startup files in the same order; see `LaunchReviewFile::same`.
pub fn same_launch_review(a: &[LaunchReviewFile], b: &[LaunchReviewFile]) -> bool {
    a.len() == b.len() && a.iter().zip(b).all(|(a, b)| a.same(b))
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Attachment {
    pub path: PathBuf,
    pub mime: Option<String>,
}

impl Attachment {
    pub fn image_mime(&self) -> Option<&str> {
        self.mime.as_deref().filter(|m| is_inline_image(m))
    }
}

pub fn is_inline_image(mime: &str) -> bool { mime.starts_with("image/") && mime != "image/svg+xml" }

pub fn mention(path: &str) -> String {
    if path.contains(|c: char| c.is_whitespace() || c == '@') { format!("@\"{path}\"") } else { format!("@{path}") }
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Prompt {
    pub text: String,
    pub attachments: Vec<Attachment>,
    /// Local editor references used to compose this prompt, preserved on its journal message.
    pub editor_files: DraftAttachments,
    pub by: String,
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Answer {
    pub values: Vec<String>,
    pub reason: Option<String>,
    pub by: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ModelSelection {
    pub model: String,
    pub role: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HarnessModel {
    pub id: String,
    pub name: String,
    pub provider: String,
    pub efforts: Vec<String>,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum SessionState {
    Idle,
    Running,
    Waiting,
    Closed,
}

#[async_trait]
pub trait Adapter: Send + Sync {
    fn harness(&self) -> &'static str;

    /// Initial conversation mode for a desktop launch. Adapters with native permission
    /// state can defer this decision until they attach to the host journal.
    fn launch_session_mode(&self, projected: Option<SessionMode>) -> Option<SessionMode> {
        Some(projected.unwrap_or(SessionMode::Normal))
    }

    /// Display the persisted effective permission for the current host preference.
    fn saved_approval_mode<'a>(&self, _journal: &'a Dom, _configured: Option<&str>, _selection: Option<&str>) -> Option<&'a str> { None }

    async fn availability(&self) -> Availability {
        Availability::unavailable(AvailabilityStatus::Unknown, format!("{} doesn't report availability", self.harness()))
    }

    fn capabilities(&self) -> Capabilities;

    fn delegation_access(&self) -> &'static [AccessLevel] { &[] }

    /// Files in or above `cwd` that this harness would load and run at startup without asking
    /// (hooks, MCP servers). A delegated launch shows them to the user and waits for approval.
    fn launch_review(&self, _cwd: &Path) -> Result<Vec<LaunchReviewFile>> { Ok(Vec::new()) }

    async fn start(&self, config: SessionConfig, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>>;

    async fn resume(&self, config: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>>;

    async fn resume_for_rewind(&self, _config: SessionConfig, _dom: &Dom, _sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        Err(unsupported(self.harness(), "reconnecting to rewind"))
    }

    /// Restore adapter lineage on a local journal. The loader returns its copied parent prefix,
    /// or None when the host created this journal independently.
    fn restore_fork_lineage(&self, _dom: &Dom, _prefix: &dyn Fn() -> Result<Option<Dom>>) -> Result<Vec<Draft>> {
        Ok(Vec::new())
    }

    /// Initialize adapter lineage before publishing a new fork journal.
    fn prepare_fork(&self, _dom: &Dom) -> Result<Vec<Draft>> { Ok(Vec::new()) }

    async fn fork(&self, _config: SessionConfig, _dom: &Dom, _sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        Err(unsupported(self.harness(), "fork"))
    }

    /// Whether the journal identifies this user message as an in-place rewind target.
    fn can_rewind_message(&self, dom: &Dom, target: NodeId) -> bool {
        dom.get(target).is_some_and(|node| node.is_user_message())
    }

    fn verify_rewind_checkpoint(&self, _prefix: &Dom) -> Option<VerifiedRewindCheckpoint> { None }

    fn import(&self, _native: &Path, _sink: &dyn PatchSink) -> Result<()> { Err(unsupported(self.harness(), "import")) }

    fn export(&self, _dom: &Dom, _out: &Path) -> Result<()> { Err(unsupported(self.harness(), "export")) }
}

#[derive(Clone, Debug)]
pub struct SubagentTranscript {
    pub dom: Dom,
    pub addressable: bool,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "camelCase", default)]
pub struct TokenUsage {
    pub input: u64,
    pub output: u64,
    pub cache_read: u64,
    pub cache_write: u64,
    pub total: u64,
}

#[derive(Clone, Debug, Default, PartialEq, Deserialize)]
#[serde(rename_all = "camelCase", default)]
pub struct SessionStats {
    pub tokens: TokenUsage,
    pub cost: f64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
#[serde(tag = "op", rename_all = "lowercase")]
pub enum GoalOp {
    Get,
    Create {
        objective: String,
        #[serde(skip_serializing_if = "Option::is_none")]
        token_budget: Option<u64>,
    },
    Resume,
    Pause,
    Drop,
}

#[derive(Clone, Debug, Default, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct GoalInfo {
    pub objective: String,
    pub status: String,
    #[serde(default)]
    pub tokens_used: u64,
    pub token_budget: Option<u64>,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq, serde::Serialize)]
#[serde(rename_all = "lowercase")]
pub enum CacheWarming { Off, Streaming, Idle }

#[derive(Copy, Clone, Debug, PartialEq, Eq, serde::Serialize)]
#[serde(rename_all = "kebab-case")]
pub enum QueueMode { All, OneAtATime }

#[derive(Copy, Clone, Debug, PartialEq, Eq, serde::Serialize)]
#[serde(rename_all = "lowercase")]
pub enum InterruptMode { Immediate, Wait }

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum SessionOption {
    Fast(bool),
    Slow(bool),
    AutoCompaction(bool),
    AutoRetry(bool),
    CacheWarming(CacheWarming),
    Steering(QueueMode),
    FollowUp(QueueMode),
    Interrupt(InterruptMode),
}

/// A recovered draft can be discarded only after the adapter observes native acceptance.
#[derive(Debug)]
pub enum DeliveryError { Rejected(Error), Uncertain(Error) }

impl DeliveryError {
    pub fn into_error(self) -> Error {
        match self { Self::Rejected(error) | Self::Uncertain(error) => error }
    }
}

pub enum RecoveredInput {
    Prompt(Prompt),
    Shell { command: String, exclude: bool },
}

/// Reserve dispatch before the host removes a notice from its queue. While waiting,
/// the host can withdraw a result or question that no longer needs delivery.
pub type NoticeSender = Box<dyn FnOnce(Prompt) -> Pin<Box<dyn Future<Output = Result<()>> + Send>> + Send>;
pub enum NoticeAdmission {
    Ready(NoticeSender),
    Wait(Pin<Box<dyn Future<Output = ()> + Send>>),
}

#[async_trait]
pub trait HarnessSession: Send + Sync {
    async fn send(&self, prompt: Prompt) -> Result<()>;
    fn reserve_notice(self: Arc<Self>) -> NoticeAdmission where Self: 'static {
        NoticeAdmission::Ready(Box::new(move |prompt| Box::pin(async move { self.send(prompt).await })))
    }

    async fn deliver_recovered(&self, input: RecoveredInput) -> Result<(), DeliveryError> {
        let sent = match input {
            RecoveredInput::Prompt(prompt) => self.send(prompt).await,
            RecoveredInput::Shell { command, exclude } => self.shell(command, exclude).await,
        };
        Err(DeliveryError::Uncertain(sent.err().unwrap_or_else(|| unsupported(self.harness(), "confirming prompt delivery"))))
    }

    async fn interrupt(&self) -> Result<()>;

    async fn answer(&self, decision: NodeId, answer: Answer) -> Result<()>;

    async fn mcp_auth_status(&self) -> Result<McpAuthStatus> { Err(unsupported(self.harness(), "MCP sign-in")) }

    async fn start_mcp_auth(&self, _server: &str) -> Result<Option<McpAuthChallenge>> { Err(unsupported(self.harness(), "MCP sign-in")) }

    async fn finish_mcp_auth(&self, _server: &str, _callback: &str) -> Result<()> { Err(unsupported(self.harness(), "MCP sign-in")) }

    async fn reconnect_mcp(&self, _server: &str) -> Result<()> { Err(unsupported(self.harness(), "MCP reconnect")) }

    fn mcp_apps(&self) -> Option<tokio::sync::watch::Receiver<Vec<Arc<McpApp>>>> { None }

    /// Run a call confirmed by the user, scoped to this result's live app server.
    async fn call_mcp_app_tool(&self, _view: u64, _app: NodeId, _tool: &str, _arguments: serde_json::Value) -> Result<serde_json::Value> {
        Err(unsupported(self.harness(), "MCP Apps"))
    }

    fn mcp_app_permission(&self) -> Option<tokio::sync::watch::Receiver<Option<Arc<McpAppPermission>>>> { None }

    fn answer_mcp_app_permission(&self, _view: u64, _result: NodeId, _request_id: &str, _allow: bool) -> Result<()> {
        Err(unsupported(self.harness(), "MCP app permissions"))
    }

    async fn set_model(&self, _selection: ModelSelection) -> Result<()> { Err(unsupported(self.harness(), "set_model")) }

    async fn set_mode(&self, _mode: SessionMode) -> Result<()> { Err(unsupported(self.harness(), "set_mode")) }

    async fn models(&self) -> Result<Vec<HarnessModel>> { Err(unsupported(self.harness(), "listing models")) }

    async fn set_effort(&self, _effort: String) -> Result<()> { Err(unsupported(self.harness(), "set_effort")) }

    async fn compact(&self, _instructions: Option<String>) -> Result<()> { Err(unsupported(self.harness(), "compact")) }

    /// A live adapter may project the acknowledged title into the journal itself.
    fn publishes_rename(&self) -> bool { false }

    /// This recovered input is a native rename control and will not start a turn.
    fn is_recovered_rename(&self, _prompt: &Prompt) -> bool { false }

    /// Apply an explicit offline title edit only to the confirmed destination.
    async fn restore_offline_title(&self, _destination: &str, _title: &str) -> Result<()> { Err(unsupported(self.harness(), "offline rename")) }

    fn effective_approval_mode(&self) -> Option<String> { None }

    async fn rename(&self, _name: String) -> Result<()> { Err(unsupported(self.harness(), "rename")) }

    async fn clear_context(&self) -> Result<()> { Err(unsupported(self.harness(), "clear_context")) }

    async fn cancel_subagent(&self, _id: &str) -> Result<bool> { Err(unsupported(self.harness(), "cancel_subagent")) }

    async fn set_option(&self, _option: SessionOption) -> Result<()> { Err(unsupported(self.harness(), "set_option")) }

    async fn shell(&self, _command: String, _exclude_from_context: bool) -> Result<()> { Err(unsupported(self.harness(), "shell")) }

    async fn subagent_transcript(&self, _id: &str) -> Result<SubagentTranscript> {
        Err(unsupported(self.harness(), "reading subagent conversations"))
    }

    async fn message_subagent(&self, _id: &str, _text: String) -> Result<()> {
        Err(unsupported(self.harness(), "messaging subagents"))
    }

    async fn predict_word(&self, _text: String, _cursor: u32) -> Result<Option<String>> {
        Err(unsupported(self.harness(), "word prediction"))
    }

    async fn predict_word_feedback(&self, _text: String, _cursor: u32, _suggestion: String, _accepted: bool) -> Result<()> {
        Err(unsupported(self.harness(), "word prediction"))
    }

    async fn rewind_in_place(&self, _binding: &RewindBinding, _source: &Dom, _user_index: usize, _text: &str, _record: &RewindRecorder) -> RewindOutcome {
        RewindOutcome::Unchanged(unsupported(self.harness(), "rewind in place"))
    }

    /// Rebind runtime caches to the committed DOM after local rewind recovery.
    fn rewind_applied(&self, _dom: &Dom) {}

    async fn stats(&self) -> Result<SessionStats> {
        Err(unsupported(self.harness(), "session stats"))
    }

    async fn promote_queued(&self, _message: String) -> Result<bool> {
        Err(unsupported(self.harness(), "promoting queued messages"))
    }

    async fn remove_queued(&self, _message: String, _queue: QueueKind) -> Result<bool> {
        Err(unsupported(self.harness(), "removing queued messages"))
    }

    async fn btw(&self, _question: String, _record_id: Option<String>) -> Result<BtwRecord> {
        Err(unsupported(self.harness(), "side questions"))
    }

    async fn btw_cancel(&self, _record_id: Option<String>) -> Result<bool> {
        Err(unsupported(self.harness(), "cancelling side questions"))
    }

    async fn btw_history(&self) -> Result<Vec<BtwRecord>> {
        Err(unsupported(self.harness(), "side question history"))
    }

    async fn goal(&self, _op: GoalOp) -> Result<Option<GoalInfo>> {
        Err(unsupported(self.harness(), "goal mode"))
    }
    async fn handoff(&self, _instructions: Option<String>) -> Result<()> {
        Err(unsupported(self.harness(), "handoff"))
    }

    async fn export_html(&self, _output_path: Option<String>) -> Result<String> {
        Err(unsupported(self.harness(), "HTML export"))
    }

    fn supports_live_voice(&self) -> bool { false }

    fn audio_events(&self) -> Option<tokio::sync::broadcast::Receiver<AudioEvent>> { None }

    /// Queues the command immediately, preserving order when a stop follows a pending start.
    fn audio_request(&self, _command: AudioCommand) -> Result<AudioRequest> {
        Err(unsupported(self.harness(), "audio capture"))
    }

    async fn dictation_start(&self, _capture_id: String) -> Result<()> {
        Err(unsupported(self.harness(), "dictation"))
    }

    async fn dictation_stop(&self) -> Result<String> {
        Err(unsupported(self.harness(), "dictation"))
    }

    fn harness(&self) -> &'static str;

    fn state(&self) -> SessionState;

    /// Whether already submitted input still occupies the foreground when the desktop
    /// journal shows no open turn. Read consistently with the adapter's journal writes.
    fn has_pending_input(&self) -> bool { false }

    async fn wait_idle(&self) -> Result<()>;

    async fn shutdown(&self) -> Result<()>;
}
