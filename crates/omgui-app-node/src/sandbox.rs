//! The Sandbox tile: which sandbox providers this machine can run, their settings, the runs this
//! workspace started, and applying a run's patch to the workspace that produced it.
//!
//! Desktop sessions reach the sandbox only through [`contribute`], which attaches a native
//! `sandbox_task` tool to an OMP launch the user's own Full access already covers; no other
//! harness implements the sandbox-only worker launch. The renderer configures provider inputs
//! but cannot start a worker. It reads runs by opaque id and asks the host to apply a retained
//! patch after a native confirmation.
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::{Arc, LazyLock, Mutex};

use napi::{Error, Result, Status};
use napi_derive::napi;
use omgui_app::{Application, CloseRegistration};
use omgui_bus::SessionWriter;
use omgui_contracts_harness::{HarnessSession, SessionConfig};
use omgui_core::{Dom, Node, SessionMode, attr};
use omgui_sandbox::isolation::apply_patch_verified;
use omgui_sandbox::{Admission, Approvals, Availability, CallCtx, Cancel, CancelTrigger, Observer, OpenJournal, ProviderStatus, RunEntry, RunLog, RunState, SandboxEvent, SandboxKind, SandboxService, TOOL};
use omgui_settings::app::{ConfigStore, SandboxSettings};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error as AppError, Result as AppResult, fail};
use serde::{Deserialize, Serialize};

use crate::operation_error;
use crate::preferences;
use crate::runtime::{Lease, blocking};
use crate::tools::{ProviderRow, provider_row};

const MAX_SSH_HOSTS: usize = 64;
/// Runs the tile keeps in process; the tile is a view of this workspace's recent sandbox work,
/// not durable history. A running run is never pruned.
const MAX_RUNS: usize = 64;
const MAX_FILES: usize = 256;
const MAX_MESSAGE: usize = 32 * 1024;
const MAX_PATCH: usize = 1024 * 1024;

/// The providers a desktop session may use. SSH and peer runs need audited host access and a
/// peer grant this app doesn't mediate.
const DESKTOP_KINDS: [SandboxKind; 4] = [SandboxKind::Local, SandboxKind::Docker, SandboxKind::Firecracker, SandboxKind::Vm];

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct SettingsView<'a> {
    docker_image: &'a str,
    docker_network: bool,
    firecracker_kernel: &'a Path,
    firecracker_rootfs: &'a Path,
    vm_disk: &'a Path,
    vm_kernel: &'a Path,
    ssh_hosts: &'a [String],
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct Snapshot<'a> {
    settings: SettingsView<'a>,
    revision: String,
    default_image: String,
    isolation_backend: &'static str,
    statuses: Vec<ProviderRow>,
    runs: &'a [RunRow],
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Edit {
    docker_image: String,
    docker_network: bool,
    firecracker_kernel: String,
    firecracker_rootfs: String,
    vm_disk: String,
    vm_kernel: String,
    ssh_hosts: Vec<String>,
}

fn plain(value: &str) -> bool {
    !value.is_empty() && value.len() <= 255 && !value.starts_with('-') && !value.chars().any(|c| c.is_control() || c.is_whitespace())
}

fn guest_path(value: String) -> std::result::Result<Option<PathBuf>, &'static str> {
    if value.is_empty() { return Ok(None); }
    if value.len() > 4096 || value.chars().any(char::is_control) || !Path::new(&value).is_absolute() {
        return Err("Guest file paths must be absolute and contain no control characters");
    }
    Ok(Some(PathBuf::from(value)))
}

fn apply(edit: Edit) -> std::result::Result<SandboxSettings, &'static str> {
    let image = edit.docker_image.trim();
    if !image.is_empty() && !plain(image) { return Err("The image must be one name without spaces"); }
    if edit.ssh_hosts.len() > MAX_SSH_HOSTS || !edit.ssh_hosts.iter().all(|host| plain(host)) { return Err("Each SSH host must be one alias without spaces"); }
    Ok(SandboxSettings {
        docker_image: if image.is_empty() { SandboxSettings::default().docker_image } else { image.to_owned() },
        docker_network: edit.docker_network,
        ssh_hosts: edit.ssh_hosts,
        firecracker_kernel: guest_path(edit.firecracker_kernel)?,
        firecracker_rootfs: guest_path(edit.firecracker_rootfs)?,
        vm_disk: guest_path(edit.vm_disk)?,
        vm_kernel: guest_path(edit.vm_kernel)?,
    })
}

async fn probe(config: SandboxSettings) -> Vec<omgui_sandbox::ProviderStatus> {
    // Probing needs no session journal; only a run creates one.
    let journal: OpenJournal = Arc::new(|_: &str| Err(AppError::new(Errc::Unsupported, "sandbox runs aren't available here")));
    SandboxService::new(config, journal).probe().await
}

fn load(lease: &Lease) -> Result<SandboxSettings> {
    ConfigStore::in_dir(lease.data_dir()).load().map(|config| config.sandbox).map_err(|e| operation_error("Read sandbox settings", e))
}

// ---- Providers ----

/// Report the providers this app cannot enforce as unavailable, with the reason, rather than
/// letting the tile advertise a run the desktop would refuse to start.
fn desktop_status(mut status: ProviderStatus) -> ProviderStatus {
    let reason = match status.kind {
        SandboxKind::Local | SandboxKind::Docker | SandboxKind::Firecracker | SandboxKind::Vm => None,
        SandboxKind::Ssh => Some("Desktop sessions don't run sandbox workers over SSH: their commands can't be reviewed or audited here."),
        SandboxKind::Peer => Some("Peer sandbox runs need a peer grant and the peer service, which desktop sessions don't start."),
    };
    if let Some(reason) = reason {
        status.availability = Availability::Unavailable;
        status.detail = reason.to_owned();
    }
    status
}

fn visible(statuses: Vec<ProviderStatus>) -> Vec<ProviderStatus> { statuses.into_iter().map(desktop_status).collect() }

// ---- Run board ----

/// Runs started by this workspace's sessions. Provider events are recorded here in process so a
/// result is retained even when no tile is open, and every retained journal is released when its
/// run ends.
#[derive(Default)]
struct Board {
    runs: Mutex<RunLog>,
    writers: Mutex<HashMap<String, Arc<SessionWriter>>>,
    applying: Mutex<Option<u64>>,
    /// Wakes a close hook that is waiting for this session's runs to finish.
    settled: tokio::sync::Notify,
    /// Kept here, not with the tool spec, so the hook outlives a harness that discards its copy.
    closers: Mutex<HashMap<String, CloseRegistration>>,
}

static BOARDS: LazyLock<Mutex<HashMap<PathBuf, Arc<Board>>>> = LazyLock::new(Mutex::default);

fn board(data_dir: &Path) -> Arc<Board> {
    Arc::clone(BOARDS.locked().entry(data_dir.to_path_buf()).or_default())
}

impl Board {
    fn record(&self, event: SandboxEvent) {
        {
            let mut runs = self.runs.locked();
            runs.record(event);
            runs.prune(MAX_RUNS);
        }
        self.settled.notify_waiters();
    }

