//! What the root app plugs into the session feature: registered in the [`App`] state map by the root.
//! Fan-out slices run in their order; every upcall has a same-named wrapper below that callers here use.

use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::Arc;

use iced::{Element, Task};
use omgui_bus::SessionId;
use omgui_contracts::harness::{Answer, HarnessSession, NoticeSender, Prompt, SessionConfig};
use omgui_contracts::tools::ToolSpec;
use omgui_core::{Dom, JobStatus, NodeId};
use omgui_p2p::{RemoteSession, RemoteView};
use omgui_session::rewind::DraftAttachments;
use omgui_remote::RemoteService;
use omgui_settings::models::selector::Selector;
use omgui_updater::Updater;

use omgui_ui_core::app::{App, Message};
use crate::sessions::delegation::DelegatedSend;
use crate::sessions::{Change, Msg, Session, Spawn, Target};
use crate::tool_info::ToolInfo;

/// A file to open, with an optional 1-based line and column to put the cursor on.
#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub struct FileRef {
    pub path: PathBuf,
    pub line: Option<usize>,
    pub column: Option<usize>,
}

/// What a script run does once its session started: the commit and its result.
pub type StartCommit = Box<dyn FnOnce(&mut App) -> (Task<Message>, Result<(), String>)>;
type Changed = fn(&mut App, &Change) -> Task<Message>;
type Chip = fn(&App) -> Option<Element<'_, Message>>;
type HostTools = fn(&App, &SessionConfig, &Target<'_>) -> Vec<ToolSpec>;
type OmpToolNames = fn(&App) -> Option<Result<Vec<String>, String>>;
type AnswerCard = fn(&mut App, &SessionId, NodeId, &Answer) -> Option<Result<(), String>>;
type View = fn(&App) -> Element<'_, Message>;
type McpAuthView = for<'a, 'b, 'c> fn(&'b App, &'a Session, &'c SessionId) -> Option<Element<'a, Message>>;
type RemoteOpened = fn(&mut App, Arc<RemoteView>, String) -> Task<Message>;
type OpenCopy = fn(&mut App, &str, Option<String>) -> Result<(SessionId, Task<Message>), String>;
type RoleCandidates = fn(&App, &str) -> Option<Result<Vec<Selector>, String>>;

