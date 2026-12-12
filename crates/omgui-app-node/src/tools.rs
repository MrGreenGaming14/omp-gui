//! The Tools tile: per-project tool toggles, MCP servers, Remote hosts, peer grants and harness plugins.
//!
//! The MCP registry is opened lazily, the first time the tile asks for it, and its servers stop with the
//! workspace. Nothing here sends commands, arguments, environment variables, headers or credentials to the
//! renderer: a stdio server shows its program name and an HTTP server its URL without user info or query.
use std::collections::{BTreeMap, BTreeSet, HashMap, VecDeque};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use omgui_app::{AppEvent, Application, host_prompts};
use omgui_remote::{Prompt, PromptView};
use napi::{Error, Result, Status as NapiStatus};
use napi_derive::napi;
use omgui_contracts_account::{McpServerSpec, McpTransport};
use omgui_contracts_base::tools::{CallCtx, ToolSpec};
use omgui_harness::plugins::{self as harness, Action as PluginAction, ActionKind, Capability, ComponentKind, Details, Installed, Listing, Plugin, Preview};
use omgui_harness::registry::find;
use omgui_mcp::import::{self, Found, Outcome as ImportOutcome};
use omgui_mcp::{HttpHost, Manager, Options, Registry, ServerSpec, Status, ToolServer};
use omgui_sandbox::{Availability, ProviderStatus, SandboxKind};
use omgui_settings::app::{Config, ConfigStore, ProjectTools, RemoteHost};
use omgui_trust::{Action as Right, IssuedRecord, NodeIdentity, Resource, load_app_identity};
use omgui_util::LockExt;
use omgui_util::text::first_line;
use serde::{Deserialize, Serialize};
use tokio::sync::OnceCell;

use crate::operation_error;
use crate::runtime::{Lease, blocking};

const ROW_CHARS: usize = 160;
const AUDIT_ROWS: usize = 200;
const SURFACE_TOOL: &str = "surface_";
const OMP: &str = omgui_harness::omp::HARNESS;
const AGY: &str = "antigravity";
const OPENCODE: &str = "opencode";
const PLUGIN_HARNESSES: [&str; 5] = ["codex", "claude", OMP, AGY, OPENCODE];
const MAX_REQUEST: usize = 64 * 1024;
const MAX_PATHS: usize = 64;
const RELIST_AFTER: Duration = Duration::from_secs(30);
/// How long a previewed plugin action can be confirmed; stale plans are refused, not reused.
const PREVIEW_TTL: Duration = Duration::from_secs(5 * 60);
/// Pending plans kept before the oldest is dropped; the host caps each window well below this.
const MAX_PLANS: usize = 16;
const MAX_PLUGIN_LISTINGS: usize = 32;

#[derive(Default)]
enum OmpTools {
    #[default]
    Idle,
    Loading,
    Ready(Instant, std::result::Result<Vec<(String, String)>, String>),
}