    /// Cancel the session's runs and wait until each has stopped its worker and provider.
    ///
    /// The close hook runs before the session's binding is shut down, so a harness that
    /// dispatched `sandbox_task` in a detached task is still alive to notice the cancellation.
    fn follow(self: &Arc<Self>, app: &Application, session: &str, cancel: CancelTrigger) {
        let board = Arc::downgrade(self);
        let parent = session.to_owned();
        let key = parent.clone();
        let hook: omgui_app::CloseHook = Arc::new(move || {
            let board = board.clone();
            let parent = parent.clone();
            let cancel = cancel.clone();
            Box::pin(async move {
                cancel.cancel();
                if let Some(board) = board.upgrade() { board.idle(&parent).await; }
            })
        });
        self.closers.locked().insert(key, app.on_close(session, hook));
    }

    /// Wait until no run recorded for this parent is still running.
    async fn idle(&self, parent: &str) {
        loop {
            // Register before reading, so a run that ends in between still wakes this loop.
            let settled = self.settled.notified();
            let running = self.runs.locked().entries().iter()
                .any(|entry| entry.run.parent == parent && entry.state == RunState::Running);
            if !running { return }
            settled.await;
        }
    }

    fn rows(&self) -> Vec<RunRow> { self.runs.locked().entries().iter().rev().map(RunRow::of).collect() }

    fn parent(&self, run: u64) -> Option<String> { self.runs.locked().get(run).map(|entry| entry.run.parent.clone()) }

    fn detail(&self, run: u64) -> AppResult<RunDetail> {
        let runs = self.runs.locked();
        let entry = runs.get(run).ok_or_else(|| AppError::new(Errc::NotFound, "That sandbox run is no longer here"))?;
        Ok(RunDetail::of(entry))
    }

    /// Claim the one apply in flight; a second apply is refused rather than raced.
    fn claim(&self, run: u64) -> AppResult<Applying<'_>> {
        let mut applying = self.applying.locked();
        if applying.is_some() { return fail(Errc::Busy, "another sandbox patch is being applied") }
        if self.runs.locked().get(run).is_none_or(|entry| entry.pending_patch().is_none()) {
            return fail(Errc::Conflict, "this run has no patch left to apply");
        }
        *applying = Some(run);
        Ok(Applying { board: self })
    }
}

struct Applying<'a> { board: &'a Board }

impl Drop for Applying<'_> {
    fn drop(&mut self) { *self.board.applying.locked() = None; }
}

fn kind_id(kind: SandboxKind) -> &'static str {
    match kind {
        SandboxKind::Local => "local",
        SandboxKind::Docker => "docker",
        SandboxKind::Firecracker => "firecracker",
        SandboxKind::Vm => "vm",
        SandboxKind::Ssh => "ssh",
        SandboxKind::Peer => "peer",
    }
}

fn kind_label(kind: SandboxKind) -> &'static str {
    match kind {
        SandboxKind::Local => "Local",
        SandboxKind::Docker => "Docker",
        SandboxKind::Firecracker => "Firecracker",
        SandboxKind::Vm => "QEMU",
        SandboxKind::Ssh => "SSH host",
        SandboxKind::Peer => "Peer",
    }
}

fn state_id(state: &RunState) -> &'static str {
    match state {
        RunState::Running => "running",
        RunState::Finished { .. } => "finished",
        RunState::Failed(_) => "failed",
    }
}