/// The session behaviour the lifecycle leaf implements; each function has a same-path wrapper in this crate.
pub struct Lifecycle {
    pub update: fn(&mut App, Msg) -> Task<Message>,
    pub react: Changed,
    pub send: fn(&mut App, SessionId, Prompt) -> Task<Message>,
    pub rewind: fn(&mut App, &SessionId, NodeId) -> Task<Message>,
    pub config: fn(&App, &Target<'_>, Option<&Dom>) -> SessionConfig,
    pub start: fn(&mut App, Option<Prompt>) -> Task<Message>,
    pub start_from_center: fn(&mut App, Option<Prompt>) -> Task<Message>,
    pub spawn: fn(&mut App, Spawn) -> Task<Message>,
    pub open: fn(&mut App, SessionId) -> Task<Message>,
    pub open_copy: OpenCopy,
    pub load_child: fn(&mut App, &SessionId, &SessionId, Dom) -> Task<Message>,
    pub activate: fn(&mut App, Option<SessionId>) -> Task<Message>,
    pub resume: fn(&mut App, SessionId, Option<Prompt>) -> Task<Message>,
    pub reserve_notice: fn(&mut App, &SessionId) -> Result<NoticeSender, Task<Message>>,
    pub send_notice: fn(&mut App, SessionId, Prompt, NoticeSender) -> Task<Message>,
    pub send_recovered: fn(&mut App, SessionId, Prompt) -> Task<Message>,
    pub interrupt: fn(&mut App, &SessionId) -> Task<Message>,
    pub interrupt_and_close: fn(&mut App, &str) -> Task<Message>,
    pub close: fn(&mut App, &str, bool) -> Task<Message>,
    pub replace: fn(&mut App, &str, Option<SessionId>, bool) -> Task<Message>,
    pub delete: fn(&mut App, &str) -> Task<Message>,
    pub release_worker: fn(&mut App, &str),
    pub read_turns: fn(&mut App, Vec<SessionId>) -> Task<Message>,
    pub restart_for_access: fn(&mut App, &str) -> (bool, Task<Message>),
    pub maybe_restart: fn(&mut App, &SessionId) -> Task<Message>,
    pub locate_roles: fn(&App) -> Task<Message>,
    pub roles_candidates: RoleCandidates,
    pub remember_draft: fn(&mut App, &SessionId),
    pub fork_at: fn(&mut App, &str, NodeId) -> Task<Message>,
    pub plan_chip: View,
    pub goal_chip: Chip,
    pub answer_plan: fn(&mut App, SessionId, NodeId, Answer) -> Task<Message>,
    pub transfer_screen: View,
    pub mcp_auth_view: McpAuthView,
    pub remote_list: fn(&mut App, &[RemoteSession]),
    pub remote_show: fn(&mut App, &str) -> Option<Task<Message>>,
    pub remote_opened: RemoteOpened,
    pub remote_close: fn(&mut App) -> Task<Message>,
    pub remote_answer: fn(&mut App, NodeId, Answer) -> Task<Message>,
    pub remote_view: Chip,
    pub harness_boot: fn(&mut App) -> Task<Message>,
    pub probe_all: fn(&mut App) -> Task<Message>,
    pub set_access: fn(&mut App, String) -> Task<Message>,
    pub harness_update: fn(&mut App, crate::harness::Msg) -> Task<Message>,
    pub access_chip: Chip,
    pub harness_chip: Chip,
    pub harness_tab: for<'a, 'b> fn(&'a App, &'b str) -> Option<Element<'a, Message>>,
}

pub struct Hooks {
    /// The session behaviour, implemented by the lifecycle leaf.
    pub lifecycle: Lifecycle,
    pub jam_root: fn(&App, &str) -> Option<String>,
    pub jam_control: fn(&mut App, &str, &str, omgui_jam::run::Control) -> Task<Message>,
    pub jam_graph_apply: fn(&mut App, &str, Option<&str>, &str, bool) -> Result<Task<Message>, String>,
    pub jam_approve: fn(&mut App, &str, &str, &str, bool) -> Task<Message>,
    pub jam_permissions: fn(&mut App, &str, &str) -> Task<Message>,
    pub jam_chip: Chip,
    pub jam_start_config: fn(&mut App, &str, &str, BTreeMap<String, String>, bool) -> Result<Task<Message>, String>,
    pub jam_start_source: fn(&mut App, &str, &str, BTreeMap<String, String>, bool, bool) -> Result<Task<Message>, String>,
    pub jam_configs: fn(&App, &str) -> Vec<omgui_jam::graph::ConfigInfo>,
    pub jam_save_config: fn(&App, &str, &str, &str, bool) -> Result<(), String>,
    pub jam_graph_validate: fn(&App, &str, &omgui_jam::run::Run, &str) -> Vec<omgui_jam::graph::LoadError>,
    /// The chat's session changes: first for append-only patches and remote sessions, otherwise after the session's own.
    pub changed_chat: &'static [Changed],
    /// The decisions' session changes: after the chat's on remote sessions, otherwise after the panels'.
    pub changed_decisions: &'static [Changed],
    /// Session changes for append-only patches, after the chat's own.
    pub changed_appended: &'static [Changed],
    /// Session changes after the chat's and before the decisions' own.
    pub changed_panels: &'static [Changed],
    /// Session changes after the decisions' and before the harness settings' own.
    pub changed: &'static [Changed],
    /// Adds a feature's settings to a starting session's config.
    pub contribute: &'static [fn(&App, &mut SessionConfig, &Target<'_>)],
    /// A feature's host tools for a starting session.
    pub host_tools: &'static [HostTools],
    /// Adjusts an outgoing prompt before the session's own adjustments.
    pub before_send: &'static [fn(&mut App, &SessionId, &mut Prompt)],

    pub contribute_delegated: fn(&App, &mut SessionConfig, &Target<'_>, Option<String>),
    pub finish_delegation: fn(&mut App, &str, JobStatus, String) -> Task<Message>,
    pub release_delegation_results: fn(&mut App, &SessionId) -> Task<Message>,
    pub forget_session: fn(&App, &str),
    pub cancel_delegation: fn(&mut App, &str, &str) -> Task<Message>,
    pub detach_delegation: fn(&mut App, &str, &str) -> Task<Message>,
    pub close_delegations: fn(&mut App, &str) -> Task<Message>,
    pub reserve_delegated_turn: fn(&mut App, &str) -> Result<(), &'static str>,
    pub starting_delegation: fn(&App, &str) -> bool,
    pub is_active_child: fn(&App, &str, &str) -> bool,
    pub answer_card: AnswerCard,
    pub answer_delegated_question: AnswerCard,
    pub begin_delegated_send: fn(&mut App, &str) -> Option<DelegatedSend>,
    pub opens_current_turn: fn(&DelegatedSend, &App, &str) -> bool,
    /// The remote hosts the tools feature knows.
    pub hosts: fn(&App) -> Vec<String>,
    /// The surface tools the app hosts, listed among the built-in tools.
    pub tool_specs: fn(&App) -> Vec<ToolSpec>,
    /// The sandbox's worker tool, listed among the built-in tools.
    pub sandbox_tool: fn(&App) -> ToolInfo,
    /// The models a delegated session on `harness` may pick.
    pub delegation_models: fn(&App, &str) -> Vec<String>,
    /// The remote service remote shells connect through (owned by the tools feature).
    pub remote_service: fn(&App) -> Arc<RemoteService>,
    pub omp_tool_names: OmpToolNames,
    pub relist_omp_tools: fn(&mut App) -> Task<Message>,

    pub transition_failed: fn(&mut App, &str) -> bool,
    pub in_transition: fn(&App) -> bool,
    pub session_starting: fn(&mut App) -> u64,
    pub current_session_attempt: fn(&App, u64) -> bool,
    pub session_started: fn(&mut App, &SessionId, StartCommit) -> Task<Message>,
    pub session_cancelled: fn(&mut App),
    pub context_changed: fn(&mut App),

    pub installation: fn(&App, &str) -> Option<(Updater, String)>,
    pub set_model: fn(&mut App, &str, Option<&str>) -> Task<Message>,
    /// The `provider/model[:thinking]` strings the `/model` argument completes from.
    pub model_completions: fn(&App) -> Vec<String>,
    pub model_chip: Chip,
    pub effort_chip: Chip,
    pub workflow_chip: Chip,
    pub workflow_rules: Chip,
    pub project_chip: Chip,
    pub fork_remote: fn(&mut App, String, String) -> Task<Message>,

    pub btw_ask: fn(&mut App, &str) -> Task<Message>,
    pub files_paths: fn(&App) -> Vec<String>,
    pub files_refresh: fn(&mut App) -> Task<Message>,
    pub diff_refresh: fn(&mut App) -> Task<Message>,
    pub tree_refresh: fn(&mut App) -> Task<Message>,
    pub tree_turns_read: fn(&mut App) -> Task<Message>,
    pub subagents_send: fn(&mut App, &SessionId, Prompt) -> Task<Message>,
    pub subagents_can_send: fn(&App, &SessionId) -> Result<(), String>,
    pub open_mcp_app: fn(&mut App, SessionId, NodeId) -> Task<Message>,
    pub open_ref: fn(&mut App, FileRef, bool) -> Task<Message>,
    pub follow: fn(&mut App, PathBuf) -> Task<Message>,

    pub answer: fn(&mut App, SessionId, NodeId, Answer) -> Task<Message>,
    /// The outcome an answer's message reports, if it is the decisions' answered message.
    pub answered: fn(&Message) -> Option<&Result<(), String>>,
    /// Whether a session's decision card is open for an answer.
    pub decision_open: fn(&Session, NodeId) -> bool,
    pub answer_failed: fn(&mut App, &str, NodeId, Option<String>),
    /// A session's decision card shown in its transcript.
    pub card: for<'a, 'b> fn(&'a App, &'b SessionId, NodeId) -> Element<'a, Message>,

    pub unsent_prompt: fn(&mut App, Option<&SessionId>, Prompt) -> Task<Message>,
    pub unsent: fn(&mut App, Option<&SessionId>, &str) -> Task<Message>,
    pub release: fn(&mut App, &SessionId) -> Task<Message>,
    pub starting: fn(&mut App, bool, bool),
    pub started: fn(&mut App, &SessionId),
    pub succeeded: fn(&mut App, &SessionId, Option<&SessionId>),
    pub start_failed: fn(&mut App),
    pub audio_start_failed: fn(&mut App, &SessionId),
    pub pending_center_send: fn(&App) -> bool,
    pub finish_image_delivery: fn(&mut App, &SessionId),
    pub has_editor_history: fn(&App, &SessionId) -> bool,
    pub recovered_editor: fn(&App, &SessionId) -> Option<(String, DraftAttachments)>,
    pub replace_recovered_draft: fn(&mut App, &SessionId, &str, DraftAttachments),
    pub rewind_draft: fn(&mut App, &SessionId, &str, DraftAttachments, &str) -> Task<Message>,
    pub script_prompt: fn(&mut App, &Option<SessionId>, &str) -> Task<Message>,
    pub script_insert: fn(&mut App, &Option<SessionId>, &str) -> Task<Message>,
    pub draft_text: fn(&App, Option<&SessionId>) -> String,
    pub dictation_closing: fn(&mut App, &Arc<dyn HarnessSession>),
    pub audio_owns: fn(&App, &Arc<dyn HarnessSession>) -> bool,
    /// The message reporting that a dictating harness instance was shut down.
    pub audio_released: fn(usize, Option<String>) -> Message,
    pub chat_view: for<'a, 'b> fn(&'a App, Option<&'b SessionId>) -> Element<'a, Message>,
    /// Restores the window from the tray and opens the session whose notification was clicked.
    #[cfg(windows)]
    pub open_notification: fn(&mut App, SessionId) -> Task<Message>,
}