/// Recent inventories keyed by harness, inventory kind and workspace. Separate windows can
/// inspect the same harness in different projects without replacing each other's rows.
type Listings = VecDeque<((&'static str, bool, PathBuf), Listing)>;

/// The configured hosts whose resolution is published in the shared service.
#[derive(Default)]
struct HostPublication {
    /// Allocated before SSH resolution; a lower ticket may never overwrite a higher one.
    ticket: u64,
    /// The highest ticket that has reached a publication decision.
    published: u64,
    /// The exact typed entries whose resolution is currently in the service.
    applied: Option<BTreeMap<String, RemoteHost>>,
    /// The warnings from that publication, kept so a cached launch or status read still shows them.
    problems: Vec<String>,
}

/// A live session tool endpoint; the host is retained only so its listener and tokens live on.
struct SessionEndpoint {
    id: u64,
    _host: HttpHost,
    /// Dropping the endpoint stops its close watcher, which holds an Application handle.
    cleanup: tokio::task::AbortHandle,
}

impl Drop for SessionEndpoint {
    fn drop(&mut self) {
        self.cleanup.abort();
    }
}

/// One host-registry refresh: configured aliases and the hosts SSH could not resolve.
pub(crate) struct HostRefresh {
    pub(crate) names: Vec<String>,
    pub(crate) problems: Vec<String>,
}

/// A provisional endpoint belongs to the exact launch that reserved it, not just its session id.
pub(crate) struct SessionToolsLaunch {
    runtime: Arc<Runtime>,
    session: String,
    id: u64,
    committed: bool,
}

impl SessionToolsLaunch {
    pub(crate) fn commit(mut self) { self.committed = true; }
}

impl Drop for SessionToolsLaunch {
    fn drop(&mut self) {
        if !self.committed {
            self.runtime.remove_endpoint(&self.session, self.id);
        }
    }
}

/// Tile state that outlives one request: the MCP registry, the SSH service, cached listings and the planned plugin action.
#[derive(Default)]
pub(crate) struct Runtime {
    registry: OnceCell<std::result::Result<Arc<Registry>, String>>,
    remote: std::sync::OnceLock<std::result::Result<Arc<omgui_remote::RemoteService>, String>>,
    /// One authenticated localhost endpoint per session that takes workspace MCP tools.
    session_tools: Mutex<HashMap<String, SessionEndpoint>>,
    /// Guards the final config recheck, registry replacement and cache update as one publication.
    host_publication: Mutex<HostPublication>,
    remote_tools: std::sync::OnceLock<Vec<(String, String)>>,
    omp_tools: Mutex<OmpTools>,
    sandbox: Mutex<Option<(omgui_settings::app::SandboxSettings, Vec<ProviderStatus>)>>,
    imports: Mutex<Option<(u64, Vec<Found>)>>,
    listings: Mutex<Listings>,
    preview: Mutex<BTreeMap<u64, (Instant, String, Preview)>>,
    running: AtomicBool,
    stamp: AtomicU64,
}

impl Runtime {
    /// The one MCP registry a workspace has. The Tools tile and every session launch share it,
    /// so a stored server starts once and its process is shut down once.
    pub(crate) async fn mcp_registry(&self, data_dir: &Path) -> std::result::Result<Arc<Registry>, String> {
        let store = ConfigStore::in_dir(data_dir);
        self.registry.get_or_init(|| async move {
            let manager = Manager::new(Options::default()).map_err(|e| format!("Can't set up the MCP client: {e}"))?;
            Registry::open(store, manager).await.map(Arc::new).map_err(|e| format!("Can't load the MCP servers: {e}"))
        }).await.clone()
    }

    /// The registry's client, for callers that only need to list or call its servers.
    pub(crate) async fn mcp_manager(&self, data_dir: &Path) -> std::result::Result<Manager, String> {
        self.mcp_registry(data_dir).await.map(|registry| registry.manager().clone())
    }

    /// The one audited SSH service a workspace has. It goes through the application so remote
    /// approvals use the same prompt queue and decision cards as a native harness decision.
    /// The run falls back to an in-memory audit log when the database can't be opened; it never
    /// weakens an approval or skips the audit.
    pub(crate) fn remote_service(&self, data_dir: &Path, netd: &omgui_p2p::NetdSlot, app: &Application) -> std::result::Result<Arc<omgui_remote::RemoteService>, String> {
        self.remote.get_or_init(|| {
            let path = data_dir.join("remote-audit.db");
            let audit = omgui_remote::Audit::open(&path).unwrap_or_else(|error| {
                eprintln!("Can't open the remote audit log {} ({error}); this run logs in memory", path.display());
                omgui_remote::Audit::memory()
            });
            // The first caller decides the connector, so both Tools and RemoteShell pass the
            // workspace's peer identity instead of silently falling back to the SSH helper.
            let identity = match load_app_identity(data_dir) {
                Ok((identity, _)) => identity,
                Err(_) => NodeIdentity::generate().map_err(|error| format!("Can't create a node key: {error}"))?,
            };
            let home = omgui_util::fs::home().ok_or_else(|| "Can't find the home folder".to_owned())?;
            Ok(app.configure_ssh(audit, omgui_remote::RemoteServiceConfig::from_home(&home), Some((netd.clone(), identity))))
        }).clone()
    }

    /// Teach the shared service the hosts and limits saved in the app config. Launches pass
    /// `force = false`, so an unchanged typed config reuses the resolved hosts; an edit, removal
    /// or explicit open passes `true`. The final config recheck, registry replacement and cache
    /// update happen under one short publication lock, so an earlier slow resolution can never
    /// overwrite a later one. A resolution that fails leaves no host reachable.
    pub(crate) fn refresh_hosts(&self, data_dir: &Path, entries: &BTreeMap<String, RemoteHost>, force: bool) -> HostRefresh {
        let names = || entries.keys().cloned().collect::<Vec<_>>();
        let ticket = {
            let mut publication = self.host_publication.locked();
            if !force && publication.applied.as_ref() == Some(entries) {
                return HostRefresh { names: names(), problems: publication.problems.clone() };
            }
            publication.ticket += 1;
            publication.ticket
        };
        let mut problems = Vec::new();
        let hosts = match ssh() {
            Ok(ssh) => {
                let (hosts, failed) = omgui_remote::load(entries, &ssh);
                problems.extend(failed.into_iter().map(|(name, error)| format!("{name}: {error}")));
                hosts
            }
            Err(error) => {
                problems.push(format!("ssh: {}", error.reason));
                Vec::new()
            }
        };
        let mut publication = self.host_publication.locked();
        // A refresh started after this one has already decided; never publish behind it.
        if ticket <= publication.published {
            return HostRefresh { names: names(), problems };
        }
        match self.remote.get() {
            Some(Ok(service)) => {
                // A concurrent edit may have replaced this config while SSH was resolving.
                // Applying the older map would resurrect a host the edit removed.
                match load_config(data_dir) {
                    Ok(current) if current.remote_hosts == *entries => {
                        service.hosts().replace_all(hosts);
                        publication.published = ticket;
                        publication.applied = Some(entries.clone());
                        publication.problems = problems.clone();
                    }
                    // A stale snapshot must not fence another refresh that holds the current config.
                    Ok(_) => {}
                    Err(error) => {
                        // Without a readable config, keep no host reachable.
                        service.hosts().replace_all(Vec::new());
                        publication.published = ticket;
                        publication.applied = None;
                        problems.push(format!("hosts: {}", error.reason));
                        publication.problems = problems.clone();
                    }
                }
            }
            // Nothing applied this resolution; the service's first user resolves again.
            _ => {
                publication.published = ticket;
                publication.applied = None;
            }
        }
        HostRefresh { names: names(), problems }
    }

    /// Forget the host registry without resolving SSH again. Used when the config can no longer
    /// be read, so a host removed or revoked beforehand is not still reachable. The ticket bump
    /// also fences any resolution already in flight.
    pub(crate) fn clear_hosts(&self) {
        let mut publication = self.host_publication.locked();
        publication.ticket += 1;
        publication.published = publication.ticket;
        publication.applied = None;
        publication.problems.clear();
        if let Some(Ok(service)) = self.remote.get() {
            service.hosts().replace_all(Vec::new());
        }
    }

    /// Start an authenticated localhost MCP endpoint holding exactly the workspace tools this
    /// session may use. One listener per session keeps its bearer token and tool view scoped;
    /// the endpoint lives in the workspace and is dropped on deletion or shutdown.
    pub(crate) async fn session_tools_spec(
        self: &Arc<Self>,
        app: &Application,
        session: &str,
        tools: Vec<ToolSpec>,
    ) -> std::result::Result<(McpServerSpec, SessionToolsLaunch), String> {
        if session.is_empty() {
            return Err("The session is not available for tools".to_owned());
        }
        let id = self.next();
        let expected = Arc::<str>::from(session);
        let weak = Arc::downgrade(self);
        let matches_endpoint = {
            let expected = Arc::clone(&expected);
            let weak = weak.clone();
            move |ctx: &CallCtx| {
                ctx.session_id == *expected && weak.upgrade().is_some_and(|runtime| {
                    runtime.session_tools.locked().get(&*expected).is_some_and(|endpoint| endpoint.id == id)
                })
            }
        };
        // Discovery is allowed during the adapter handshake. The contributed tools separately
        // validate the live binding and current project when called.
        let server = ToolServer::new(tools, "workspace")
            .with_instructions("Tools this session may use. Calls follow the project's tool settings and the host's limits.")
            .with_tool_filter(move |_, ctx| ctx.is_some_and(&matches_endpoint));
        let host = HttpHost::start(vec![("mcp".to_owned(), server)]).await.map_err(|error| format!("Can't serve session tools: {error}"))?;
        let token = host.token(CallCtx { session_id: session.to_owned(), ..CallCtx::default() });
        let spec = host.spec("workspace", "mcp", &token);
        // A closed session takes its listener and bearer token with it; a newer endpoint for the
        // same session is left alone because the id no longer matches.
        let mut endpoints = self.session_tools.locked();
        if endpoints.contains_key(session) {
            return Err("This session already has a workspace tool endpoint".to_owned());
        }
        let mut events = app.subscribe();
        let cleanup_session = session.to_owned();
        let cleanup = tokio::spawn(async move {
            loop {
                match events.recv().await {
                    Ok(AppEvent::Closed { session }) if session == cleanup_session => break,
                    Ok(_) => {}
                    // Missing an unrelated event is harmless; only a closed channel ends the watch.
                    Err(tokio::sync::broadcast::error::RecvError::Lagged(_)) => {}
                    Err(_) => return,
                }
            }
            if let Some(runtime) = weak.upgrade() {
                runtime.remove_endpoint(&cleanup_session, id);
            }
        });
        endpoints.insert(session.to_owned(), SessionEndpoint { id, _host: host, cleanup: cleanup.abort_handle() });
        Ok((spec, SessionToolsLaunch { runtime: Arc::clone(self), session: session.to_owned(), id, committed: false }))
    }

    fn remove_endpoint(&self, session: &str, id: u64) {
        let mut endpoints = self.session_tools.locked();
        if endpoints.get(session).is_some_and(|endpoint| endpoint.id == id) {
            endpoints.remove(session);
        }
    }

    /// Drop a deleted session's endpoint, which closes its listener and bearer token.
    pub(crate) fn forget_session(&self, session: &str) {
        self.session_tools.locked().remove(session);
    }

    pub(crate) async fn shutdown(&self) {
        // Dropping every HttpHost cancels its accept loop and releases its bearer token.
        self.session_tools.locked().clear();
        if let Some(Ok(registry)) = self.registry.get() {
            registry.manager().shutdown().await;
        }
    }

    fn next(&self) -> u64 { self.stamp.fetch_add(1, Ordering::Relaxed) + 1 }

    pub(crate) fn sandbox_statuses(&self, settings: &omgui_settings::app::SandboxSettings) -> Option<Vec<ProviderStatus>> {
        self.sandbox.locked().as_ref().filter(|(probed, _)| probed == settings).map(|(_, statuses)| statuses.clone())
    }

    pub(crate) fn set_sandbox_statuses(&self, settings: omgui_settings::app::SandboxSettings, statuses: Vec<ProviderStatus>) {
        *self.sandbox.locked() = Some((settings, statuses));
    }
}

fn invalid(message: impl Into<String>) -> Error { Error::new(NapiStatus::InvalidArg, message.into()) }

fn encode<T: Serialize>(value: T) -> Result<String> {
    serde_json::to_string(&value).map_err(|e| operation_error("Serialize tools", e))
}

fn decode<T: for<'de> Deserialize<'de>>(json: &str) -> Result<T> {
    if json.len() > MAX_REQUEST { return Err(invalid("Tools request is too large")); }
    serde_json::from_str(json).map_err(|e| invalid(format!("Invalid tools request: {e}")))
}

fn text(value: &str, max: usize) -> bool {
    !value.is_empty() && value.len() <= max && !value.chars().any(char::is_control)
}

fn word(value: &str, max: usize) -> bool {
    text(value, max) && !value.contains(char::is_whitespace) && !value.starts_with('-')
}

fn load_config(data_dir: &Path) -> Result<Config> {
    ConfigStore::in_dir(data_dir).load().map_err(|e| operation_error("Read app config", e))
}

fn registry_id(id: &str) -> &str {
    if id == "claude" { omgui_harness::claude::HARNESS } else { id }
}

pub(crate) fn program(config: &Config, id: &str) -> PathBuf {
    let id = registry_id(id);
    config.harness.executable(id).map(Path::to_path_buf)
        .unwrap_or_else(|| PathBuf::from(find(id).map_or(id, |row| row.executable)))
}

fn harness_label(id: &str) -> &str { find(registry_id(id)).map_or(id, |row| row.label) }

/// The project a toggle applies to: none (`""`), one with saved tool settings, or a known project.
fn tool_project(lease: &Lease, config: &Config, project: &str) -> Result<String> {
    if !project.is_empty() && !config.projects.contains_key(project) {
        crate::notes::require_project(lease, &omgui_projects::FileSettingsStore::in_data_dir(lease.data_dir()), project)?;
    }
    Ok(project.to_owned())
}

fn project_folder(lease: &Lease, project: &str) -> Result<Option<PathBuf>> {
    let store = omgui_projects::FileSettingsStore::in_data_dir(lease.data_dir());
    crate::notes::require_project(lease, &store, project)?;
    let settings = store.load(project).map_err(|e| operation_error("Read project folder", e))?;
    Ok(settings.folder.filter(|folder| folder.is_absolute() && folder.is_dir()))
}

/// Never fall back to the home folder when the user explicitly selected a project.
fn plugin_cwd(lease: &Lease, project: &str) -> Result<PathBuf> {
    if project.is_empty() {
        return omgui_util::fs::home().ok_or_else(|| Error::from_reason("Can't find the home folder"));
    }
    project_folder(lease, project)?.ok_or_else(|| Error::from_reason("Choose a project with an existing local folder."))
}

// ---- Snapshot ----

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub(crate) struct ProviderRow { kind: &'static str, label: &'static str, availability: &'static str, detail: String }

pub(crate) fn provider_row(status: &ProviderStatus) -> ProviderRow {
    ProviderRow { kind: kind_id(status.kind), label: kind_label(status.kind), availability: availability(status.availability), detail: status.detail.clone() }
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

fn availability(availability: Availability) -> &'static str {
    match availability {
        Availability::Ready => "ready",
        Availability::NotConfigured => "notConfigured",
        Availability::Unavailable => "unavailable",
    }
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct ToolRow { name: String, description: String, enabled: bool, details: Vec<ProviderRow> }

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct Group { key: &'static str, title: String, tools: Vec<ToolRow>, note: Option<String> }

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct ServerRow {
    name: String,
    transport: String,
    status: &'static str,
    error: Option<String>,
    hosted: bool,
    surface: bool,
    note: Option<&'static str>,
    tools: Vec<ToolRow>,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct HostRow<'a> {
    alias: &'a str,
    host: &'a str,
    user: Option<&'a str>,
    port: Option<u16>,
    proxy_jump: Option<&'a str>,
    allowed_paths: &'a [String],
    read_only: bool,
    commands: bool,
    auto_approve: bool,
}

#[derive(Serialize, Debug, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
struct PeerRow { key: String, name: String, builtin: bool, tools: Vec<(String, String)> }

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct Snapshot<'a> {
    project: String,
    projects: Vec<String>,
    groups: Vec<Group>,
    servers: Vec<ServerRow>,
    servers_error: Option<String>,
    hosts: Vec<HostRow<'a>>,
    peers: Vec<PeerRow>,
    peers_error: Option<String>,
}

/// Show a server's program or URL without arguments, environment, user info, query or fragment.
fn transport_label(transport: &McpTransport) -> String {
    match transport {
        McpTransport::Stdio { command, .. } => Path::new(command).file_name().and_then(|name| name.to_str()).unwrap_or(command).to_owned(),
        McpTransport::Http { url, .. } => {
            let url = url.split(['?', '#']).next().unwrap_or_default();
            match url.split_once("://") {
                Some((scheme, rest)) => {
                    let (authority, path) = rest.split_once('/').map_or((rest, ""), |(authority, path)| (authority, path));
                    let host = authority.rsplit_once('@').map_or(authority, |(_, host)| host);
                    if path.is_empty() { format!("{scheme}://{host}") } else { format!("{scheme}://{host}/{path}") }
                }
                None => url.to_owned(),
            }
        }
    }
}

fn status(status: &Status) -> (&'static str, Option<String>) {
    match status {
        Status::Running => ("running", None),
        Status::Starting => ("starting", None),
        Status::Stopped => ("stopped", None),
        Status::Error(error) => ("error", Some(error.clone())),
    }
}

fn tool_row(settings: &ProjectTools, server: &str, name: String, description: String) -> ToolRow {
    let enabled = if server.is_empty() { !settings.disabled_tools.contains(&name) } else { settings.mcp_tool_enabled(server, &name) };
    ToolRow { name, description, enabled, details: Vec::new() }
}

fn remote_tools() -> Vec<(String, String)> {
    let home = omgui_util::fs::home().unwrap_or_default();
    let service = omgui_remote::RemoteService::new(omgui_remote::Audit::memory(), Arc::new(omgui_remote::PromptQueue::new()),
        omgui_remote::RemoteServiceConfig::from_home(&home));
    omgui_remote::tools(Arc::new(service)).into_iter().map(|spec| (spec.name, first_line(&spec.description, ROW_CHARS))).collect()
}

/// Which tools each live grant lets a peer use, as the tools page's Peers section shows them.
fn peers(issued: &[IssuedRecord], servers: &[ServerRow], hosts: &BTreeMap<String, RemoteHost>, now_ms: i64) -> Vec<PeerRow> {
    let mut scopes: BTreeMap<String, (String, Vec<&omgui_trust::Scope>)> = BTreeMap::new();
    for record in issued {
        let live = record.revoked_ms.is_none() && record.until_ms.is_none_or(|until| until > now_ms);
        if let (true, Some(granted)) = (live, &record.scopes) {
            scopes.entry(record.holder.to_string()).or_insert_with(|| (record.holder.fmt_short(), Vec::new())).1.extend(granted);
        }
    }
    scopes.into_iter().map(|(key, (name, scopes))| {
        let may = |action: Right, resource: &dyn Fn(&Resource) -> bool| scopes.iter().any(|scope| scope.actions.contains(&action) && resource(&scope.resource));
        let builtin = may(Right::Drive, &|resource| matches!(resource, Resource::Session { .. } | Resource::Prompt { .. } | Resource::Project { .. } | Resource::FutureSessions { .. }));
        let tools = servers.iter().filter(|_| builtin).flat_map(|server| server.tools.iter().map(move |tool| (server, tool))).filter(|(server, tool)| {
            if server.name == omgui_remote::SERVER_NAME {
                let action = if tool.name == omgui_remote::REMOTE_BASH { Right::Exec } else { Right::Read };
                may(action, &|resource| matches!(resource, Resource::Ssh { host } if hosts.contains_key(host)))
            } else if tool.name.starts_with(SURFACE_TOOL) {
                let action = if tool.name == "surface_screenshot" { Right::View } else { Right::Drive };
                let prefix = format!("surface://{}/", server.name);
                may(action, &|resource| matches!(resource, Resource::Surface { uri } if uri.starts_with(&prefix)))
            } else { true }
        });
        let tools = tools.map(|(server, tool)| (server.name.clone(), tool.name.clone())).collect();
        PeerRow { key, name, builtin, tools }
    }).collect()
}

fn sandbox_tool(settings: &ProjectTools, statuses: Option<&[ProviderStatus]>) -> ToolRow {
    let description = "Runs a worker agent whose commands use the selected sandbox. Model calls stay on this machine. Request change isolation to get a patch without editing the original checkout.".to_owned();
    let mut row = tool_row(settings, "", omgui_sandbox::TOOL.to_owned(), description);
    row.details = statuses.unwrap_or_default().iter().map(provider_row).collect();
    row
}

/// Start listing omp's tools once, again after a failure that is old enough to retry.
fn load_omp_tools(runtime: &Arc<Runtime>, config: &Config, data_dir: &Path) {
    let mut state = runtime.omp_tools.locked();
    match &*state {
        OmpTools::Loading | OmpTools::Ready(_, Ok(_)) => return,
        OmpTools::Ready(at, Err(_)) if at.elapsed() < RELIST_AFTER => return,
        _ => {}
    }
    *state = OmpTools::Loading;
    drop(state);
    let cwd = omgui_util::fs::home().unwrap_or_else(|| data_dir.to_path_buf());
    let mut bridge = omgui_mcp::bridge::OmpBridgeConfig::new(cwd, data_dir.join("omp-bridge").join("tools"));
    bridge.program = program(config, OMP);
    let runtime = Arc::clone(runtime);
    tokio::spawn(async move {
        let listed = omgui_mcp::bridge::list_omp_tools(&bridge).await
            .map(|tools| tools.into_iter().map(|(name, about)| (name, first_line(&about, ROW_CHARS))).collect())
            .map_err(|e| e.to_string());
        *runtime.omp_tools.locked() = OmpTools::Ready(Instant::now(), listed);
    });
}

fn harness_group(runtime: &Runtime, settings: &ProjectTools, harness: Option<&str>) -> Group {
    let title = harness.map_or_else(|| "Harness tools".to_owned(), |id| format!("Harness tools · {}", harness_label(id)));
    let (tools, note) = match harness {
        None => (Vec::new(), Some("No harness is available".to_owned())),
        Some(OMP) => match &*runtime.omp_tools.locked() {
            OmpTools::Ready(_, Ok(tools)) => (tools.iter().map(|(name, about)| tool_row(settings, "", name.clone(), about.clone())).collect(), None),
            OmpTools::Ready(_, Err(error)) => (Vec::new(), Some(format!("Can't read omp's tools: {error}"))),
            _ => (Vec::new(), Some("Reading omp's tools…".to_owned())),
        },
        Some(id) => (Vec::new(), Some(format!("{} doesn't report its built in tools to the app", harness_label(id)))),
    };
    Group { key: "harness", title, tools, note }
}

fn hosted_servers(runtime: &Runtime, settings: &ProjectTools) -> Vec<ServerRow> {
    const BRIDGE_NOTE: Option<&str> = Some("Desktop sessions don't use this bridge.");
    let remote = runtime.remote_tools.get_or_init(remote_tools).iter()
        .map(|(name, about)| tool_row(settings, omgui_remote::SERVER_NAME, name.clone(), about.clone())).collect();
    let (status, error) = match runtime.remote.get() {
        Some(Ok(_)) => ("running", None),
        Some(Err(error)) => ("error", Some(error.clone())),
        None => ("stopped", None),
    };
    let (omp_status, omp_error, described) = match &*runtime.omp_tools.locked() {
        OmpTools::Ready(_, Ok(tools)) => ("running", None, tools.clone()),
        OmpTools::Ready(_, Err(error)) => ("error", Some(error.clone()), Vec::new()),
        _ => ("stopped", None, Vec::new()),
    };
    let bridge = omgui_mcp::bridge::SERVER_NAME;
    let omp_tools = omgui_mcp::bridge::DEFAULT_TOOLS.iter().map(|name| {
        let about = described.iter().find(|(tool, _)| tool == name).map_or_else(|| format!("omp's `{name}` tool"), |(_, about)| about.clone());
        tool_row(settings, bridge, (*name).to_owned(), about)
    }).collect();
    vec![
        ServerRow {
            name: omgui_remote::SERVER_NAME.to_owned(), transport: String::new(), status, error, hosted: true, surface: false,
            note: Some("Served to sessions that can take remote tools; every call still follows the host's limits and asks you."),
            tools: remote,
        },
        ServerRow { name: bridge.to_owned(), transport: "omgui-bridge omp-bridge".to_owned(), status: omp_status, error: omp_error, hosted: true, surface: false, note: BRIDGE_NOTE, tools: omp_tools },
    ]
}

fn issued_grants(data_dir: &Path) -> std::result::Result<Vec<IssuedRecord>, String> {
    let path = data_dir.join("grants.db");
    if !path.try_exists().map_err(|e| e.to_string())? { return Ok(Vec::new()); }
    omgui_trust::GrantStore::open_read_only(&path).and_then(|store| store.issued()).map_err(|e| e.to_string())
}

#[napi]
pub(crate) async fn tools_snapshot(data_dir: String, project: String, harness: Option<String>) -> Result<String> {
    if let Some(id) = &harness && find(registry_id(id)).is_none() { return Err(invalid("Unknown harness")); }
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    let registry = runtime.mcp_registry(lease.data_dir()).await;
    if harness.as_deref() == Some(OMP) {
        let config = load_config(lease.data_dir())?;
        load_omp_tools(&runtime, &config, lease.data_dir());
    }
    blocking(move || {
        let config = load_config(lease.data_dir())?;
        let project = tool_project(&lease, &config, &project)?;
        let settings = config.project_tools(&project);
        let mut projects: BTreeSet<String> = config.projects.keys().cloned().collect();
        let store = omgui_projects::FileSettingsStore::in_data_dir(lease.data_dir());
        projects.extend(store.note_projects().map_err(|error| operation_error("List projects", error))?
            .into_iter().filter(|name| crate::notes::valid_project(name)));
        projects.insert(project.clone());
        projects.remove("");
        let statuses = runtime.sandbox_statuses(&config.sandbox);
        let groups = vec![
            harness_group(&runtime, &settings, harness.as_deref()),
            Group { key: "app", title: "App tools".to_owned(), tools: vec![sandbox_tool(&settings, statuses.as_deref())], note: None },
        ];
        let mut servers = hosted_servers(&runtime, &settings);
        let servers_error = match &registry {
            Ok(registry) => {
                servers.extend(registry.manager().view(&omgui_mcp::allow_all).into_iter().map(|view| {
                    let (status, error) = status(&view.status);
                    let name = view.spec.name;
                    ServerRow {
                        surface: view.tools.iter().any(|tool| tool.tool.name.starts_with(SURFACE_TOOL)),
                        tools: view.tools.iter().map(|tool| tool_row(&settings, &name, tool.tool.name.to_string(),
                            first_line(tool.tool.description.as_deref().unwrap_or_default(), ROW_CHARS))).collect(),
                        transport: transport_label(&view.spec.transport), status, error, hosted: false, note: None, name,
                    }
                }));
                None
            }
            Err(error) => Some(error.clone()),
        };
        let (peers, peers_error) = match issued_grants(lease.data_dir()) {
            Ok(issued) => (peers(&issued, &servers, &config.remote_hosts, omgui_util::time::now_ms()), None),
            Err(error) => (Vec::new(), Some(format!("Can't read the grants: {error}"))),
        };
        let hosts = config.remote_hosts.iter().map(|(alias, host)| HostRow {
            alias, host: &host.host, user: host.user.as_deref(), port: host.port, proxy_jump: host.proxy_jump.as_deref(),
            allowed_paths: &host.allowed_paths, read_only: host.read_only, commands: host.commands, auto_approve: host.auto_approve,
        }).collect();
        encode(Snapshot { project, projects: projects.into_iter().collect(), groups, servers, servers_error, hosts, peers, peers_error })
    }).await
}

// ---- Tool toggles ----

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ToolId { server: String, tool: String }

fn set_tools(config: &mut Config, project: String, tools: Vec<ToolId>, enabled: bool) {
    let settings = config.projects.entry(project).or_default();
    for ToolId { server, tool } in tools {
        let off = if server.is_empty() { &mut settings.disabled_tools } else { settings.disabled_mcp_tools.entry(server).or_default() };
        if enabled { off.remove(&tool); } else { off.insert(tool); }
    }
    settings.disabled_mcp_tools.retain(|_, off| !off.is_empty());
}

#[napi]
pub(crate) async fn tools_set_enabled(data_dir: String, project: String, tools: String, enabled: bool) -> Result<()> {
    let tools: Vec<ToolId> = decode(&tools)?;
    if tools.is_empty() || tools.len() > 1024 { return Err(invalid("Choose between 1 and 1024 tools")); }
    if tools.iter().any(|id| !(id.server.is_empty() || text(&id.server, 255)) || !text(&id.tool, 255)) { return Err(invalid("Invalid tool name")); }
    let lease = Lease::acquire(data_dir).await?;
    blocking(move || {
        let project = tool_project(&lease, &load_config(lease.data_dir())?, &project)?;
        crate::preferences::edit_app_config(lease.data_dir(), |config| set_tools(config, project, tools, enabled))
    }).await
}

// ---- MCP servers ----

#[napi]
pub(crate) async fn tools_server_action(data_dir: String, name: String, action: String) -> Result<()> {
    omgui_mcp::validate_name(&name).map_err(|e| invalid(e.msg))?;
    let lease = Lease::acquire(data_dir).await?;
    let registry = lease.tools().mcp_registry(lease.data_dir()).await.map_err(Error::from_reason)?;
    drop(lease);
    let result = match action.as_str() {
        "start" => registry.set_enabled(&name, true).await,
        "stop" => registry.set_enabled(&name, false).await,
        "restart" => registry.manager().restart(&name).await,
        "remove" => registry.remove(&name).await,
        _ => return Err(invalid("Invalid server action")),
    };
    result.map_err(|e| Error::from_reason(format!("{name}: {e}")))
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ServerForm { name: String, http: bool, command: String, url: String }

#[derive(Serialize, Default)]
#[serde(rename_all = "camelCase")]
struct FormResult {
    #[serde(skip_serializing_if = "BTreeMap::is_empty")]
    errors: BTreeMap<&'static str, String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    notice: Option<String>,
}

fn server_spec(form: &ServerForm, existing: &[ServerSpec]) -> std::result::Result<ServerSpec, BTreeMap<&'static str, String>> {
    let name = form.name.trim();
    let reserved = name == omgui_remote::SERVER_NAME || name == omgui_mcp::bridge::SERVER_NAME;
    let name_error = if reserved || existing.iter().any(|other| other.name == name) { Some("a server with this name already exists".to_owned()) }
        else { omgui_mcp::validate_name(name).err().map(|e| e.msg) };
    let transport = if form.http { omgui_mcp::http(form.url.trim(), []).map_err(|e| ("url", e.msg)) }
        else { omgui_mcp::parse_command(form.command.trim()).map_err(|e| ("command", e.msg)) };
    match (name_error, transport) {
        (None, Ok(transport)) => Ok(ServerSpec { name: name.into(), enabled: true, transport }),
        (name, transport) => Err(name.map(|e| ("name", e)).into_iter().chain(transport.err()).collect()),
    }
}

/// Validate a server; with `apply`, also add it, which starts it. The host confirms a stdio command first.
#[napi]
pub(crate) async fn tools_add_server(data_dir: String, form: String, apply: bool) -> Result<String> {
    let form: ServerForm = decode(&form)?;
    if form.name.len() > 255 || form.command.len() > 16 * 1024 || form.url.len() > 4096 { return Err(invalid("Server fields are too long")); }
    let lease = Lease::acquire(data_dir).await?;
    let registry = lease.tools().mcp_registry(lease.data_dir()).await.map_err(Error::from_reason)?;
    drop(lease);
    let spec = match server_spec(&form, &registry.specs().await) {
        Ok(spec) => spec,
        Err(errors) => return encode(FormResult { errors, ..FormResult::default() }),
    };
    if !apply { return encode(FormResult::default()); }
    let name = spec.name.clone();
    let notice = match registry.add(spec).await {
        Ok(tools) => format!("Added {name} with {} tools", tools.len()),
        Err(error) => return Err(Error::from_reason(format!("Can't add {name}: {error}"))),
    };
    encode(FormResult { notice: Some(notice), ..FormResult::default() })
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct ImportRow { index: usize, app: &'static str, file: String, name: String, exists: bool }

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct Scanned { scan: u64, entries: Vec<ImportRow>, errors: Vec<String> }

fn app_label(app: import::App) -> &'static str {
    match app { import::App::Claude => ".claude", import::App::Cursor => ".cursor", import::App::Codex => ".codex" }
}

#[napi]
pub(crate) async fn tools_import_scan(data_dir: String, project: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    let registry = runtime.mcp_registry(lease.data_dir()).await.map_err(Error::from_reason)?;
    let names: BTreeSet<String> = registry.specs().await.into_iter().map(|spec| spec.name).collect();
    let (found, errors) = blocking(move || {
        let home = omgui_util::fs::home().ok_or_else(|| Error::from_reason("Can't find the home folder"))?;
        let project = if project.is_empty() { None } else { project_folder(&lease, &project)?.filter(|folder| folder != &home) };
        let (found, errors) = import::scan(&import::defaults(&home, project.as_deref()));
        let mut notes: Vec<String> = errors.iter().map(|error| format!("{}: {}", error.file.display(), error.message)).collect();
        notes.extend(found.iter().filter_map(|entry| entry.spec.as_ref().err().map(|reason| format!("{} in {}: {reason}", entry.name, entry.file.display()))));
        Ok((found.into_iter().filter(|entry| entry.spec.is_ok()).collect::<Vec<_>>(), notes))
    }).await?;
    let scan = runtime.next();
    let entries = found.iter().enumerate().map(|(index, entry)| ImportRow {
        index, app: app_label(entry.app), file: entry.file.display().to_string(), name: entry.name.clone(), exists: names.contains(&entry.name),
    }).collect();
    *runtime.imports.locked() = Some((scan, found));
    encode(Scanned { scan, entries, errors })
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct ImportResult { index: usize, outcome: &'static str, detail: String }

#[napi]
pub(crate) async fn tools_import_submit(data_dir: String, scan: u32, indices: Vec<u32>) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    let registry = runtime.mcp_registry(lease.data_dir()).await.map_err(Error::from_reason)?;
    drop(lease);
    let picked: Vec<(usize, Found)> = {
        let imports = runtime.imports.locked();
        let Some((_, found)) = imports.as_ref().filter(|(current, _)| *current == u64::from(scan)) else {
            return Err(Error::from_reason("Scan for servers again"));
        };
        let wanted: BTreeSet<usize> = indices.into_iter().map(|index| index as usize).collect();
        if wanted.is_empty() || wanted.iter().any(|index| *index >= found.len()) { return Err(invalid("Invalid import selection")); }
        wanted.into_iter().map(|index| (index, found[index].clone())).collect()
    };
    // Imports register stopped: the user reviews a server and starts it from the list, so a
    // discovered stdio command never runs without that explicit step.
    let disabled: Vec<Found> = picked.iter().map(|(_, found)| {
        let mut found = found.clone();
        if let Ok(spec) = &mut found.spec { spec.enabled = false; }
        found
    }).collect();
    let report = registry.import_found(disabled).await
        .map_err(|e| Error::from_reason(format!("Can't import the servers: {e}")))?;
    let rows: Vec<ImportResult> = report.entries.into_iter().filter_map(|entry| {
        let (index, _) = picked.iter().find(|(_, found)| found.app == entry.app && found.file == entry.file && found.name == entry.name)?;
        let (outcome, detail) = match entry.outcome {
            ImportOutcome::Imported(_) => ("imported", "imported, disabled".to_owned()),
            ImportOutcome::Duplicate { existing } => ("duplicate", existing),
            ImportOutcome::Unsupported { reason } => ("unsupported", reason),
        };
        Some(ImportResult { index: *index, outcome, detail })
    }).collect();
    encode(rows)
}

// ---- Remote hosts ----

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct HostForm { alias: String, hostname: String, user: String, port: String }

const EMPTY: &str = "required";
const WHITESPACE: &str = "must not contain spaces";
const BAD_PORT: &str = "port must be a number from 1 to 65535";

fn host_entry(form: &HostForm, existing: &BTreeMap<String, RemoteHost>) -> std::result::Result<(String, RemoteHost), BTreeMap<&'static str, String>> {
    let [alias, hostname, user, port] = [&form.alias, &form.hostname, &form.user, &form.port].map(|value| value.trim());
    let check = |value: &str| if value.is_empty() { Some(EMPTY) } else if value.contains(char::is_whitespace) { Some(WHITESPACE) }
        else if !word(value, 255) { Some("must be a plain name") } else { None };
    let port = (!port.is_empty()).then(|| port.parse::<u16>().ok().filter(|&port| port != 0).ok_or(BAD_PORT)).transpose();
    let alias_error = check(alias).or_else(|| existing.contains_key(alias).then_some("a host with this alias already exists"));
    let errors: BTreeMap<&'static str, String> = [("alias", alias_error), ("hostname", check(hostname)), ("user", check(user).filter(|_| !user.is_empty())), ("port", port.err())]
        .into_iter().filter_map(|(key, error)| Some((key, error?.to_owned()))).collect();
    if !errors.is_empty() { return Err(errors); }
    let host = RemoteHost {
        host: hostname.into(), user: (!user.is_empty()).then(|| user.to_owned()), port: port.ok().flatten(), proxy_jump: None,
        allowed_paths: Vec::new(), read_only: true, commands: false, auto_approve: false,
    };
    Ok((alias.to_owned(), host))
}

pub(crate) fn ssh() -> Result<omgui_remote::OpenSshCli> {
    let home = omgui_util::fs::home().ok_or_else(|| Error::from_reason("Can't find the home folder"))?;
    Ok(omgui_remote::OpenSshCli::new(home.join(".ssh").join("config")))
}

/// Edit the hosts, then report any that the SSH config can't resolve, as the app does after each edit.
fn edit_hosts(runtime: &Runtime, data_dir: &Path, change: impl FnOnce(&mut BTreeMap<String, RemoteHost>) -> std::result::Result<Option<String>, String>) -> Result<Option<String>> {
    let notice = crate::preferences::edit_app_config(data_dir, |config| change(&mut config.remote_hosts))?.map_err(Error::from_reason)?;
    let entries = match load_config(data_dir) {
        Ok(config) => config.remote_hosts,
        Err(error) => {
            // The edit is committed but its hosts can't be read back: forget the old registry
            // rather than keep a host this edit may have removed.
            runtime.clear_hosts();
            return Err(error);
        }
    };
    let failed = runtime.refresh_hosts(data_dir, &entries, true).problems;
    let failed = (!failed.is_empty()).then(|| format!("Some Remote hosts can't be reached as configured: {}", failed.join("; ")));
    Ok(match (notice, failed) {
        (Some(notice), Some(failed)) => Some(format!("{notice}. {failed}")),
        (notice, failed) => notice.or(failed),
    })
}

#[napi]
pub(crate) async fn tools_add_host(data_dir: String, form: String) -> Result<String> {
    let form: HostForm = decode(&form)?;
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    blocking(move || {
        if let Err(errors) = host_entry(&form, &load_config(lease.data_dir())?.remote_hosts) {
            return encode(FormResult { errors, ..FormResult::default() });
        }
        let notice = edit_hosts(&runtime, lease.data_dir(), |hosts| {
            let (alias, host) = host_entry(&form, hosts).map_err(|errors| errors.into_values().collect::<Vec<_>>().join("; "))?;
            hosts.insert(alias, host);
            Ok(None)
        })?;
        encode(FormResult { notice, ..FormResult::default() })
    }).await
}

#[napi]
pub(crate) async fn tools_import_ssh_hosts(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    blocking(move || {
        let ssh = ssh()?;
        let notice = edit_hosts(&runtime, lease.data_dir(), |hosts| Ok(Some(match omgui_remote::import_aliases(hosts, &ssh).len() {
            0 => "No new hosts in ~/.ssh/config".to_owned(),
            n => format!("Imported {n} hosts from ~/.ssh/config, read only until you open their limits"),
        })))?;
        encode(notice)
    }).await
}

fn valid_alias(alias: &str) -> Result<()> { if word(alias, 255) { Ok(()) } else { Err(invalid("Invalid host alias")) } }

#[napi]
pub(crate) async fn tools_remove_host(data_dir: String, alias: String) -> Result<()> {
    valid_alias(&alias)?;
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    blocking(move || {
        crate::preferences::edit_app_config(lease.data_dir(), |config| config.remote_hosts.remove(&alias))?
            .map(drop).ok_or_else(|| Error::from_reason(format!("{alias} isn't a Remote host")))?;
        match load_config(lease.data_dir()) {
            Ok(config) => {
                for warning in runtime.refresh_hosts(lease.data_dir(), &config.remote_hosts, true).problems {
                    eprintln!("A Remote host is unavailable: {warning}");
                }
            }
            Err(error) => {
                runtime.clear_hosts();
                eprintln!("Could not re-read Remote hosts after removal: {}", error.reason);
            }
        }
        Ok(())
    }).await
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Limits { read_only: bool, commands: bool, auto_approve: bool, allowed_paths: Vec<String> }

// ConfigStore validates absolute paths and rejects `..` before saving the host edit.
fn check_paths(paths: &[String]) -> std::result::Result<(), &'static str> {
    if paths.len() > MAX_PATHS { return Err("Too many allowed paths"); }
    let mut seen = BTreeSet::new();
    for path in paths {
        if !text(path, 1024) || path.trim() != path { return Err("Invalid allowed path"); }
        if !seen.insert(path) { return Err("path is already allowed"); }
    }
    Ok(())
}

#[napi]
pub(crate) async fn tools_save_limits(data_dir: String, alias: String, limits: String) -> Result<Option<String>> {
    valid_alias(&alias)?;
    let limits: Limits = decode(&limits)?;
    check_paths(&limits.allowed_paths).map_err(invalid)?;
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    blocking(move || edit_hosts(&runtime, lease.data_dir(), |hosts| {
        let entry = hosts.get_mut(&alias).ok_or_else(|| format!("{alias} isn't a Remote host"))?;
        (entry.allowed_paths, entry.read_only, entry.commands, entry.auto_approve) = (limits.allowed_paths, limits.read_only, limits.commands, limits.auto_approve);
        Ok(None)
    })).await
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct AuditRow { id: i64, at_ms: i64, session_id: String, action: &'static str, target: String, outcome: &'static str, detail: String }

#[napi]
pub(crate) async fn tools_audit(data_dir: String, alias: String) -> Result<String> {
    valid_alias(&alias)?;
    let lease = Lease::acquire(data_dir).await?;
    blocking(move || {
        let audit = omgui_remote::Audit::open(&lease.data_dir().join("remote-audit.db")).map_err(|e| operation_error("Open the audit log", e))?;
        let rows = audit.query(Some(&alias), AUDIT_ROWS).map_err(|e| operation_error(&format!("Read the audit log of {alias}"), e))?;
        encode(rows.into_iter().map(|row| AuditRow {
            id: row.id, at_ms: row.at_ms, session_id: row.session_id, action: row.action.as_str(), target: row.target,
            outcome: row.outcome.as_str(), detail: row.detail,
        }).collect::<Vec<_>>())
    }).await
}

// ---- SSH host key trust ----

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct PromptCard { id: u64, title: String, body: String, options: Vec<&'static str> }

/// Only host-key questions become cards here. Approving a command, write or edit stays in the
/// session's own decision card, where the requesting session is known.
fn host_prompt_cards(prompts: Vec<PromptView>) -> Vec<PromptCard> {
    prompts.into_iter().filter(|entry| matches!(&entry.prompt, Prompt::HostKey(_))).map(|entry| PromptCard {
        id: entry.id,
        title: prompt_text(host_prompts::title(&entry.prompt)),
        body: prompt_text(host_prompts::body(&entry.prompt)),
        options: host_prompts::options(&entry.prompt).to_vec(),
    }).collect()
}

/// Keep line breaks but drop controls, bidi overrides and other invisible characters, so a
/// hostile key comment can't disguise the host or fingerprint on the trust card.
fn prompt_text(value: String) -> String {
    value.chars().filter(|c| *c == '\n'
        || !(c.is_control() || matches!(*c, '\u{200b}'..='\u{200f}' | '\u{202a}'..='\u{202e}' | '\u{2066}'..='\u{2069}' | '\u{feff}' | '\u{2028}' | '\u{2029}')))
        .collect()
}

/// SSH host-key questions waiting for the operator. Listing never answers one.
#[napi]
pub(crate) async fn tools_host_prompts(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    encode(lease.app().map_or_else(Vec::new, |app| host_prompt_cards(app.pending_host_prompts())))
}

/// Answer one live host-key question. The caller has to name the exact choice; anything else,
/// and any prompt that is no longer waiting, is refused.
#[napi]
pub(crate) async fn tools_answer_host_prompt(data_dir: String, id: String, value: String) -> Result<()> {
    let id: u64 = id.parse().ok().filter(|id| *id > 0).ok_or_else(|| invalid("Invalid host question"))?;
    if value != host_prompts::TRUST && value != host_prompts::REJECT { return Err(invalid("Invalid host question answer")); }
    let lease = Lease::acquire(data_dir).await?;
    let app = lease.app().ok_or_else(|| Error::from_reason("This host question is no longer waiting"))?;
    if !app.pending_host_prompts().iter().any(|entry| entry.id == id && matches!(&entry.prompt, Prompt::HostKey(_))) {
        return Err(Error::from_reason("This host question is no longer waiting"));
    }
    app.answer_host_prompt(id, &value).await.map_err(|error| operation_error("Answer host question", error))
}

// ---- Plugins ----

fn plugin_harness(id: &str) -> Result<&'static str> {
    PLUGIN_HARNESSES.into_iter().find(|harness| *harness == id).ok_or_else(|| invalid("Unknown plugin harness"))
}

fn action_id(kind: ActionKind) -> &'static str {
    match kind {
        ActionKind::AddMarketplace => "addMarketplace",
        ActionKind::Install => "install",
        ActionKind::Update => "update",
        ActionKind::Remove => "remove",
        ActionKind::Enable => "enable",
        ActionKind::Disable => "disable",
    }
}

fn component_id(kind: ComponentKind) -> &'static str {
    match kind {
        ComponentKind::Skill => "skill",
        ComponentKind::Command => "command",
        ComponentKind::Agent => "agent",
        ComponentKind::Rule => "rule",
        ComponentKind::McpServer => "mcpServer",
        ComponentKind::Hook => "hook",
        ComponentKind::Lsp => "lsp",
        ComponentKind::Extension => "extension",
    }
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct CapabilityView { kind: &'static str, label: &'static str, mode: &'static str, text: Option<String> }

fn capabilities(id: &str, plugin: Option<&Plugin>) -> Vec<CapabilityView> {
    harness::capabilities(id, plugin).into_iter().map(|capability| match capability {
        Capability::Native(kind) => CapabilityView { kind: action_id(kind), label: kind.label(), mode: "native", text: None },
        Capability::Handoff(kind, text) => CapabilityView { kind: action_id(kind), label: kind.label(), mode: "handoff", text: Some(text) },
        Capability::Unavailable(kind, text) => CapabilityView { kind: action_id(kind), label: kind.label(), mode: "unavailable", text: Some(text) },
    }).collect()
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct ComponentView { kind: &'static str, label: &'static str, name: String }

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct DetailsView { components: Option<Vec<ComponentView>>, components_error: Option<String>, facts: Vec<(&'static str, String)>, warnings: Vec<String> }

fn details_view(details: &Details) -> DetailsView {
    let (components, components_error) = match &details.components {
        Ok(components) => (Some(components.iter().map(|c| ComponentView { kind: component_id(c.kind), label: c.kind.label(), name: c.name.clone() }).collect()), None),
        Err(error) => (None, Some(error.clone())),
    };
    DetailsView { components, components_error, facts: details.facts.clone(), warnings: details.warnings.clone() }
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct PluginView {
    id: String,
    name: String,
    catalog: Option<String>,
    version: Option<String>,
    scope: Option<String>,
    description: Option<String>,
    publisher: Option<String>,
    homepage: Option<String>,
    source: Option<String>,
    installed: &'static str,
    details: Option<DetailsView>,
    capabilities: Vec<CapabilityView>,
}

fn plugin_view(id: &str, plugin: &Plugin) -> PluginView {
    PluginView {
        id: plugin.id.clone(), name: plugin.name.clone(), catalog: plugin.catalog.clone(), version: plugin.version.clone(), scope: plugin.scope.clone(),
        description: plugin.description.clone(), publisher: plugin.publisher.clone(), homepage: plugin.homepage.clone(),
        source: plugin.source.as_ref().map(ToString::to_string),
        installed: match plugin.installed {
            Installed::No => "no",
            Installed::Configured => "configured",
            Installed::Yes { enabled: Some(true) } => "enabled",
            Installed::Yes { enabled: Some(false) } => "disabled",
            Installed::Yes { enabled: None } => "installed",
        },
        details: plugin.native_details.as_ref().map(details_view),
        capabilities: capabilities(id, Some(plugin)),
    }
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct ListingView { harness: &'static str, label: String, cwd: String, rows: Vec<PluginView>, notices: Vec<String>, capabilities: Vec<CapabilityView> }

/// Read one harness's installed plugins or its available catalogs for the project's folder.
#[napi]
pub(crate) async fn tools_plugins(data_dir: String, harness: String, project: String, available: bool) -> Result<String> {
    let id = plugin_harness(&harness)?;
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    let (cwd, program) = blocking(move || {
        let cwd = plugin_cwd(&lease, &project)?;
        Ok((cwd, program(&load_config(lease.data_dir())?, id)))
    }).await?;
    let listing = if available { harness::available(id, &program, &cwd).await } else { harness::installed(id, &program, &cwd).await };
    let view = ListingView {
        harness: id, label: harness_label(id).to_owned(), cwd: cwd.display().to_string(),
        rows: listing.rows.iter().map(|plugin| plugin_view(id, plugin)).collect(), notices: listing.notices.clone(),
        capabilities: capabilities(id, None),
    };
    let mut listings = runtime.listings.locked();
    let key = (id, available, cwd);
    listings.retain(|(cached, _)| cached != &key);
    listings.push_back((key, listing));
    if listings.len() > MAX_PLUGIN_LISTINGS { listings.pop_front(); }
    encode(view)
}

fn find_plugin(listings: &Listings, id: &'static str, cwd: &Path, plugin: &str, scope: Option<&str>) -> Option<Plugin> {
    [false, true].into_iter()
        .filter_map(|want| listings.iter().find(|((cached, available, at), _)| *cached == id && *available == want && at == cwd))
        .flat_map(|(_, listing)| listing.rows.iter())
        .find(|row| row.id == plugin && row.scope.as_deref() == scope).cloned()
}

fn plugin_text(value: &str) -> Result<()> { if text(value, 1024) { Ok(()) } else { Err(invalid("Invalid plugin name")) } }

#[napi]
pub(crate) async fn tools_plugin_details(data_dir: String, harness: String, project: String, plugin: String, scope: Option<String>) -> Result<String> {
    let id = plugin_harness(&harness)?;
    plugin_text(&plugin)?;
    if let Some(scope) = &scope { plugin_text(scope)?; }
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    let cwd = blocking(move || plugin_cwd(&lease, &project)).await?;
    let row = find_plugin(&runtime.listings.locked(), id, &cwd, &plugin, scope.as_deref()).ok_or_else(|| Error::from_reason("Refresh the plugins and try again"))?;
    let details = match &row.native_details { Some(details) => details.clone(), None => harness::details(id, &row).await };
    encode(details_view(&details))
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ActionRequest { harness: String, kind: String, target: String, scope: Option<String>, previous: Option<String> }

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct PreviewView {
    id: u64, harness: String, label: String, kind: &'static str, title: &'static str, operation: &'static str,
    command: String, cwd: String, effects: Vec<String>, warnings: Vec<String>, reload: Option<String>,
}

fn plugin_action(request: ActionRequest) -> Result<(PluginAction, Option<String>)> {
    let harness = plugin_harness(&request.harness)?;
    let kind = match request.kind.as_str() {
        "addMarketplace" => ActionKind::AddMarketplace,
        "install" => ActionKind::Install,
        "update" => ActionKind::Update,
        "remove" => ActionKind::Remove,
        "enable" => ActionKind::Enable,
        "disable" => ActionKind::Disable,
        _ => return Err(invalid("Invalid plugin action")),
    };
    let target = request.target.trim().to_owned();
    plugin_text(&target)?;
    if let Some(scope) = &request.scope { plugin_text(scope)?; }
    match (harness, kind, request.previous.as_deref()) {
        (OPENCODE, ActionKind::Update, Some(previous)) => plugin_text(previous)?,
        (OPENCODE, ActionKind::Update, None) => return Err(invalid("Select the existing OpenCode package to update.")),
        (_, _, Some(_)) => return Err(invalid("A previous package is only valid for an OpenCode update.")),
        (_, _, None) => {}
    }
    Ok((PluginAction { harness: harness.to_owned(), kind, target, scope: request.scope }, request.previous))
}

/// Plan without changing harness state. The opaque plan stays tied to the workspace shown in review.
#[napi]
pub(crate) async fn tools_plugin_preview(data_dir: String, project: String, action: String) -> Result<String> {
    let (action, previous) = plugin_action(decode(&action)?)?;
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    if runtime.running.load(Ordering::Acquire) { return Err(Error::from_reason("Another plugin action is running")); }
    if project.is_empty() && matches!(action.scope.as_deref(), Some("project" | "local")) {
        return Err(invalid("Choose a project before planning a project-scoped action."));
    }
    let runtime_for_preview = runtime.clone();
    let (project, preview) = blocking(move || {
        let cwd = plugin_cwd(&lease, &project)?;
        let program = program(&load_config(lease.data_dir())?, &action.harness);
        let row_identity = match (action.harness.as_str(), action.kind) {
            (AGY, kind) if kind != ActionKind::Install => Some((AGY, action.target.as_str())),
            (OPENCODE, ActionKind::Remove) => Some((OPENCODE, action.target.as_str())),
            (OPENCODE, ActionKind::Update) => previous.as_deref().map(|previous| (OPENCODE, previous)),
            _ => None,
        };
        let row = row_identity.and_then(|(id, target)| {
            find_plugin(&runtime_for_preview.listings.locked(), id, &cwd, target, action.scope.as_deref())
        });
        let preview = harness::preview_with_row(action, &program, &cwd, row).map_err(Error::from_reason)?;
        Ok((project, preview))
    }).await?;
    let id = runtime.next();
    let planned = preview.action();
    let view = PreviewView {
        id, harness: planned.harness.clone(), label: harness_label(&planned.harness).to_owned(), kind: action_id(planned.kind), title: planned.kind.label(),
        operation: if planned.harness == OPENCODE { "config" } else { "command" },
        command: preview.command(), cwd: preview.cwd().display().to_string(), effects: preview.effects().to_vec(), warnings: preview.warnings().to_vec(),
        reload: preview.reload().map(str::to_owned),
    };
    let mut plans = runtime.preview.locked();
    let now = Instant::now();
    plans.retain(|_, (at, _, _)| now.duration_since(*at) < PREVIEW_TTL);
    plans.insert(id, (now, project, preview));
    while plans.len() > MAX_PLANS {
        let Some(oldest) = plans.keys().next().copied() else { break };
        plans.remove(&oldest);
    }
    drop(plans);
    encode(view)
}

#[napi]
pub(crate) async fn tools_plugin_cancel(data_dir: String, id: u32) -> Result<()> {
    let lease = Lease::acquire(data_dir).await?;
    lease.tools().preview.locked().remove(&u64::from(id));
    Ok(())
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct OutcomeView { harness: String, ok: bool, summary: String, code: Option<i32>, stderr: String, reload: Option<String> }

struct Running<'a>(&'a AtomicBool);
impl Drop for Running<'_> { fn drop(&mut self) { self.0.store(false, Ordering::Release); } }

/// Run the planned action (no shell). The host has already asked the user to confirm its command.
#[napi]
pub(crate) async fn tools_plugin_run(data_dir: String, id: u32) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let runtime = lease.tools();
    let (project, preview) = {
        if runtime.running.load(Ordering::Acquire) { return Err(Error::from_reason("Another plugin action is running")); }
        let planned = runtime.preview.locked().remove(&u64::from(id));
        match planned {
            Some((at, project, preview)) if at.elapsed() < PREVIEW_TTL => (project, preview),
            Some(_) => return Err(Error::from_reason("Plan the plugin action again")),
            None => return Err(Error::from_reason("Plan the plugin action again")),
        }
    };
    if runtime.running.swap(true, Ordering::AcqRel) { return Err(Error::from_reason("Another plugin action is running")); }
    let _running = Running(&runtime.running);
    let cwd = plugin_cwd(&lease, &project)?;
    if cwd != preview.cwd() {
        return Err(Error::from_reason("The project folder changed. Plan the action again."));
    }
    let config = (preview.action().harness == AGY).then(|| load_config(lease.data_dir())).transpose()?;
    drop(lease);
    if let Some(config) = config {
        if harness::agy_executable(&program(&config, AGY)).as_deref() != Ok(preview.program()) {
            return Err(Error::from_reason("The Antigravity executable changed. Plan the action again."));
        }
    }
    let outcome = harness::run(preview).await;
    let project_only = matches!(outcome.action.scope.as_deref(), Some("project" | "local"));
    runtime.listings.locked().retain(|((harness, _, folder), _)| *harness != outcome.action.harness || project_only && folder != &cwd);
    encode(OutcomeView { harness: outcome.action.harness, ok: outcome.ok, summary: outcome.summary, code: outcome.code, stderr: outcome.stderr, reload: outcome.reload })
}

#[cfg(test)]
#[path = "tools_tests.rs"]
mod tests;