/// Keep a display value inside its budget without splitting a character.
fn clip(text: &str, max: usize) -> (String, bool) {
    if text.len() <= max { return (text.to_owned(), false) }
    let mut end = max;
    while end > 0 && !text.is_char_boundary(end) { end -= 1 }
    (text[..end].to_owned(), true)
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct RunRow {
    run: u64,
    parent: String,
    worker: String,
    kind: &'static str,
    label: &'static str,
    task: String,
    isolated: bool,
    workspace: String,
    state: &'static str,
    error: Option<String>,
    files: usize,
    added: usize,
    removed: usize,
    pending: bool,
    applied: bool,
}

impl RunRow {
    fn of(entry: &RunEntry) -> Self {
        let run = &entry.run;
        let (files, added, removed, applied, error) = match &entry.state {
            RunState::Running => (0, 0, 0, false, None),
            RunState::Failed(error) => (0, 0, 0, false, Some(clip(error, 2048).0)),
            RunState::Finished { files, applied, .. } => {
                (files.len(), files.iter().map(|file| file.added).sum(), files.iter().map(|file| file.removed).sum(), *applied, None)
            }
        };
        Self {
            run: run.run, parent: run.parent.clone(), worker: run.worker.clone(), kind: kind_id(run.kind), label: kind_label(run.kind),
            task: omgui_util::text::first_line(&run.task, 200), isolated: run.isolated, workspace: run.workspace.display().to_string(),
            state: state_id(&entry.state), error, files, added, removed, pending: entry.pending_patch().is_some(), applied,
        }
    }
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct FileRow { path: String, added: usize, removed: usize, binary: bool }

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct RunDetail {
    run: u64,
    parent: String,
    worker: String,
    kind: &'static str,
    label: &'static str,
    task: String,
    isolated: bool,
    workspace: String,
    state: &'static str,
    error: Option<String>,
    final_message: Option<String>,
    files: Vec<FileRow>,
    files_total: usize,
    patch: Option<String>,
    patch_truncated: bool,
    pending: bool,
    applied: bool,
}

impl RunDetail {
    fn of(entry: &RunEntry) -> Self {
        let run = &entry.run;
        let mut detail = Self {
            run: run.run, parent: run.parent.clone(), worker: run.worker.clone(), kind: kind_id(run.kind), label: kind_label(run.kind),
            task: clip(&run.task, MAX_MESSAGE).0, isolated: run.isolated, workspace: run.workspace.display().to_string(),
            state: state_id(&entry.state), error: None, final_message: None, files: Vec::new(), files_total: 0,
            patch: None, patch_truncated: false, pending: entry.pending_patch().is_some(), applied: false,
        };
        match &entry.state {
            RunState::Running => {}
            RunState::Failed(error) => detail.error = Some(clip(error, MAX_MESSAGE).0),
            RunState::Finished { final_message, patch, files, applied } => {
                detail.applied = *applied;
                detail.final_message = final_message.as_deref().map(|message| clip(message, MAX_MESSAGE).0);
                detail.files_total = files.len();
                detail.files = files.iter().take(MAX_FILES).map(|file| FileRow {
                    path: file.path.clone(), added: file.added, removed: file.removed, binary: file.binary,
                }).collect();
                if let Some(patch) = patch {
                    let (shown, truncated) = clip(patch, MAX_PATCH);
                    detail.patch = Some(shown);
                    detail.patch_truncated = truncated;
                }
            }
        }
        detail
    }
}

// ---- Admission ----

/// A native sink and a real workspace journal for the sandbox service.
fn service(app: &Application, board: Arc<Board>, settings: SandboxSettings) -> SandboxService {
    let library = Arc::clone(app.library());
    let journal: OpenJournal = {
        let (library, board) = (Arc::clone(&library), Arc::clone(&board));
        Arc::new(move |id: &str| {
            let live = library.create(id)?;
            board.writers.locked().insert(id.to_owned(), Arc::clone(&live.writer));
            Ok(live.writer)
        })
    };
    let observer: Observer = {
        let (library, board) = (Arc::clone(&library), Arc::clone(&board));
        Arc::new(move |event: SandboxEvent| {
            let terminal = match &event {
                SandboxEvent::Started(_) => None,
                SandboxEvent::Finished { run, .. } | SandboxEvent::Failed { run, .. } => Some(*run),
            };
            board.record(event);
            let Some(worker) = terminal.and_then(|run| board.runs.locked().get(run).map(|entry| entry.run.worker.clone())) else { return };
            let writer = board.writers.locked().remove(&worker);
            // Only close the journal this run created, and only while it is still that writer.
            if let Some(writer) = writer && library.live(&worker).is_some_and(|live| Arc::ptr_eq(&live.writer, &writer)) {
                let _ = library.close(&worker);
            }
        })
    };
    SandboxService::new(settings, journal).with_observer(observer)
}

/// Modes in which the harness runs a worker's host tools without asking. The desktop cannot host
/// a worker's own approval cards, so any other mode would leave its approvals unhonored; harnesses
/// that cannot carry host tools never reach this check. Only OMP implements the sandbox-only launch
/// that keeps a worker's outer harness away from host tools, extensions, MCP and tool settings.
fn full_access(harness: &str, mode: Option<&str>) -> bool {
    matches!((harness, mode), ("omp", Some("yolo")))
}

/// Whether a journal root belongs to something the user runs directly: not a delegation, not a
/// child, and not Plan mode.
fn blocked_root(root: &Node) -> bool {
    root.attr(attr::DELEGATED_ACCESS).is_some()
        || root.attr(attr::PARENT_CALL).is_some()
        || (root.attr(attr::PARENT_SESSION).is_some() && root.attr(attr::FORKED_AT).is_none())
        || root.str_attr(attr::MODE).is_some_and(|mode| mode != "normal")
}

fn deny<T>(message: impl Into<String>) -> AppResult<T> { Err(AppError::new(Errc::PermissionDenied, message)) }

/// Rechecks, on every tool call, that the caller is still the live local session that was admitted.
struct Guard {
    app: Application,
    board: Arc<Board>,
    session: String,
    harness: String,
    cwd: PathBuf,
    project: Option<String>,
    settings: SandboxSettings,
    /// The binding this admission belongs to; a rebind invalidates it.
    binding: Mutex<Option<Arc<dyn HarnessSession>>>,
    cancel: CancelTrigger,
    registered: Mutex<bool>,
}

impl Guard {
    fn check(&self, ctx: &CallCtx) -> AppResult<()> {
        if ctx.session_id != self.session || ctx.parent.is_some() {
            return deny("sandbox_task belongs to the session that was admitted");
        }
        let Some(running) = self.app.binding(&self.session) else {
            return deny("this session is no longer running, so it can't start a sandbox");
        };
        {
            let mut binding = self.binding.locked();
            match &*binding {
                Some(expected) if !Arc::ptr_eq(expected, &running) => {
                    return deny("the session rebound, so the sandbox admission is stale");
                }
                Some(_) => {}
                None => *binding = Some(Arc::clone(&running)),
            }
        }
        let dom = self.app.snapshot(&self.session)?;
        let root = dom.root().ok_or_else(|| AppError::new(Errc::NotFound, "the session has no journal"))?;
        if root.str_attr(attr::ID) != Some(self.session.as_str()) || root.str_attr(attr::NODE) != Some(self.app.node()) {
            return deny("only a session on this device can start a sandbox");
        }
        if root.str_attr(attr::HARNESS) != Some(self.harness.as_str()) || running.harness() != self.harness.as_str() {
            return deny("the session's harness changed, so the sandbox admission is stale");
        }
        if blocked_root(root) {
            return deny("delegated, child and plan sessions can't start a sandbox worker");
        }
        let recorded = root.str_attr(attr::CWD).map(PathBuf::from)
            .ok_or_else(|| AppError::new(Errc::NotFound, "the session has no workspace"))?;
        if omgui_util::fs::canonicalize(&recorded).ok().as_deref() != Some(self.cwd.as_path()) {
            return deny("the session's workspace changed, so the sandbox admission is stale");
        }
        // Compare both ways: gaining or losing a project invalidates the admission, not only a
        // change between two named projects.
        if root.str_attr(attr::PROJECT) != self.project.as_deref() {
            return deny("the session's project changed, so the sandbox admission is stale");
        }
        let mode = running.effective_approval_mode();
        if !full_access(&self.harness, mode.as_deref()) {
            let current = mode.unwrap_or_else(|| "its default mode".to_owned());
            return deny(format!(
                "sandbox workers need omp Full access; this session is in {current}"
            ));
        }
        let current = self.app.config().load()?;
        if current.sandbox != self.settings {
            return deny("sandbox settings changed; reconnect the session to use them");
        }
        if current.projects.get(self.project.as_deref().unwrap_or_default()).is_some_and(|tools| tools.disabled_tools.contains(TOOL)) {
            return deny("sandbox_task is disabled for this project");
        }
        self.follow(&running)?;
        Ok(())
    }

    /// Install the close hook that cancels this binding's runs, once.
    ///
    /// The hook must be registered before the final binding check, because a close that has
    /// already begun leaves no live binding for the check to accept.
    fn follow(&self, running: &Arc<dyn HarnessSession>) -> AppResult<()> {
        let mut registered = self.registered.locked();
        if !*registered {
            self.board.follow(&self.app, &self.session, self.cancel.clone());
            *registered = true;
        }
        drop(registered);
        if self.app.binding(&self.session).is_none_or(|current| !Arc::ptr_eq(&current, running)) {
            return deny("the session closed or rebound before its sandbox started");
        }
        Ok(())
    }
}

/// Attach `sandbox_task` to a desktop launch that may carry it.
///
/// Integration point: inside `updates::launch`'s `run` closure, after the managed executable has
/// been resolved into `config.executable` and immediately before `Application::start(harness,
/// config)` or `Application::resume(id, config)`. Pass `None` for a start and `Some(id)` for a
/// resume, because the reconnect path builds an empty config and only knows the id.
///
/// It is a no-op unless the launch is a local, top-level session whose effective approval mode
/// already runs tools without asking. It never widens that policy: the worker's own approvals are
/// refused rather than answered, and a run's options are ignored in favour of the saved settings.
pub(crate) async fn contribute(app: &Application, harness: &str, session: Option<&str>, config: &mut SessionConfig) {
    config.host_tools.retain(|tool| tool.name != TOOL);
    if config.disabled_tools.iter().any(|name| name == TOOL) { return }
    let session_id = session.map_or_else(|| config.session_id.clone(), str::to_owned);
    if session_id.is_empty() || (!config.session_id.is_empty() && config.session_id != session_id) { return }
    config.session_id.clone_from(&session_id);
    if config.delegated_access.is_some() { return }
    let Some(adapter) = app.adapter(harness) else { return };
    // Only a harness whose worker launch is sandbox-only may carry this tool; anything else
    // would run the worker's outer harness with the parent's full access.
    let capabilities = adapter.capabilities();
    if !capabilities.host_tools || !capabilities.sandbox_only { return }
    let dom = app.snapshot(&session_id).ok();
    if dom.as_deref().and_then(Dom::root).is_some_and(blocked_root) { return }
    let resolved = app.session_config(harness, config.clone(), dom.as_deref());
    if resolved.delegated_access.is_some() || resolved.mode == Some(SessionMode::Plan) { return }
    if !full_access(harness, resolved.approval_mode.as_deref()) { return }
    // A role the parent resolves at launch can't be resolved for the worker, which starts directly
    // on the adapter; refuse rather than launch a worker without a model.
    if resolved.model.is_none() && resolved.model_role.is_some() { return }
    let Ok(cwd) = omgui_util::fs::canonicalize(&resolved.cwd) else { return };
    if !cwd.is_dir() { return }
    // The run records this canonical workspace, so an apply can prove it is still the same folder.
    let mut resolved = resolved;
    resolved.cwd = cwd.clone();
    let Ok(saved) = app.config().load() else { return };
    let board = board(app.data_dir());
    let service = service(app, Arc::clone(&board), saved.sandbox.clone());
    // This is the same set of prerequisite checks used by the tile. Do not use its cache:
    // showing a provider in a tool's schema must not depend on someone having opened the tile.
    let ready: Vec<_> = service.probe().await.into_iter()
        .filter(|status| DESKTOP_KINDS.contains(&status.kind) && status.availability == Availability::Ready)
        .map(|status| status.kind)
        .collect();
    if ready.is_empty() { return }
    let (cancel, trigger) = Cancel::pair();
    let guard = Guard {
        app: app.clone(), board, session: session_id, harness: harness.to_owned(), cwd, project: resolved.project.clone(),
        settings: saved.sandbox,
        binding: Mutex::default(), cancel: trigger, registered: Mutex::default(),
    };
    let admission = Admission {
        kinds: Some(ready),
        lock_options: true,
        approvals: Approvals::Deny,
        check: Some(Arc::new(move |ctx: &CallCtx| guard.check(ctx))),
        cancel: Some(cancel),
    };
    if let Some(spec) = service.host_tool_admitted(adapter, &resolved, admission) {
        config.host_tools.push(spec);
    }
}

// ---- Apply ----

/// Apply a retained patch to the workspace that produced it. The run's recorded, canonical
/// workspace is the authority; the renderer only supplies an id.
fn apply_run(board: &Board, run: u64, parent_cwd: Option<&Path>) -> AppResult<()> {
    let _claim = board.claim(run)?;
    let (patch, workspace, identity) = {
        let runs = board.runs.locked();
        let entry = runs.get(run).ok_or_else(|| AppError::new(Errc::NotFound, "that sandbox run is no longer here"))?;
        let patch = entry.pending_patch()
            .ok_or_else(|| AppError::new(Errc::Conflict, "this run has no patch left to apply"))?.to_owned();
        (patch, entry.run.workspace.clone(), entry.run.identity.clone())
    };
    let current = omgui_util::fs::canonicalize(&workspace)
        .map_err(|e| AppError::new(Errc::Io, format!("the sandbox workspace is gone: {e}")))?;
    if current != workspace { return deny("the sandbox workspace changed since the run") }
    if !current.is_dir() { return deny("the sandbox workspace is not a folder") }
    if parent_cwd.is_some_and(|cwd| omgui_util::fs::canonicalize(cwd).ok().as_deref() != Some(current.as_path())) {
        return deny("the session that produced this patch now uses another workspace");
    }
    // The path alone can't tell the recorded checkout from a different one that replaced it, so
    // the run keeps the original Git root and filesystem identity and the apply rechecks both.
    let identity = identity.ok_or_else(|| AppError::new(Errc::Conflict, "this run recorded no checkout identity, so its patch can't be applied"))?;
    apply_patch_verified(&identity, patch.as_bytes())?;
    board.runs.locked().mark_applied(run);
    Ok(())
}

// The reviewed unit is the entire combination of guest files, image and permissions.
// Provider availability, run history and unrelated config edits don't invalidate it.
fn revision(settings: &SandboxSettings) -> Result<String> {
    let json = serde_json::to_string(settings).map_err(|e| operation_error("Serialize sandbox settings", e))?;
    Ok(preferences::digest(&json))
}

fn snapshot(settings: &SandboxSettings, statuses: &[ProviderStatus], runs: &[RunRow]) -> Result<String> {
    let view = Snapshot {
        settings: SettingsView {
            docker_image: &settings.docker_image,
            docker_network: settings.docker_network,
            firecracker_kernel: settings.firecracker_kernel.as_deref().unwrap_or_else(|| Path::new("")),
            firecracker_rootfs: settings.firecracker_rootfs.as_deref().unwrap_or_else(|| Path::new("")),
            vm_disk: settings.vm_disk.as_deref().unwrap_or_else(|| Path::new("")),
            vm_kernel: settings.vm_kernel.as_deref().unwrap_or_else(|| Path::new("")),
            ssh_hosts: &settings.ssh_hosts,
        },
        revision: revision(settings)?,
        default_image: SandboxSettings::default().docker_image,
        isolation_backend: omgui_sandbox::isolation::backend_name(),
        statuses: statuses.iter().map(provider_row).collect(),
        runs,
    };
    serde_json::to_string(&view).map_err(|e| operation_error("Serialize sandbox", e))
}

/// The saved settings, provider availability and recent runs; providers are rechecked when
/// `recheck` is set or never checked.
#[napi]
pub(crate) async fn sandbox_snapshot(data_dir: String, recheck: bool) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    let data = lease.data_dir().to_path_buf();
    let (lease, settings) = blocking(move || { let settings = load(&lease)?; Ok((lease, settings)) }).await?;
    drop(lease);
    let statuses = match (!recheck).then(|| runtime.sandbox_statuses(&settings)).flatten() {
        Some(statuses) => statuses,
        None => {
            let statuses = visible(probe(settings.clone()).await);
            runtime.set_sandbox_statuses(settings.clone(), statuses.clone());
            statuses
        }
    };
    snapshot(&settings, &statuses, &board(&data).rows())
}

#[napi]
pub(crate) async fn sandbox_save(data_dir: String, edit: String, expected: String) -> Result<()> {
    if edit.len() > 64 * 1024 { return Err(Error::new(Status::InvalidArg, "Sandbox settings are too large")); }
    let edit: Edit = serde_json::from_str(&edit).map_err(|e| Error::new(Status::InvalidArg, format!("Invalid sandbox settings: {e}")))?;
    let lease = Lease::acquire(data_dir).await?;
    blocking(move || preferences::with_config_edit(|| {
        let store = preferences::store(lease.data_dir())?;
        let mut snapshot = omgui_util::fs::Snapshot::load(store.path()).map_err(|e| operation_error("Read app config", e))?;
        let mut config = match snapshot.contents() {
            Some(bytes) => ConfigStore::decode(bytes).map_err(|e| operation_error("Read app config", e))?,
            None => Default::default(),
        };
        if revision(&config.sandbox)? != expected {
            return Err(Error::from_reason("Sandbox settings changed. Discard changes and review the latest settings before saving."));
        }
        let proposed = apply(edit).map_err(|message| Error::new(Status::InvalidArg, message))?;
        let old = std::mem::replace(&mut config.sandbox, proposed);
        config.validate().map_err(|e| operation_error("Save app config", e))?;
        let new = &config.sandbox;
        if old == *new { return Ok(()); }
        let mut fields = toml_edit::ser::to_document(new).map_err(|e| operation_error("Encode sandbox settings", e))?;
        let changes: [(&[&str], bool); 7] = [
            (&["sandbox", "docker_image"], old.docker_image != new.docker_image),
            (&["sandbox", "docker_network"], old.docker_network != new.docker_network),
            (&["sandbox", "firecracker_kernel"], old.firecracker_kernel != new.firecracker_kernel),
            (&["sandbox", "firecracker_rootfs"], old.firecracker_rootfs != new.firecracker_rootfs),
            (&["sandbox", "vm_disk"], old.vm_disk != new.vm_disk),
            (&["sandbox", "vm_kernel"], old.vm_kernel != new.vm_kernel),
            (&["sandbox", "ssh_hosts"], old.ssh_hosts != new.ssh_hosts),
        ];
        preferences::write_settings(&mut snapshot, changes.into_iter().filter(|(_, changed)| *changed)
            .map(|(path, _)| (path, fields.remove(path[1]))))
    })).await
}

/// The result of one run, read on demand so a snapshot never carries patches or transcripts.
#[napi]
pub(crate) async fn sandbox_run_detail(data_dir: String, run: u32) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let data = lease.data_dir().to_path_buf();
    drop(lease);
    let detail = board(&data).detail(u64::from(run)).map_err(|e| operation_error("Read sandbox run", e))?;
    serde_json::to_string(&detail).map_err(|e| operation_error("Serialize sandbox run", e))
}