fn hooks(app: &App) -> &Hooks { app.state::<Hooks>() }

/// The lifecycle row, for the same-path wrappers over the session behaviour.
pub(crate) fn lifecycle(app: &App) -> &Lifecycle { &hooks(app).lifecycle }

pub fn jam_root(app: &App, session: &str) -> Option<String> { (hooks(app).jam_root)(app, session) }
pub fn jam_control(app: &mut App, root: &str, run: &str, control: omgui_jam::run::Control) -> Task<Message> {
    let send = hooks(app).jam_control;
    send(app, root, run, control)
}
pub fn jam_graph_apply(app: &mut App, root: &str, run: Option<&str>, source: &str, paused: bool) -> Result<Task<Message>, String> {
    let apply = hooks(app).jam_graph_apply;
    apply(app, root, run, source, paused)
}
pub fn jam_approve(app: &mut App, root: &str, run: &str, path: &str, approved: bool) -> Task<Message> {
    let approve = hooks(app).jam_approve;
    approve(app, root, run, path, approved)
}
pub fn jam_permissions(app: &mut App, root: &str, mode: &str) -> Task<Message> {
    let set = hooks(app).jam_permissions;
    set(app, root, mode)
}
pub fn jam_chip(app: &App) -> Option<Element<'_, Message>> { (hooks(app).jam_chip)(app) }