/// Apply a run's retained patch after the host has shown the user the reviewed change.
#[napi]
pub(crate) async fn sandbox_run_apply(data_dir: String, run: u32) -> Result<()> {
    let lease = Lease::acquire(data_dir).await?;
    let app = lease.load().await?.clone();
    let data = lease.data_dir().to_path_buf();
    drop(lease);
    let board = board(&data);
    let parent = board.parent(u64::from(run));
    let parent_cwd = parent.and_then(|parent| {
        app.snapshot(&parent).ok().and_then(|dom| dom.root()?.str_attr(attr::CWD).map(PathBuf::from))
    });
    blocking(move || apply_run(&board, u64::from(run), parent_cwd.as_deref()).map_err(|e| operation_error("Apply the sandbox patch", e))).await?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::runtime::test_host::{install_local, response, with_workspace};
    use omgui_bus::{Authorize, JournalOptions, NodeKey, SessionId, Store};
    use omgui_contracts_harness::{Answer, Prompt, SessionState};
    use omgui_core::{Dom, Draft, ElementKind, NodeId, PatchSink, Value};
    use omgui_sandbox::isolation::CheckoutIdentity;
    use omgui_session::library::Library;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::time::Duration;

    fn edit(image: &str, hosts: &[&str]) -> Edit {
        Edit {
            docker_image: image.into(), docker_network: true, ssh_hosts: hosts.iter().map(|host| (*host).to_owned()).collect(),
            firecracker_kernel: String::new(), firecracker_rootfs: String::new(), vm_disk: String::new(), vm_kernel: String::new(),
        }
    }

    #[test]
    fn guest_paths_round_trip_and_can_be_cleared() {
        let dir = tempfile::tempdir().unwrap();
        let disk = dir.path().join("guest disk.raw");
        let mut changes = edit("  ", &["build"]);
        changes.vm_disk = disk.to_str().unwrap().to_owned();
        let saved = apply(changes).unwrap();
        assert_eq!(saved.docker_image, SandboxSettings::default().docker_image);
        assert_eq!(saved.vm_disk.as_deref(), Some(disk.as_path()));
        let view: serde_json::Value = serde_json::from_str(&snapshot(&saved, &[], &[]).unwrap()).unwrap();
        assert_eq!(view["settings"]["vmDisk"].as_str(), disk.to_str());
        assert_eq!(view["settings"]["vmKernel"], "");
        assert!(apply(edit("", &[])).unwrap().vm_disk.is_none());
        assert!(saved.docker_network);
        assert_eq!(saved.ssh_hosts, ["build"]);
    }

    #[test]
    fn options_and_spaces_are_refused() {
        assert!(apply(edit("--privileged", &[])).is_err());
        assert!(apply(edit("debian stable", &[])).is_err());
        assert!(apply(edit("debian", &["-oProxyCommand=x"])).is_err());
        assert!(apply(edit("debian", &[""])).is_err());
        let mut changes = edit("", &[]);
        changes.firecracker_rootfs = "relative/guest.img".into();
        assert!(apply(changes).is_err());
    }

    #[test]
    fn only_explicit_full_access_modes_may_run_a_worker() {
        assert!(full_access("omp", Some("yolo")));
        for (harness, mode) in [
            ("omp", "always-ask"), ("omp", "write"), ("antigravity", "auto"), ("antigravity", "accept-edits"),
            ("claude-code", "bypassPermissions"), ("claude-code", "acceptEdits"), ("claude-code", "default"),
            ("codex", "yolo"), ("omp", ""),
        ] {
            assert!(!full_access(harness, Some(mode)), "{harness} {mode} must not run a worker");
        }
        assert!(!full_access("omp", None));
    }

    #[test]
    fn providers_the_desktop_cannot_enforce_say_why() {
        let ready = |kind| ProviderStatus { kind, availability: Availability::Ready, detail: "ready".into() };
        assert_eq!(desktop_status(ready(SandboxKind::Local)).availability, Availability::Ready);
        assert_eq!(desktop_status(ready(SandboxKind::Docker)).availability, Availability::Ready);
        assert_eq!(desktop_status(ready(SandboxKind::Firecracker)).availability, Availability::Ready);
        assert_eq!(desktop_status(ready(SandboxKind::Vm)).availability, Availability::Ready);
        for (kind, needle) in [
            (SandboxKind::Ssh, "SSH"), (SandboxKind::Peer, "peer grant"),
        ] {
            let status = desktop_status(ready(kind));
            assert_eq!(status.availability, Availability::Unavailable, "{kind}");
            assert!(status.detail.contains(needle), "{kind}: {}", status.detail);
            assert!(!DESKTOP_KINDS.contains(&kind));
        }
    }

    fn started(run: u64, workspace: PathBuf) -> SandboxEvent { started_at(run, workspace, None) }

    fn started_at(run: u64, workspace: PathBuf, identity: Option<CheckoutIdentity>) -> SandboxEvent {
        SandboxEvent::Started(omgui_sandbox::SandboxRun {
            run, parent: "parent".into(), worker: format!("parent-sandbox-{run}"), kind: SandboxKind::Local,
            task: "fix the tests".into(), isolated: true, workspace, identity,
        })
    }

    fn finished(run: u64, patch: Option<&str>) -> SandboxEvent {
        SandboxEvent::Finished { run, final_message: Some("done".into()), patch: patch.map(str::to_owned) }
    }

    #[test]
    fn runs_are_bounded_and_keep_the_running_ones() {
        let board = Board::default();
        board.record(started(1, PathBuf::from("/work")));
        for run in 2..=(MAX_RUNS as u64 + 10) {
            board.record(started(run, PathBuf::from("/work")));
            board.record(finished(run, None));
        }
        let rows = board.rows();
        assert!(rows.len() <= MAX_RUNS, "{}", rows.len());
        assert!(rows.iter().any(|row| row.run == 1 && row.state == "running"));
        assert_eq!(rows.first().map(|row| row.run), Some(MAX_RUNS as u64 + 10));
    }

    #[tokio::test]
    async fn the_tile_reviews_a_patch_on_demand_and_keeps_it_after_a_refused_apply() {
        with_workspace(async |dir| {
            install_local(dir, &omgui_trust::NodeIdentity::generate().unwrap()).await;
            let lease = Lease::acquire(dir.into()).await.unwrap();
            // Reuse a completed availability check instead of probing the machine.
            lease.tools().set_sandbox_statuses(load(&lease).unwrap(), Vec::new());
            let runs = board(lease.data_dir());
            runs.record(started(7, lease.data_dir().join("removed-checkout")));
            runs.record(finished(7, Some("diff --git a/a.txt b/a.txt\n--- a/a.txt\n+++ b/a.txt\n@@ -1 +1 @@\n-old\n+new\n")));

            let view = response(sandbox_snapshot(dir.into(), false).await);
            let row = &view["runs"][0];
            assert_eq!(row["run"], 7);
            assert_eq!(row["state"], "finished");
            assert_eq!(row["pending"], true);
            assert_eq!(row["files"], 1);
            assert_eq!(row["added"], 1);
            assert_eq!(row["removed"], 1);
            assert!(row.get("patch").is_none() && row.get("finalMessage").is_none());

            let error = sandbox_run_apply(dir.into(), 7).await.unwrap_err();
            assert!(error.reason.contains("workspace is gone"));
            let detail = response(sandbox_run_detail(dir.into(), 7).await);
            assert_eq!(detail["pending"], true);
            assert_eq!(detail["applied"], false);
            assert!(detail["patch"].as_str().unwrap().contains("+new"));
            assert_eq!(detail["files"][0]["path"], "a.txt");
            assert_eq!(detail["finalMessage"], "done");

            let mut edit = view["settings"].clone();
            edit["dockerImage"] = "new-image".into();
            edit["vmDisk"] = "relative/disk".into();
            let error = sandbox_save(dir.into(), edit.to_string(), view["revision"].as_str().unwrap().into()).await.unwrap_err();
            assert_eq!(error.status, Status::InvalidArg);
            assert!(error.reason.contains("absolute"));
            assert_eq!(view["settings"]["dockerImage"], load(&lease).unwrap().docker_image);
            BOARDS.locked().remove(lease.data_dir());
        }).await;
    }

    #[tokio::test]
    async fn sandbox_review_covers_the_original_permissions_but_not_unrelated_config() {
        with_workspace(async |dir| {
            let file = Path::new(dir).join("config.toml");
            let original = format!("version = {}\n[sandbox]\n# keep this\ndocker_image = 'local'\ndocker_network = false # permission\nfuture = 1\n",
                omgui_settings::app::CURRENT_VERSION);
            std::fs::write(&file, &original).unwrap();
            let settings = ConfigStore::in_dir(Path::new(dir)).load().unwrap().sandbox;
            let view: serde_json::Value = serde_json::from_str(&snapshot(&settings, &[], &[]).unwrap()).unwrap();
            let base = || view["revision"].as_str().unwrap().to_owned();
            let mut image = view["settings"].clone();
            image["dockerImage"] = "alternative".into();
            let mut access = view["settings"].clone();
            access["dockerNetwork"] = true.into();

            let external = format!("{original}[other]\nvalue = 'new'\n");
            std::fs::write(&file, &external).unwrap();
            sandbox_save(dir.into(), access.to_string(), base()).await.unwrap();
            let saved = external.replace("false", "true");
            assert_eq!(std::fs::read_to_string(&file).unwrap(), saved);
            let stale = sandbox_save(dir.into(), image.to_string(), base()).await.unwrap_err();
            assert!(stale.reason.contains("Sandbox settings changed"));
            assert_eq!(std::fs::read_to_string(&file).unwrap(), saved);

            let current = || ConfigStore::in_dir(Path::new(dir)).load().unwrap().sandbox;
            let mut guest = access.clone();
            guest["vmDisk"] = Path::new(dir).join("guest.raw").to_str().unwrap().into();
            guest["sshHosts"] = serde_json::json!(["build"]);
            sandbox_save(dir.into(), guest.to_string(), revision(&current()).unwrap()).await.unwrap();
            assert!(current().vm_disk.is_some());
            assert_eq!(current().ssh_hosts, ["build"]);
            sandbox_save(dir.into(), access.to_string(), revision(&current()).unwrap()).await.unwrap();
            assert_eq!(std::fs::read_to_string(&file).unwrap(), saved);

            std::fs::write(&file, "invalid = [").unwrap();
            assert!(sandbox_save(dir.into(), image.to_string(), base()).await.is_err());
            assert_eq!(std::fs::read_to_string(&file).unwrap(), "invalid = [");
        }).await;
    }

    #[test]
    fn apply_is_refused_when_the_workspace_is_gone_or_the_session_moved() {
        let board = Board::default();
        board.record(started(9, std::env::temp_dir().join("omgui-missing-sandbox-workspace")));
        board.record(finished(9, Some("diff --git a/a b/a\n")));
        assert!(apply_run(&board, 9, None).is_err());
        assert!(board.detail(9).unwrap().pending, "a refused apply leaves the patch pending");
    }

    #[test]
    fn a_second_apply_is_refused_while_one_is_in_flight() {
        let board = Board::default();
        board.record(started(3, PathBuf::from("/work")));
        board.record(finished(3, Some("diff --git a/a b/a\n")));
        let _claim = board.claim(3).unwrap();
        assert!(matches!(board.claim(3), Err(error) if error.code == Errc::Busy), "a second apply is refused while one is in flight");
        assert!(board.claim(4).is_err(), "a run without a patch is not claimed");
    }

    struct DenyAll;

    impl Authorize for DenyAll {
        fn authorize(&self, _: &SessionId, _: &NodeKey, _: &Draft, _: &Dom) -> AppResult<()> {
            fail(Errc::PermissionDenied, "local only")
        }
    }

    struct AllowAll;

    impl Authorize for AllowAll {
        fn authorize(&self, _: &SessionId, _: &NodeKey, _: &Draft, _: &Dom) -> AppResult<()> { Ok(()) }
    }

    fn application(dir: &Path) -> Application {
        let store = Store::new(dir.join("sessions"), JournalOptions::default()).unwrap();
        let library = Arc::new(Library::new(store, NodeKey([1; 32]), Arc::new(DenyAll)));
        Application::new(library, dir.to_owned(), "test-node".into())
    }

    struct BoundSession {
        mode: Option<String>,
        shutdowns: Arc<AtomicUsize>,
    }

    #[async_trait::async_trait]
    impl HarnessSession for BoundSession {
        async fn send(&self, _: Prompt) -> AppResult<()> { Ok(()) }
        async fn interrupt(&self) -> AppResult<()> { Ok(()) }
        async fn answer(&self, _: NodeId, _: Answer) -> AppResult<()> { Ok(()) }
        fn effective_approval_mode(&self) -> Option<String> { self.mode.clone() }
        fn harness(&self) -> &'static str { "omp" }
        fn state(&self) -> SessionState { SessionState::Idle }
        async fn wait_idle(&self) -> AppResult<()> { Ok(()) }
        async fn shutdown(&self) -> AppResult<()> {
            self.shutdowns.fetch_add(1, Ordering::Relaxed);
            Ok(())
        }
    }

    /// An application with a live, full-access `parent` binding and its journal root.
    fn bound(dir: &Path, cwd: &Path, project: Option<&str>) -> (Application, Arc<AtomicUsize>) {
        let store = Store::new(dir.join("sessions"), JournalOptions::default()).unwrap();
        let library = Arc::new(Library::new(store, NodeKey([1; 32]), Arc::new(AllowAll)));
        let app = Application::new(library, dir.to_owned(), "test-node".into());
        let writer = app.library().create("parent").unwrap().writer;
        let mut attrs = vec![
            (attr::ID, Value::Str("parent".into())),
            (attr::HARNESS, Value::Str("omp".into())),
            (attr::NODE, Value::Str("test-node".into())),
            (attr::CREATED, Value::Int(1)),
            (attr::CWD, Value::Str(cwd.to_string_lossy().into_owned())),
        ];
        if let Some(project) = project { attrs.push((attr::PROJECT, Value::Str(project.into()))); }
        writer.commit_if_revision(0, Draft::insert(NodeId::DOCUMENT, ElementKind::Session, attrs, "")).unwrap();
        let shutdowns = Arc::new(AtomicUsize::new(0));
        app.bind("parent", Arc::new(BoundSession { mode: Some("yolo".into()), shutdowns: Arc::clone(&shutdowns) })).unwrap();
        (app, shutdowns)
    }

    fn guard_for(app: &Application, cwd: &Path, project: Option<&str>) -> Guard {
        let (_cancel, trigger) = Cancel::pair();
        Guard {
            app: app.clone(), board: Arc::new(Board::default()), session: "parent".into(), harness: "omp".into(),
            cwd: omgui_util::fs::canonicalize(cwd).unwrap(), project: project.map(str::to_owned),
            settings: app.config().load().unwrap().sandbox,
            binding: Mutex::default(), cancel: trigger, registered: Mutex::default(),
        }
    }

    fn set_attr(app: &Application, name: &str, value: Option<&str>) {
        let writer = app.library().live("parent").unwrap().writer;
        let root = writer.with_dom(|dom| dom.root().unwrap().id);
        writer.commit(match value {
            Some(value) => Draft::set(root, name, value),
            None => Draft::clear(root, name),
        }).unwrap();
    }

    #[test]
    fn the_guard_refuses_a_session_that_is_not_live() {
        let dir = tempfile::tempdir().unwrap();
        let cwd = tempfile::tempdir().unwrap();
        let guard = guard_for(&application(dir.path()), cwd.path(), None);
        let error = guard.check(&CallCtx { session_id: "parent".into(), ..Default::default() }).unwrap_err();
        assert!(error.msg.contains("no longer running"), "{}", error.msg);
        let error = guard.check(&CallCtx { session_id: "another".into(), ..Default::default() }).unwrap_err();
        assert!(error.msg.contains("belongs to the session"), "{}", error.msg);
    }

    #[tokio::test]
    async fn gaining_or_losing_a_project_invalidates_the_admission() {
        let ctx = CallCtx { session_id: "parent".into(), ..Default::default() };
        // Admitted without a project, then the session gains one.
        let (dir, cwd) = (tempfile::tempdir().unwrap(), tempfile::tempdir().unwrap());
        let (app, _) = bound(dir.path(), cwd.path(), None);
        let guard = guard_for(&app, cwd.path(), None);
        guard.check(&ctx).unwrap();
        set_attr(&app, attr::PROJECT, Some("alpha"));
        let error = guard.check(&ctx).unwrap_err();
        assert!(error.msg.contains("project changed"), "{}", error.msg);

        // Admitted with a project, then the session loses it.
        let (dir, cwd) = (tempfile::tempdir().unwrap(), tempfile::tempdir().unwrap());
        let (app, _) = bound(dir.path(), cwd.path(), Some("alpha"));
        let guard = guard_for(&app, cwd.path(), Some("alpha"));
        guard.check(&ctx).unwrap();
        set_attr(&app, attr::PROJECT, None);
        let error = guard.check(&ctx).unwrap_err();
        assert!(error.msg.contains("project changed"), "{}", error.msg);
    }

    #[tokio::test]
    async fn changing_saved_sandbox_settings_revokes_existing_admission() {
        let (dir, cwd) = (tempfile::tempdir().unwrap(), tempfile::tempdir().unwrap());
        let (app, _) = bound(dir.path(), cwd.path(), None);
        let ctx = CallCtx { session_id: "parent".into(), ..Default::default() };
        let mut saved = app.config().load().unwrap();
        saved.sandbox.docker_network = true;
        app.config().save(&saved).unwrap();
        let guard = guard_for(&app, cwd.path(), None);
        guard.check(&ctx).unwrap();
        saved.sandbox.docker_network = false;
        app.config().save(&saved).unwrap();
        let error = guard.check(&ctx).unwrap_err();
        assert_eq!(error.code, Errc::PermissionDenied);
        assert!(error.msg.contains("reconnect"), "{error}");
    }

    /// A run that only ends after its cancellation signal, and only when the test lets it.
    ///
    /// It reports that it saw the cancellation, then keeps the run alive for a moment so a
    /// close that returns early is visible instead of racing the teardown.
    struct SettlingRun {
        cancelled: tokio::sync::oneshot::Receiver<()>,
        worker: tokio::task::JoinHandle<()>,
    }

    fn settling_run(board: &Arc<Board>, cancel: &Cancel) -> SettlingRun {
        board.record(started(1, PathBuf::from("/work")));
        let board = Arc::clone(board);
        let mut cancel = cancel.clone();
        let (seen, cancelled) = tokio::sync::oneshot::channel();
        let worker = tokio::spawn(async move {
            cancel.cancelled().await;
            let _ = seen.send(());
            tokio::time::sleep(Duration::from_millis(200)).await;
            board.record(SandboxEvent::Failed { run: 1, error: "cancelled".into() });
        });
        SettlingRun { cancelled, worker }
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn closing_a_session_cancels_its_sandbox_runs_and_waits_for_them() {
        let (dir, cwd) = (tempfile::tempdir().unwrap(), tempfile::tempdir().unwrap());
        let (app, shutdowns) = bound(dir.path(), cwd.path(), None);
        let board = Arc::new(Board::default());
        let (cancel, trigger) = Cancel::pair();
        let _registration = board.follow(&app, "parent", trigger);
        let run = settling_run(&board, &cancel);

        let closing = tokio::spawn({
            let app = app.clone();
            async move { app.close("parent", false).await }
        });
        run.cancelled.await.unwrap();
        assert!(!closing.is_finished(), "close returned before its sandbox run stopped");
        closing.await.unwrap().unwrap();

        assert_eq!(board.rows()[0].state, "failed");
        assert_eq!(shutdowns.load(Ordering::Relaxed), 1, "the close ran the run hook before shutting the binding down");
        run.worker.await.unwrap();
    }

    #[tokio::test(flavor = "multi_thread")]
    async fn rebinding_a_session_cancels_its_sandbox_runs_and_waits_for_them() {
        let (dir, cwd) = (tempfile::tempdir().unwrap(), tempfile::tempdir().unwrap());
        let (app, _) = bound(dir.path(), cwd.path(), None);
        let board = Arc::new(Board::default());
        let (cancel, trigger) = Cancel::pair();
        let _registration = board.follow(&app, "parent", trigger);
        let run = settling_run(&board, &cancel);

        let binding = app.binding("parent").unwrap();
        let retirement = app.retire("parent", &binding).unwrap();
        let retiring = tokio::spawn(async move { retirement.await });
        run.cancelled.await.unwrap();
        tokio::time::sleep(Duration::from_millis(20)).await;
        assert!(!retiring.is_finished(), "the retirement finished before its sandbox run stopped");
        assert_eq!(board.rows()[0].state, "running", "the retired binding's run is still being awaited");
        retiring.await.unwrap().unwrap();

        assert_eq!(board.rows()[0].state, "failed");
        run.worker.await.unwrap();
    }

    fn git(dir: &Path, args: &[&str]) {
        let status = std::process::Command::new("git").args(args).current_dir(dir).status().unwrap();
        assert!(status.success(), "git {args:?}");
    }

    fn repository(parent: &Path) -> PathBuf {
        let repo = parent.join("repo");
        std::fs::create_dir(&repo).unwrap();
        git(&repo, &["init", "-q"]);
        std::fs::write(repo.join("tracked.txt"), "original\n").unwrap();
        git(&repo, &["add", "."]);
        git(&repo, &["-c", "user.name=Test", "-c", "user.email=t@example.org", "commit", "-qm", "baseline"]);
        omgui_util::fs::canonicalize(&repo).unwrap()
    }

    const PATCH: &str = "diff --git a/tracked.txt b/tracked.txt\n--- a/tracked.txt\n+++ b/tracked.txt\n@@ -1 +1 @@\n-original\n+changed\n";

    #[test]
    fn a_patch_applies_to_the_checkout_that_produced_it() {
        let outer = tempfile::tempdir().unwrap();
        let repo = repository(outer.path());
        let identity = CheckoutIdentity::capture(&repo).unwrap();
        let board = Board::default();
        board.record(started_at(10, repo.clone(), Some(identity)));
        board.record(finished(10, Some(PATCH)));
        apply_run(&board, 10, None).unwrap();
        assert_eq!(std::fs::read_to_string(repo.join("tracked.txt")).unwrap().replace("\r\n", "\n"), "changed\n");
        assert!(!board.detail(10).unwrap().pending, "an applied patch is no longer pending");
    }

    #[test]
    fn a_replacement_checkout_at_the_same_path_is_refused() {
        let outer = tempfile::tempdir().unwrap();
        let repo = repository(outer.path());
        let identity = CheckoutIdentity::capture(&repo).unwrap();
        let board = Board::default();
        board.record(started_at(11, repo.clone(), Some(identity)));
        board.record(finished(11, Some(PATCH)));
        // A different checkout now occupies the recorded path; the original still exists beside it.
        std::fs::rename(&repo, outer.path().join("original")).unwrap();
        std::fs::create_dir(&repo).unwrap();
        git(&repo, &["init", "-q"]);
        std::fs::write(repo.join("tracked.txt"), "replacement\n").unwrap();
        git(&repo, &["add", "."]);
        git(&repo, &["-c", "user.name=Test", "-c", "user.email=t@example.org", "commit", "-qm", "replacement"]);

        let error = apply_run(&board, 11, None).unwrap_err();
        assert_eq!(error.code, Errc::Conflict, "{}", error.msg);
        assert!(error.msg.contains("replaced"), "{}", error.msg);
        assert_eq!(std::fs::read_to_string(repo.join("tracked.txt")).unwrap().replace("\r\n", "\n"), "replacement\n");
        assert!(board.detail(11).unwrap().pending, "a refused apply leaves the patch pending");
    }

    #[test]
    fn delegated_child_and_plan_roots_are_blocked() {
        let session = |attrs: Vec<(&'static str, Value)>| -> Dom {
            let sink = omgui_core::MemorySink::new();
            let mut all = vec![(attr::ID, Value::Str("parent".into())), (attr::HARNESS, Value::Str("omp".into())), (attr::NODE, Value::Str("host".into())), (attr::CREATED, Value::Int(0))];
            all.extend(attrs);
            sink.commit(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, all, "")).unwrap();
            sink.dom()
        };
        let blocked = |dom: &Dom| blocked_root(dom.root().unwrap());
        assert!(!blocked(&session(Vec::new())));
        assert!(blocked(&session(vec![(attr::DELEGATED_ACCESS, Value::Str("edits".into()))])));
        assert!(blocked(&session(vec![(attr::PARENT_CALL, Value::Int(1))])));
        assert!(blocked(&session(vec![(attr::PARENT_SESSION, Value::Str("parent".into()))])));
        assert!(!blocked(&session(vec![(attr::PARENT_SESSION, Value::Str("parent".into())), (attr::FORKED_AT, Value::Int(1))])));
        assert!(blocked(&session(vec![(attr::MODE, Value::Str("plan".into()))])));
    }

    #[tokio::test]
    async fn a_contribution_needs_full_access_and_a_matching_session() {
        let dir = tempfile::tempdir().unwrap();
        let app = application(dir.path());
        let cwd = tempfile::tempdir().unwrap();
        let mut config = SessionConfig { session_id: "parent".into(), cwd: cwd.path().into(), model: Some("model".into()), ..SessionConfig::default() };
        contribute(&app, "omp", None, &mut config).await;
        assert!(config.host_tools.is_empty(), "no adapter is registered here");
        let mut resumed = SessionConfig::default();
        contribute(&app, "omp", Some("parent"), &mut resumed).await;
        assert_eq!(resumed.session_id, "parent");
        assert!(resumed.host_tools.is_empty());
    }
}