pub fn jam_start_config(app: &mut App, root: &str, name: &str, args: BTreeMap<String, String>, replace: bool) -> Result<Task<Message>, String> {
    let start = hooks(app).jam_start_config;
    start(app, root, name, args, replace)
}
pub fn jam_start_source(app: &mut App, root: &str, source: &str, args: BTreeMap<String, String>, paused: bool, replace: bool) -> Result<Task<Message>, String> {
    let start = hooks(app).jam_start_source;
    start(app, root, source, args, paused, replace)
}
pub fn jam_configs(app: &App, root: &str) -> Vec<omgui_jam::graph::ConfigInfo> { (hooks(app).jam_configs)(app, root) }
pub fn jam_save_config(app: &App, root: &str, name: &str, source: &str, global: bool) -> Result<(), String> { (hooks(app).jam_save_config)(app, root, name, source, global) }
pub fn jam_graph_validate(app: &App, root: &str, run: &omgui_jam::run::Run, source: &str) -> Vec<omgui_jam::graph::LoadError> {
    (hooks(app).jam_graph_validate)(app, root, run, source)
}

pub fn changed_chat(app: &mut App, change: &Change) -> Vec<Task<Message>> { let all = hooks(app).changed_chat; fan_out(app, change, all) }
pub fn changed_decisions(app: &mut App, change: &Change) -> Vec<Task<Message>> { let all = hooks(app).changed_decisions; fan_out(app, change, all) }
pub fn changed_appended(app: &mut App, change: &Change) -> Vec<Task<Message>> { let all = hooks(app).changed_appended; fan_out(app, change, all) }
pub fn changed_panels(app: &mut App, change: &Change) -> Vec<Task<Message>> { let all = hooks(app).changed_panels; fan_out(app, change, all) }
pub fn changed(app: &mut App, change: &Change) -> Vec<Task<Message>> { let all = hooks(app).changed; fan_out(app, change, all) }

fn fan_out(app: &mut App, change: &Change, all: &[Changed]) -> Vec<Task<Message>> { all.iter().map(|changed| changed(app, change)).collect() }

pub fn contribute(app: &App, config: &mut SessionConfig, target: &Target<'_>) {
    for contribute in hooks(app).contribute { contribute(app, config, target) }
}

pub fn host_tools(app: &App, base: &SessionConfig, target: &Target<'_>) -> impl Iterator<Item = ToolSpec> {
    hooks(app).host_tools.iter().flat_map(move |tools| tools(app, base, target))
}

pub fn before_send(app: &mut App, session: &SessionId, prompt: &mut Prompt) {
    for before in hooks(app).before_send { before(app, session, prompt) }
}

pub fn contribute_delegated(app: &App, config: &mut SessionConfig, target: &Target<'_>, parent: Option<String>) { (hooks(app).contribute_delegated)(app, config, target, parent) }
pub fn finish_delegation(app: &mut App, id: &str, status: JobStatus, text: String) -> Task<Message> { let f = hooks(app).finish_delegation; f(app, id, status, text) }
pub fn release_delegation_results(app: &mut App, id: &SessionId) -> Task<Message> { let f = hooks(app).release_delegation_results; f(app, id) }
pub fn forget_session(app: &App, id: &str) { (hooks(app).forget_session)(app, id) }
pub fn cancel_delegation(app: &mut App, parent: &str, id: &str) -> Task<Message> { let f = hooks(app).cancel_delegation; f(app, parent, id) }
pub fn detach_delegation(app: &mut App, parent: &str, id: &str) -> Task<Message> { let f = hooks(app).detach_delegation; f(app, parent, id) }
pub fn close_delegations(app: &mut App, id: &str) -> Task<Message> { let f = hooks(app).close_delegations; f(app, id) }
pub fn reserve_delegated_turn(app: &mut App, id: &str) -> Result<(), &'static str> { let f = hooks(app).reserve_delegated_turn; f(app, id) }
pub fn starting_delegation(app: &App, id: &str) -> bool { (hooks(app).starting_delegation)(app, id) }
pub fn is_active_child(app: &App, parent: &str, id: &str) -> bool { (hooks(app).is_active_child)(app, parent, id) }
pub fn answer_card(app: &mut App, session: &SessionId, decision: NodeId, answer: &Answer) -> Option<Result<(), String>> { let f = hooks(app).answer_card; f(app, session, decision, answer) }
pub fn answer_delegated_question(app: &mut App, session: &SessionId, decision: NodeId, answer: &Answer) -> Option<Result<(), String>> { let f = hooks(app).answer_delegated_question; f(app, session, decision, answer) }
pub fn begin_delegated_send(app: &mut App, id: &str) -> Option<DelegatedSend> { let f = hooks(app).begin_delegated_send; f(app, id) }
pub fn opens_current_turn(send: &DelegatedSend, app: &App, id: &str) -> bool { (hooks(app).opens_current_turn)(send, app, id) }
pub fn hosts(app: &App) -> Vec<String> { (hooks(app).hosts)(app) }
pub fn tool_specs(app: &App) -> Vec<ToolSpec> { (hooks(app).tool_specs)(app) }
pub fn sandbox_tool(app: &App) -> ToolInfo { (hooks(app).sandbox_tool)(app) }
pub fn delegation_models(app: &App, harness: &str) -> Vec<String> { (hooks(app).delegation_models)(app, harness) }
pub fn remote_service(app: &App) -> Arc<RemoteService> { (hooks(app).remote_service)(app) }
pub fn omp_tool_names(app: &App) -> Option<Result<Vec<String>, String>> { (hooks(app).omp_tool_names)(app) }
pub fn relist_omp_tools(app: &mut App) -> Task<Message> { let f = hooks(app).relist_omp_tools; f(app) }

pub fn transition_failed(app: &mut App, error: &str) -> bool { let f = hooks(app).transition_failed; f(app, error) }
pub fn in_transition(app: &App) -> bool { (hooks(app).in_transition)(app) }
pub fn session_starting(app: &mut App) -> u64 { let f = hooks(app).session_starting; f(app) }
pub fn current_session_attempt(app: &App, attempt: u64) -> bool { (hooks(app).current_session_attempt)(app, attempt) }
pub fn session_started(app: &mut App, id: &SessionId, commit: impl FnOnce(&mut App) -> (Task<Message>, Result<(), String>) + 'static) -> Task<Message> {
    let f = hooks(app).session_started;
    f(app, id, Box::new(commit))
}
pub fn session_cancelled(app: &mut App) { let f = hooks(app).session_cancelled; f(app) }
pub fn context_changed(app: &mut App) { let f = hooks(app).context_changed; f(app) }

pub fn installation(app: &App, harness: &str) -> Option<(Updater, String)> { (hooks(app).installation)(app, harness) }
pub fn set_model(app: &mut App, model: &str, thinking: Option<&str>) -> Task<Message> { let f = hooks(app).set_model; f(app, model, thinking) }
pub fn model_completions(app: &App) -> Vec<String> { (hooks(app).model_completions)(app) }
pub fn model_chip(app: &App) -> Option<Element<'_, Message>> { (hooks(app).model_chip)(app) }
pub fn effort_chip(app: &App) -> Option<Element<'_, Message>> { (hooks(app).effort_chip)(app) }
pub fn workflow_chip(app: &App) -> Option<Element<'_, Message>> { (hooks(app).workflow_chip)(app) }
pub fn workflow_rules(app: &App) -> Option<Element<'_, Message>> { (hooks(app).workflow_rules)(app) }
pub fn project_chip(app: &App) -> Option<Element<'_, Message>> { (hooks(app).project_chip)(app) }
pub fn fork_remote(app: &mut App, peer: String, session: String) -> Task<Message> { let f = hooks(app).fork_remote; f(app, peer, session) }

pub fn btw_ask(app: &mut App, question: &str) -> Task<Message> { let f = hooks(app).btw_ask; f(app, question) }
pub fn files_paths(app: &App) -> Vec<String> { (hooks(app).files_paths)(app) }
pub fn files_refresh(app: &mut App) -> Task<Message> { let f = hooks(app).files_refresh; f(app) }
pub fn diff_refresh(app: &mut App) -> Task<Message> { let f = hooks(app).diff_refresh; f(app) }
pub fn tree_refresh(app: &mut App) -> Task<Message> { let f = hooks(app).tree_refresh; f(app) }
pub fn tree_turns_read(app: &mut App) -> Task<Message> { let f = hooks(app).tree_turns_read; f(app) }
pub fn subagents_send(app: &mut App, key: &SessionId, prompt: Prompt) -> Task<Message> { let f = hooks(app).subagents_send; f(app, key, prompt) }
pub fn subagents_can_send(app: &App, key: &SessionId) -> Result<(), String> { (hooks(app).subagents_can_send)(app, key) }
pub fn open_mcp_app(app: &mut App, session: SessionId, node: NodeId) -> Task<Message> { let f = hooks(app).open_mcp_app; f(app, session, node) }
pub fn open_ref(app: &mut App, file: FileRef, os: bool) -> Task<Message> { let f = hooks(app).open_ref; f(app, file, os) }
pub fn follow(app: &mut App, cwd: PathBuf) -> Task<Message> { let f = hooks(app).follow; f(app, cwd) }

pub fn answer(app: &mut App, session: SessionId, decision: NodeId, answer: Answer) -> Task<Message> { let f = hooks(app).answer; f(app, session, decision, answer) }
/// The [`Hooks::answered`] reader, for task results mapped once the app is out of reach.
pub fn answered(app: &App) -> fn(&Message) -> Option<&Result<(), String>> { hooks(app).answered }
pub fn decision_open(app: &App, session: &Session, decision: NodeId) -> bool { (hooks(app).decision_open)(session, decision) }
pub fn answer_failed(app: &mut App, session: &str, decision: NodeId, error: Option<String>) { let f = hooks(app).answer_failed; f(app, session, decision, error) }
pub fn card<'a>(app: &'a App, session: &SessionId, node: NodeId) -> Element<'a, Message> { (hooks(app).card)(app, session, node) }

pub fn unsent_prompt(app: &mut App, key: Option<&SessionId>, prompt: Prompt) -> Task<Message> { let f = hooks(app).unsent_prompt; f(app, key, prompt) }
pub fn unsent(app: &mut App, key: Option<&SessionId>, text: &str) -> Task<Message> { let f = hooks(app).unsent; f(app, key, text) }
pub fn release(app: &mut App, id: &SessionId) -> Task<Message> { let f = hooks(app).release; f(app, id) }
pub fn starting(app: &mut App, from_center: bool, has_prompt: bool) { let f = hooks(app).starting; f(app, from_center, has_prompt) }
pub fn started(app: &mut App, id: &SessionId) { let f = hooks(app).started; f(app, id) }
pub fn succeeded(app: &mut App, old: &SessionId, new: Option<&SessionId>) { let f = hooks(app).succeeded; f(app, old, new) }
pub fn start_failed(app: &mut App) { let f = hooks(app).start_failed; f(app) }
pub fn audio_start_failed(app: &mut App, id: &SessionId) { let f = hooks(app).audio_start_failed; f(app, id) }
pub fn pending_center_send(app: &App) -> bool { (hooks(app).pending_center_send)(app) }
pub fn finish_image_delivery(app: &mut App, id: &SessionId) { let f = hooks(app).finish_image_delivery; f(app, id) }
pub fn has_editor_history(app: &App, id: &SessionId) -> bool { (hooks(app).has_editor_history)(app, id) }
pub fn recovered_editor(app: &App, id: &SessionId) -> Option<(String, DraftAttachments)> { (hooks(app).recovered_editor)(app, id) }
pub fn replace_recovered_draft(app: &mut App, id: &SessionId, text: &str, files: DraftAttachments) { let f = hooks(app).replace_recovered_draft; f(app, id, text, files) }
pub fn rewind_draft(app: &mut App, id: &SessionId, text: &str, files: DraftAttachments, submitted: &str) -> Task<Message> { let f = hooks(app).rewind_draft; f(app, id, text, files, submitted) }
pub fn script_prompt(app: &mut App, key: &Option<SessionId>, text: &str) -> Task<Message> { let f = hooks(app).script_prompt; f(app, key, text) }
pub fn script_insert(app: &mut App, key: &Option<SessionId>, text: &str) -> Task<Message> { let f = hooks(app).script_insert; f(app, key, text) }
pub fn draft_text(app: &App, key: Option<&SessionId>) -> String { (hooks(app).draft_text)(app, key) }
pub fn dictation_closing(app: &mut App, harness: &Arc<dyn HarnessSession>) { let f = hooks(app).dictation_closing; f(app, harness) }
pub fn audio_owns(app: &App, harness: &Arc<dyn HarnessSession>) -> bool { (hooks(app).audio_owns)(app, harness) }
/// The [`Hooks::audio_released`] message maker, for tasks that report once the app is out of reach.
pub fn audio_released(app: &App) -> fn(usize, Option<String>) -> Message { hooks(app).audio_released }
pub fn chat_view<'a>(app: &'a App, key: Option<&SessionId>) -> Element<'a, Message> { (hooks(app).chat_view)(app, key) }
#[cfg(windows)]
pub fn open_notification(app: &mut App, session: SessionId) -> Task<Message> { let f = hooks(app).open_notification; f(app, session) }
