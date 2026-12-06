#[doc(hidden)]
pub mod interop;
pub mod jam;
#[doc(hidden)]
pub mod page;
#[doc(hidden)]
pub mod plugins;
mod remote;

use omgui_ui_session::sessions::StateAccess as _;
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::path::PathBuf;
use std::sync::Arc;

use iced::{Element, Subscription, Task};
use omgui_bus::SessionId;
use omgui_contracts::harness::{Answer, McpServerSpec, McpTransport, SessionConfig};
use omgui_contracts::tools::ToolSpec;
use omgui_core::{NodeId, attr};
use omgui_mcp::bridge::{self, OmpBridgeConfig};
use omgui_mcp::import::{self, Found, ImportReport, Outcome};
use omgui_mcp::{Registry, Status};
use omgui_remote::{AuditRecord, OpenSshCli, PromptView, RemoteHttp, RemoteService};
use omgui_settings::app::{ProjectTools, RemoteHost};
use omgui_trust::{Action, Resource};
use omgui_util::error::Context;
use omgui_util::text::first_line;

use self::page::Draft;
use self::remote::Remote;
use omgui_ui_core::app::{App, Message, task};
use omgui_ui_core::commands::Command;
use omgui_ui_session::sessions::{Change, Target};
use omgui_ui_core::watch::{PtrKey, watch};
use omgui_ui_core::shell;

const TAB: &str = "tools";
use omgui_harness::omp::HARNESS as OMP;
const SURFACE_TOOL: &str = "surface_";
const ROW_CHARS: usize = 160;
use omgui_ui_core::app::Shared;
use omgui_ui_session::tool_info::ToolInfo;
use omgui_ui_session::sessions::delegation::DelegatedSend;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Section { #[default] Builtin, Plugins, Servers, Hosts, Peers }
pub type ToolId = (String, String);
#[derive(Clone, Debug)]
pub struct Server { pub name: String, pub transport: McpTransport, pub status: Status, pub hosted: bool, pub surface: bool, pub tools: Vec<ToolInfo> }
#[derive(Clone, Debug)]
pub struct Peer { pub key: String, pub name: String, pub builtin: bool, pub tools: BTreeSet<ToolId> }
#[derive(Clone, Debug)]
pub struct Import { pub found: Found, pub selected: bool, pub outcome: Option<Outcome> }
#[derive(Clone, Debug)]
pub struct Limits { pub alias: String, pub host: RemoteHost, pub path: String, pub error: Option<&'static str> }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ServerAction { Start, Stop, Restart, Remove }

#[derive(Clone, Debug)]
pub enum Msg {
    Section(Section),
    Filter(String),
    Project(String),
    Toggle(Vec<ToolId>, bool),
    ServerToggled(String),
    Server(String, ServerAction),
    FormOpen(bool),
    FormKind(bool),
    FormEdit(bool, &'static str, String),
    FormSubmit(bool),
    FormCancel(bool),
    ImportScan,
    ImportSelect(usize, bool),
    ImportSubmit,
    ImportClose,
    ImportSshHosts,
    RemoveHost(String),
    EditLimits(String),
    Limit(usize, bool),
    LimitPath(String),
    AddPath,
    RemovePath(usize),
    SaveLimits,
    CancelLimits,
    OpenShell(String),
    ShowAudit(String),
    CloseAudit,
    AnswerPrompt(u64, &'static str),
    PeerFilter(Option<String>),
    Block(String, bool),
    Expand(ToolId),
    ServersOpened(Shared<Registry>),
    InteropServing(Result<Arc<omgui_mcp::HttpHost>, String>),
    Interop(interop::Request),
    JamBoard(omgui_jam::board::Event),
    JamRun(jam::Invocation),
    RemoteServing(Result<Arc<RemoteHttp>, String>),
    HarnessTools(Result<Vec<ToolInfo>, String>),
    PluginsRefresh,
    PluginsListed(&'static str, u64, omgui_harness::plugins::Listing),
    PluginsLoadCatalogs(&'static str),
    PluginsCatalogs(&'static str, u64, std::path::PathBuf, omgui_harness::plugins::Listing),
    PluginsToggleCatalog(&'static str, String),
    PluginsMoreCatalog(&'static str, String),
    PluginsHarness(Option<String>),
    PluginsState(plugins::StateFilter),
    PluginsCatalog(Option<String>),
    PluginsComponent(Option<omgui_harness::plugins::ComponentKind>),
    PluginsDetails(&'static str, String, Option<String>),
    PluginsDetailsLoaded(plugins::DetailKey, u64, omgui_harness::plugins::Details),
    PluginsMarketplaceOpen,
    PluginsMarketplaceSource(String),
    PluginsMarketplaceSubmit,
    PluginsScope(omgui_harness::plugins::Action),
    PluginsScopePick(plugins::Scope),
    PluginsScopeSubmit,
    PluginsPreview(omgui_harness::plugins::Action),
    PluginsCancel,
    PluginsConfirm(u64),
    PluginsRan(u64, omgui_harness::plugins::Outcome),
    PluginsDone,
    ServersChanged,
    PromptsChanged,
    Scanned(Vec<Found>, Vec<String>),
    Imported(ImportReport),
    Audit(String, Vec<AuditRecord>),
    Done(Result<Option<String>, String>),
}

impl omgui_ui_core::app::FeatureMsg for Msg {
    fn update(self, app: &mut omgui_ui_core::app::App) -> iced::Task<omgui_ui_core::app::Message> { update(app, self) }
}


pub struct State {
    pub section: Section,
    filter: String,
    query: String,
    project: Option<String>,
    settings: ProjectTools,
    projects: Vec<String>,
    registry: Option<Arc<Registry>>,
    servers: Vec<Server>,
    pub interop: interop::Interop,
    pub jam: jam::State,
    remote: Remote,
    ssh: Arc<OpenSshCli>,
    omp_tools: Option<Result<Vec<ToolInfo>, String>>,
    omp_loading: bool,
    imports: Option<Vec<Import>>,
    scanning: bool,
    hosts: BTreeMap<String, RemoteHost>,
    server_form: Option<Draft>,
    host_form: Option<Draft>,
    limits: Option<Limits>,
    audit: Option<(String, Vec<AuditRecord>)>,
    prompts: Vec<PromptView>,
    peers: Vec<Peer>,
    peer_filter: Option<String>,
    open_blocks: HashMap<String, bool>,
    expanded: Option<ToolId>,
    pub plugins: plugins::Plugins,
}

/// Reaches this feature's state in [`App`](omgui_ui_core::app::App).
pub trait StateAccess {
    fn tools(&self) -> &State;
    fn tools_mut(&mut self) -> &mut State;
}

impl StateAccess for omgui_ui_core::app::App {
    fn tools(&self) -> &State { self.state() }
    fn tools_mut(&mut self) -> &mut State { self.state_mut() }
}


impl Default for State { fn default() -> Self { Self::new(&omgui_util::fs::home().unwrap_or_else(|| PathBuf::from("/")), None, None).0 } }

impl State {
    fn new(home: &std::path::Path, data: Option<&std::path::Path>, netd: Option<(omgui_p2p::NetdSlot, omgui_trust::NodeIdentity)>) -> (Self, Option<String>) {
        let (remote, warning) = Remote::new(data, home, netd);
        let ssh = Arc::new(OpenSshCli::new(home.join(".ssh").join("config")));
        let state = Self {
            section: Section::Builtin, filter: String::new(), query: String::new(), project: None, settings: ProjectTools::default(), projects: Vec::new(),
            interop: Default::default(), jam: Default::default(), registry: None, servers: Vec::new(), remote, ssh, omp_tools: None, omp_loading: false, imports: None, scanning: false, hosts: BTreeMap::new(),
            server_form: None, host_form: None, limits: None, audit: None, prompts: Vec::new(), peers: Vec::new(), peer_filter: None, open_blocks: HashMap::new(), expanded: None, plugins: Default::default(),
        };
        (state, warning)
    }

    pub fn remote_service(&self) -> Arc<RemoteService> { Arc::clone(&self.remote.service) }

    fn enabled(&self, (server, tool): &ToolId) -> bool {
        if server.is_empty() { !self.settings.disabled_tools.contains(tool) } else { self.settings.mcp_tool_enabled(server, tool) }
    }

    fn form(&mut self, server: bool) -> &mut Option<Draft> { if server { &mut self.server_form } else { &mut self.host_form } }
}

pub fn omp(app: &App) -> Option<PathBuf> {
    let harnesses = &app.services.harnesses;
    harnesses.runnable(OMP)?;
    Some(harnesses.program(OMP))
}

fn app_tools(app: &App) -> Vec<ToolInfo> {
    let surfaces = omgui_ui_session::hooks::tool_specs(app).into_iter().map(|spec| ToolInfo::new(spec.name, spec.description));
    surfaces.chain([omgui_ui_session::hooks::sandbox_tool(app)]).collect()
}

pub fn omp_tool_names(app: &App) -> Option<Result<Vec<String>, String>> {
    app.tools().omp_tools.as_ref().map(|listed| listed.as_ref().map(|tools| tools.iter().map(|tool| tool.name.clone()).collect()).map_err(Clone::clone))
}

pub fn relist_omp_tools(app: &mut App) -> Task<Message> {
    if matches!(app.tools().omp_tools, Some(Err(_))) { app.tools_mut().omp_tools = None }
    load_omp_tools(app)
}

pub fn load_omp_tools(app: &mut App) -> Task<Message> {
    let tools = &app.tools();
    if tools.omp_loading || tools.omp_tools.is_some() || !omgui_ui_session::harness::is_omp(app) { return Task::none() }
    let Some(program) = omp(app) else { return Task::none() };
    app.tools_mut().omp_loading = true;
    let mut config = OmpBridgeConfig::new(app.shell.workspace.cwd.clone(), app.services.dirs.data.join("omp-bridge").join("tools"));
    config.program = program;
    let list = async move { bridge::list_omp_tools(&config).await.map(|tools| tools.into_iter().map(|(name, about)| ToolInfo::new(name, first_line(&about, ROW_CHARS))).collect()) };
    Task::perform(list, |result| Message::from(Msg::HarnessTools(result.map_err(|e| e.to_string()))))
}

fn refresh_servers(app: &mut App) {
    let running = omp(app).is_some();
    let (tools, services) = app.state_with_services::<State>();
    let (mcp, issued) = (&services.node.mcp, services.node.grants.issued());
    let (status, url) = match &tools.remote.http {
        Some(Ok(http)) => (Status::Running, http.url().to_owned()),
        Some(Err(error)) => (Status::Error(error.clone()), String::new()),
        None => (Status::Starting, String::new()),
    };
    let listed = tools.remote.tools.iter().map(|spec| ToolInfo::new(spec.name.clone(), first_line(&spec.description, ROW_CHARS))).collect();
    let remote = Server { name: omgui_remote::SERVER_NAME.to_owned(), transport: McpTransport::Http { url, headers: Default::default() }, status, hosted: true, surface: false, tools: listed };
    let described = tools.omp_tools.as_ref().and_then(|tools| tools.as_ref().ok());
    let about = |name: &str| described.and_then(|tools| tools.iter().find(|tool| tool.name == name)).map_or_else(|| format!("omp's `{name}` tool"), |tool| tool.description.clone());
    let command = std::env::current_exe().map_or_else(|_| "omgui".to_owned(), |exe| exe.display().to_string());
    let omp = Server {
        name: bridge::SERVER_NAME.to_owned(),
        transport: McpTransport::Stdio { command, args: vec!["omp-bridge".to_owned()], env: Default::default() },
        status: if running { Status::Running } else { Status::Error("omp isn't installed".to_owned()) },
        hosted: true,
        surface: false,
        tools: bridge::DEFAULT_TOOLS.iter().map(|name| ToolInfo::new(*name, about(name))).collect(),
    };
    tools.servers = vec![remote, omp];
    tools.servers.extend(mcp.view(&omgui_mcp::allow_all).into_iter().map(|view| Server {
        surface: view.tools.iter().any(|tool| tool.tool.name.starts_with(SURFACE_TOOL)),
        tools: view.tools.iter().map(|tool| ToolInfo::new(tool.tool.name.to_string(), first_line(tool.tool.description.as_deref().unwrap_or_default(), ROW_CHARS))).collect(),
        name: view.spec.name.clone(),
        transport: view.spec.transport.clone(),
        status: view.status,
        hosted: false,
    }));
    match issued {
        Ok(issued) => {
            let listed = peers(&issued, &app.tools().servers, &app.tools().hosts, omgui_util::time::now_ms(), |key| omgui_ui_session::sessions::remote::peer_name(app, key));
            app.tools_mut().peers = listed;
        }
        Err(error) => {
            app.tools_mut().peers.clear();
            app.notify(format!("Can't read the grants: {error}"));
        }
    }
    let tools = app.tools_mut();
    tools.peer_filter = tools.peer_filter.take().filter(|key| tools.peers.iter().any(|peer| &peer.key == key));
}

fn refresh_projects(app: &mut App) {
    let config = app.read_config("tool settings").unwrap_or_default();
    let mut ids: BTreeSet<String> = config.projects.keys().cloned().collect();
    ids.extend(app.shell.workspace.project.clone());
    ids.remove("");
    let tools = app.tools_mut();
    tools.project = tools.project.take().filter(|id| ids.contains(id));
    tools.settings = config.project_tools(tools.project.as_deref().unwrap_or_default());
    tools.projects = ids.into_iter().collect();
}

pub fn project_activated(app: &mut App, project: &str) {
    app.tools_mut().project = Some(project.to_owned());
    refresh_projects(app);
}

pub fn project_renamed(app: &mut App, from: &str, to: &str) {
    if app.tools().project.as_deref() == Some(from) {
        app.tools_mut().project = Some(to.to_owned());
    }
    refresh_projects(app);
}

pub fn hosts(app: &App) -> impl Iterator<Item = &String> {
    app.tools().hosts.keys()
}

fn reload_hosts(app: &mut App) {
    let Some(entries) = app.read_config("Remote hosts").map(|config| config.remote_hosts) else { return };
    let (hosts, failed) = omgui_remote::load(&entries, &app.tools().ssh);
    app.tools().remote.service.hosts().replace_all(hosts);
    app.tools_mut().hosts = entries;
    if !failed.is_empty() {
        let failed: Vec<String> = failed.iter().map(|(name, error)| format!("{name}: {error}")).collect();
        app.notify(format!("Some Remote hosts can't be reached as configured: {}", failed.join("; ")));
    }
}

fn edit_hosts(app: &mut App, change: impl FnOnce(&mut BTreeMap<String, RemoteHost>) -> Option<String>) {
    if let Some(notice) = app.edit_config("Remote hosts", |config| change(&mut config.remote_hosts)) {
        if let Some(notice) = notice { app.notify(notice) }
        reload_hosts(app);
    }
    refresh_servers(app);
}

fn set_tools(app: &mut App, tools: &[ToolId], enabled: bool) {
    if tools.is_empty() { return }
    let project = app.tools().project.clone().unwrap_or_default();
    app.edit_config("tool toggles", |config| {
        let settings = config.projects.entry(project).or_default();
        for (server, tool) in tools {
            let off = if server.is_empty() { &mut settings.disabled_tools } else { settings.disabled_mcp_tools.entry(server.clone()).or_default() };
            if enabled { off.remove(tool) } else { off.insert(tool.clone()) };
        }
        settings.disabled_mcp_tools.retain(|_, off| !off.is_empty());
    });
    refresh_projects(app);
}

fn registry(app: &mut App) -> Option<Arc<Registry>> {
    if app.tools().registry.is_none() { app.notify("The MCP servers are still loading") }
    app.tools().registry.clone()
}

fn show(app: &mut App, section: Section) -> Task<Message> {
    app.tools_mut().section = section;
    let shown = shell::open_tab(app, TAB);
    if section == Section::Plugins { return Task::batch([shown, plugins::refresh(app)]) }
    refresh_servers(app);
    refresh_projects(app);
    Task::batch([shown, load_omp_tools(app)])
}

pub fn open(app: &mut App) -> Task<Message> { show(app, app.tools().section) }

fn scan(app: &mut App) -> Task<Message> {
    (app.tools_mut().imports, app.tools_mut().scanning) = (Some(Vec::new()), true);
    let files = import::defaults(&app.services.home, Some(&app.shell.workspace.cwd));
    let scan = async move {
        let (found, errors) = match tokio::task::spawn_blocking(move || import::scan(&files)).await {
            Ok(scan) => scan,
            Err(error) => return (Vec::new(), vec![error.to_string()]),
        };
        let mut notes: Vec<String> = errors.iter().map(|error| format!("{}: {}", error.file.display(), error.message)).collect();
        notes.extend(found.iter().filter_map(|entry| entry.spec.as_ref().err().map(|reason| format!("{} in {}: {reason}", entry.name, entry.file.display()))));
        (found, notes)
    };
    Task::perform(scan, |(found, errors)| Message::from(Msg::Scanned(found, errors)))
}

fn import_ssh_hosts(app: &mut App) {
    let ssh = Arc::clone(&app.tools().ssh);
    edit_hosts(app, |entries| {
        Some(match omgui_remote::import_aliases(entries, &ssh).len() {
            0 => "No new hosts in ~/.ssh/config".to_owned(),
            n => format!("Imported {n} hosts from ~/.ssh/config, read only until you open their limits"),
        })
    });
}

fn peers(issued: &[omgui_trust::IssuedRecord], servers: &[Server], hosts: &BTreeMap<String, RemoteHost>, now_ms: i64, name: impl Fn(&str) -> String) -> Vec<Peer> {
    let mut scopes: BTreeMap<String, Vec<&omgui_trust::Scope>> = BTreeMap::new();
    for record in issued {
        let live = record.revoked_ms.is_none() && record.until_ms.is_none_or(|until| until > now_ms);
        if let (true, Some(granted)) = (live, &record.scopes) { scopes.entry(record.holder.to_string()).or_default().extend(granted) }
    }
    scopes.into_iter().map(|(key, scopes)| {
        let may = |action: Action, resource: &dyn Fn(&Resource) -> bool| scopes.iter().any(|scope| scope.actions.contains(&action) && resource(&scope.resource));
        let builtin = may(Action::Drive, &|resource| matches!(resource, Resource::Session { .. } | Resource::Prompt { .. } | Resource::Project { .. } | Resource::FutureSessions { .. }));
        let tools = servers.iter().filter(|_| builtin).flat_map(|server| server.tools.iter().map(move |tool| (server, tool))).filter(|(server, tool)| {
            if server.name == omgui_remote::SERVER_NAME {
                let action = if tool.name == omgui_remote::REMOTE_BASH { Action::Exec } else { Action::Read };
                may(action, &|resource| matches!(resource, Resource::Ssh { host } if hosts.contains_key(host)))
            } else if tool.name.starts_with(SURFACE_TOOL) {
                let action = if tool.name == "surface_screenshot" { Action::View } else { Action::Drive };
                let prefix = format!("surface://{}/", server.name);
                may(action, &|resource| matches!(resource, Resource::Surface { uri } if uri.starts_with(&prefix)))
            } else { true }
        });
        let tools = tools.map(|(server, tool)| (server.name.clone(), tool.name.clone())).collect();
        Peer { name: name(&key), key, builtin, tools }
    }).collect()
}

pub const COMMANDS: &[Command] = &[
    Command::new("tools.servers", "MCP servers", "Tools", |app, _| show(app, Section::Servers)),
    Command::new("tools.plugins", "Plugins", "Tools", |app, _| show(app, Section::Plugins)),
    Command::new("tools.add-server", "Add MCP server", "Tools", |app, _| {
        app.tools_mut().server_form.get_or_insert_with(|| Draft::new(true));
        show(app, Section::Servers)
    }),
    Command::new("tools.import-servers", "Import MCP servers from .claude, .cursor, .codex", "Tools", |app, _| {
        let shown = show(app, Section::Servers);
        Task::batch([shown, scan(app)])
    }),
    Command::new("tools.hosts", "Remote hosts", "Tools", |app, _| show(app, Section::Hosts)),
    Command::new("tools.import-hosts", "Import Remote hosts from ~/.ssh/config", "Tools", |app, _| {
        import_ssh_hosts(app);
        show(app, Section::Hosts)
    }),
    Command::new("tools.shell.", "", "Tools", |app, host| omgui_ui_core::shell::open_remote(app, host.to_owned()))
        .each(|app| hosts(app).map(|host| (host.clone(), format!("Open a shell on {host}"))).collect()),
];

pub fn boot(app: &mut App) -> Task<Message> {
    let (state, warning) = State::new(&app.services.home, Some(&app.services.dirs.data), Some((app.services.netd.clone(), app.services.node.identity.clone())));
    *app.tools_mut() = state;
    app.tools_mut().project = app.shell.workspace.project.clone();
    if let Some(warning) = warning { app.notify(warning) }
    reload_hosts(app);
    refresh_projects(app);
    let harness = load_omp_tools(app);
    refresh_servers(app);
    let (store, manager) = (app.services.config.clone(), app.services.node.mcp.clone());
    let open = task(async move { Registry::open(store, manager).await.map(|registry| Shared(Arc::new(registry))).context("Can't load the MCP servers") }, |registry| Message::from(Msg::ServersOpened(registry)));
    let tools = app.tools().remote.tools.clone();
    let serve = Task::perform(async move { RemoteHttp::start(tools).await.map(Arc::new).map_err(|e| e.to_string()) }, |result| Message::from(Msg::RemoteServing(result)));
    let interop = app.tools().interop.server(app.services.config.clone());
    let bind = Task::perform(async move {
        omgui_mcp::HttpHost::start(vec![("loa".into(), interop)]).await.map(Arc::new).map_err(|error| error.to_string())
    }, |result| Message::from(Msg::InteropServing(result)));
    Task::batch([open, serve, bind, harness])
}

pub fn update(app: &mut App, msg: Msg) -> Task<Message> {
    let tools = app.tools_mut();
    match msg {
        Msg::Interop(request) => return interop::handle(app, request),
        Msg::JamBoard(event) => return jam::pings::event(app, event),
        Msg::JamRun(run) => return jam::start(app, run),
        Msg::Section(section) => {
            tools.section = section;
            return if section == Section::Plugins { plugins::refresh(app) } else { load_omp_tools(app) };
        }
        Msg::PluginsRefresh => return plugins::refetch(app),
        Msg::PluginsListed(id, generation, listing) => return plugins::listed(app, id, generation, listing),
        Msg::PluginsLoadCatalogs(id) => return plugins::load(app, id),
        Msg::PluginsCatalogs(id, generation, cwd, listing) => plugins::catalogs(app, id, generation, cwd, listing),
        Msg::PluginsToggleCatalog(id, catalog) => plugins::toggle(app, id, &catalog),
        Msg::PluginsMoreCatalog(id, catalog) => plugins::more(app, id, &catalog),
        Msg::PluginsHarness(harness) => plugins::filter_harness(app, harness),
        Msg::PluginsState(state) => plugins::filter_state(app, state),
        Msg::PluginsCatalog(catalog) => plugins::filter_catalog(app, catalog),
        Msg::PluginsComponent(kind) => plugins::filter_component(app, kind),
        Msg::PluginsDetails(id, plugin, scope) => return plugins::toggle_details(app, id, plugin, scope),
        Msg::PluginsDetailsLoaded(key, stamp, details) => plugins::details_loaded(app, key, stamp, details),
        Msg::PluginsMarketplaceOpen => plugins::marketplace_open(app),
        Msg::PluginsMarketplaceSource(source) => plugins::marketplace_source(app, source),
        Msg::PluginsMarketplaceSubmit => return plugins::marketplace_submit(app),
        Msg::PluginsScope(action) => plugins::scope_open(app, action),
        Msg::PluginsScopePick(scope) => plugins::scope_pick(app, scope),
        Msg::PluginsScopeSubmit => plugins::scope_submit(app),
        Msg::PluginsPreview(action) => plugins::preview(app, action),
        Msg::PluginsCancel => plugins::cancel(app),
        Msg::PluginsConfirm(id) => return plugins::confirm(app, id),
        Msg::PluginsRan(id, outcome) => return plugins::ran(app, id, outcome),
        Msg::PluginsDone => plugins::done(app),
        Msg::Filter(filter) => (tools.query, tools.filter) = (filter.trim().to_lowercase(), filter),
        Msg::Project(project) => {
            tools.project = Some(project);
            refresh_projects(app);
        }
        Msg::Toggle(ids, on) => set_tools(app, &ids, on),
        Msg::ServerToggled(name) => {
            let Some(server) = tools.servers.iter().find(|server| server.name == name) else { return Task::none() };
            let ids: Vec<ToolId> = server.tools.iter().map(|tool| (name.clone(), tool.name.clone())).collect();
            let on = !ids.iter().all(|id| tools.enabled(id));
            set_tools(app, &ids, on);
        }
        Msg::Server(name, action) => {
            let hosted = tools.servers.iter().any(|server| server.name == name && server.hosted);
            let Some(registry) = registry(app).filter(|_| !hosted || action != ServerAction::Remove) else { return Task::none() };
            let run = async move {
                let result = match action {
                    ServerAction::Start => registry.set_enabled(&name, true).await,
                    ServerAction::Stop => registry.set_enabled(&name, false).await,
                    ServerAction::Restart => registry.manager().restart(&name).await,
                    ServerAction::Remove => registry.remove(&name).await,
                };
                result.map(|()| None).map_err(|error| format!("{name}: {error}"))
            };
            return Task::perform(run, |result| Message::from(Msg::Done(result)));
        }
        Msg::FormOpen(server) => { tools.form(server).get_or_insert_with(|| Draft::new(server)); }
        Msg::FormKind(http) => tools.server_form.iter_mut().for_each(|form| form.http = http),
        Msg::FormEdit(server, key, value) => {
            if let Some(form) = tools.form(server) {
                form.errors.remove(key);
                form.values.insert(key, value);
            }
        }
        Msg::FormSubmit(true) => {
            let names = tools.servers.iter().map(|server| server.name.as_str());
            let Some(spec) = tools.server_form.as_mut().and_then(|form| form.submit(page::server_spec(form, names))) else { return Task::none() };
            let Some(registry) = registry(app) else { return Task::none() };
            app.tools_mut().server_form = None;
            app.notify(format!("Connecting to {}…", spec.name));
            let add = async move {
                let name = spec.name.clone();
                registry.add(spec).await.map(|tools| Some(format!("Added {name} with {} tools", tools.len()))).map_err(|error| format!("Can't add {name}: {error}"))
            };
            return Task::perform(add, |result| Message::from(Msg::Done(result)));
        }
        Msg::FormSubmit(false) => {
            let Some((alias, host)) = tools.host_form.as_mut().and_then(|form| form.submit(page::host(form, &tools.hosts))) else { return Task::none() };
            tools.host_form = None;
            edit_hosts(app, |entries| entries.insert(alias, host).and(None));
        }
        Msg::FormCancel(server) => *tools.form(server) = None,
        Msg::ImportScan => return scan(app),
        Msg::ImportSelect(index, on) => { if let Some(import) = tools.imports.as_mut().and_then(|rows| rows.get_mut(index)) { import.selected = on } }
        Msg::ImportSubmit => {
            let picked: Vec<Found> = tools.imports.iter().flatten().filter(|import| import.selected).map(|import| import.found.clone()).collect();
            let Some(registry) = registry(app).filter(|_| !picked.is_empty()) else { return Task::none() };
            let import = async move { registry.import_found(picked).await.context("Can't import the servers") };
            return task(import, |report| Message::from(Msg::Imported(report)));
        }
        Msg::ImportClose => (tools.imports, tools.scanning) = (None, false),
        Msg::ImportSshHosts => import_ssh_hosts(app),
        Msg::RemoveHost(alias) => {
            tools.limits = tools.limits.take().filter(|limits| limits.alias != alias);
            let service = Arc::clone(&tools.remote.service);
            let removed = alias.clone();
            edit_hosts(app, |entries| entries.remove(&removed).and(None));
            return Task::future(async move { service.disconnect(&alias).await }).discard();
        }
        Msg::EditLimits(alias) => tools.limits = tools.hosts.get(&alias).map(|host| Limits { host: host.clone(), alias, path: String::new(), error: None }),
        Msg::Limit(index, on) => {
            if let Some(limits) = &mut tools.limits { *[&mut limits.host.read_only, &mut limits.host.commands, &mut limits.host.auto_approve][index.min(2)] = on }
        }
        Msg::LimitPath(path) => { if let Some(limits) = &mut tools.limits { (limits.path, limits.error) = (path, None) } }
        Msg::AddPath => tools.limits.iter_mut().for_each(page::add_path),
        Msg::RemovePath(index) => {
            if let Some(limits) = tools.limits.as_mut().filter(|limits| index < limits.host.allowed_paths.len()) { limits.host.allowed_paths.remove(index); }
        }
        Msg::SaveLimits => {
            let Some(Limits { alias, host, .. }) = tools.limits.take() else { return Task::none() };
            edit_hosts(app, |entries| match entries.get_mut(&alias) {
                Some(entry) => {
                    (entry.allowed_paths, entry.read_only, entry.commands, entry.auto_approve) = (host.allowed_paths, host.read_only, host.commands, host.auto_approve);
                    None
                }
                None => Some(format!("{alias} isn't a Remote host")),
            });
        }
        Msg::CancelLimits => tools.limits = None,
        Msg::OpenShell(host) => return omgui_ui_core::shell::open_remote(app, host),
        Msg::ShowAudit(host) => {
            tools.audit = Some((host.clone(), Vec::new()));
            let read = tools.remote.audit(host.clone());
            let what = format!("Can't read the audit log of {host}");
            return Task::perform(read, move |result| match result {
                Ok(rows) => Message::from(Msg::Audit(host.clone(), rows)),
                Err(error) => Message::Notice(format!("{what}: {error}")),
            });
        }
        Msg::Audit(host, rows) => tools.audit = Some((host, rows)),
        Msg::CloseAudit => tools.audit = None,
        Msg::AnswerPrompt(id, value) => {
            tools.prompts.retain(|prompt| prompt.id != id);
            if !remote::answer(app, id, value) { app.notify("That remote host question is no longer waiting") }
        }
        Msg::PeerFilter(key) => tools.peer_filter = key,
        Msg::Block(key, open) => { tools.open_blocks.insert(key, open); }
        Msg::Expand(tool) => tools.expanded = (tools.expanded.as_ref() != Some(&tool)).then_some(tool),
        Msg::ServersOpened(Shared(registry)) => {
            tools.registry = Some(registry);
            refresh_servers(app);
        }
        Msg::InteropServing(result) => match result {
            Ok(host) => tools.interop.host = Some(host),
            Err(error) => app.notify(format!("Session tools could not start: {error}")),
        },
        Msg::RemoteServing(result) => {
            if let Err(error) = &result { app.notify(format!("The remote server can't serve MCP clients: {error}")) }
            app.tools_mut().remote.http = Some(result);
            refresh_servers(app);
        }
        Msg::HarnessTools(result) => {
            (tools.omp_loading, tools.omp_tools) = (false, Some(result));
            refresh_servers(app);
        }
        Msg::ServersChanged => refresh_servers(app),
        Msg::PromptsChanged => {
            const WAITING: &str = "Remote host question waiting: ";
            let (prompts, new) = remote::sync(app);
            let mut shown = Task::none();
            if let Some(prompt) = prompts.last().filter(|_| new) {
                app.notify(format!("{WAITING}{}", remote::title(&prompt.prompt)));
                app.tools_mut().section = Section::Hosts;
                shown = shell::open_tab(app, TAB);
            } else if prompts.is_empty() && app.shell.notice.as_deref().is_some_and(|notice| notice.starts_with(WAITING)) {
                app.shell.notice = None;
            }
            app.tools_mut().prompts = prompts;
            return shown;
        }
        Msg::Scanned(found, errors) => {
            let names: BTreeSet<&str> = tools.servers.iter().map(|server| server.name.as_str()).collect();
            let usable = found.into_iter().filter(|entry| entry.spec.is_ok());
            tools.imports = Some(usable.map(|found| Import { selected: !names.contains(found.name.as_str()), found, outcome: None }).collect());
            tools.scanning = false;
            if !errors.is_empty() { app.notify(format!("Some entries can't be imported: {}", errors.join("; "))) }
        }
        Msg::Imported(report) => {
            for entry in report.entries {
                let import = tools.imports.iter_mut().flatten().find(|import| import.found.app == entry.app && import.found.file == entry.file && import.found.name == entry.name);
                if let Some(import) = import {
                    import.selected &= !matches!(&entry.outcome, Outcome::Imported(_));
                    import.outcome = Some(entry.outcome);
                }
            }
            refresh_servers(app);
        }
        Msg::Done(result) => {
            if let Ok(Some(notice)) | Err(notice) = result { app.notify(notice) }
            refresh_servers(app);
        }
    }
    Task::none()
}

pub fn answer_card(app: &mut App, session: &SessionId, decision: NodeId, answer: &Answer) -> Option<Result<(), String>> {
    app.sessions().get(session.as_str())?.dom.get(decision).filter(|node| remote::is_card(node))?;
    let result = remote::answer_card(app, session, decision, answer);
    if let Err(error) = &result { app.notify(error.clone()) }
    Some(result)
}

pub fn forget_session(app: &App, id: &str) {
    app.tools().interop.forget(id);
    app.tools().remote.forget(id);
}

pub fn changed(app: &mut App, change: &Change) -> Task<Message> {
    let delegation = interop::changed(app, change);
    let jam = jam::changed(app, change);
    match change {
        Change::Loaded(id) => remote::cancel_stale(app, id),
        Change::Closed(id) => forget_session(app, id.as_str()),
        _ => {}
    }
    Task::batch([delegation, jam, match change {
        Change::Activated(_) | Change::Loaded(_) | Change::Closed(_) => load_omp_tools(app),
        _ => Task::none(),
    }])
}

fn session_settings(app: &App, config: &SessionConfig) -> ProjectTools {
    app.services.config.load().unwrap_or_default().project_tools(config.project.as_deref().unwrap_or_default())
}

fn bridge_spec(app: &App, config: &SessionConfig, settings: &ProjectTools) -> Option<McpServerSpec> {
    let (program, exe) = (omp(app)?, std::env::current_exe().ok()?);
    let mut bridge = OmpBridgeConfig::new(config.cwd.clone(), app.services.dirs.data.join("omp-bridge").join(&config.session_id));
    bridge.program = program;
    bridge.tools.retain(|tool| settings.mcp_tool_enabled(bridge::SERVER_NAME, tool));
    (!bridge.tools.is_empty()).then(|| bridge.session_spec(&exe, &["omp-bridge"]))
}

fn interop_inject(app: &App, harness: &str) -> bool {
    app.services.config.load().is_ok_and(|config| config.interop.inject(harness))
}

pub fn contribute(app: &App, config: &mut SessionConfig, target: &Target<'_>) {
    let capabilities = &target.capabilities;
    if !capabilities.mcp_servers && !capabilities.host_tools { return }
    let settings = session_settings(app, config);
    for name in omgui_mcp::session_disabled_tools(&settings) { if !config.disabled_tools.contains(&name) { config.disabled_tools.push(name) } }
    if interop_inject(app, target.harness) {
        let parent = app.sessions().get(target.session.as_str()).and_then(|session| {
            session.dom.root().and_then(|root| root.str_attr(omgui_core::attr::PARENT_SESSION)).map(str::to_owned)
        });
        app.tools().interop.register(config, target, parent, app.services.config.clone());
    }
    if !capabilities.mcp_servers { return }
    config.mcp_servers.extend(app.services.node.mcp.specs().iter().filter(|spec| spec.enabled && spec.name != "loa").map(|spec| McpServerSpec { name: spec.name.clone(), transport: spec.transport.clone() }));
    if let Some(Ok(http)) = &app.tools().remote.http { config.mcp_servers.push(http.session_spec(&config.session_id)) }
    if target.harness != OMP && let Some(spec) = bridge_spec(app, config, &settings) { config.mcp_servers.push(spec) }
}

pub fn host_tools(app: &App, base: &SessionConfig, target: &Target<'_>) -> Vec<ToolSpec> {
    if !target.capabilities.host_tools || target.capabilities.mcp_servers { return Vec::new() }
    let settings = session_settings(app, base);
    let filter: Arc<omgui_mcp::Filter> = Arc::new(move |server, tool| settings.mcp_tool_enabled(server, tool));
    let mut tools = omgui_mcp::host_tools(&app.services.node.mcp, filter.clone());
    if interop_inject(app, target.harness) { tools.extend(app.tools().interop.tools(app.services.config.clone())); }
    tools.extend(app.tools().remote.tools.iter().filter(|spec| filter(omgui_remote::SERVER_NAME, &spec.name)).cloned());
    tools
}

fn delegation_source_cwd(app: &App, parent: &str) -> Option<PathBuf> {
    use std::ops::ControlFlow::{Break, Continue};

    let mut current = parent.to_owned();
    let mut visited = BTreeSet::new();
    loop {
        let step = interop::session_tools::with_local_dom(app, &current, |dom| {
            let root = dom.root()?;
            // The app cannot reconstruct non-OMP filesystem restrictions from a journal.
            if root.str_attr(attr::HARNESS) != Some(OMP) { return None; }
            // Detached workers keep their policy lineage. Ordinary forks are not delegations.
            if root.attr(attr::DELEGATED_ACCESS).is_some() || root.attr(attr::PARENT_CALL).is_some() {
                root.int_attr(attr::PARENT_CALL)?;
                return Some(Continue(root.str_attr(attr::PARENT_SESSION)?.to_owned()));
            }
            let cwd = PathBuf::from(root.str_attr(attr::CWD)?);
            cwd.is_absolute().then_some(Break(cwd))
        })??;
        match step {
            Break(cwd) => return Some(cwd),
            Continue(parent) => {
                visited.insert(current);
                if visited.contains(&parent) { return None; }
                current = parent;
            }
        }
    }
}

pub fn contribute_delegated(app: &App, config: &mut SessionConfig, target: &Target<'_>, parent: Option<String>) {
    config.delegation_source_cwd = parent.as_deref().and_then(|parent| delegation_source_cwd(app, parent));
    for name in session_settings(app, config).disabled_tools {
        if !config.disabled_tools.contains(&name) { config.disabled_tools.push(name); }
    }
    // Only app-owned interop is available under the delegated access ceiling.
    if target.capabilities.host_tools && !target.capabilities.mcp_servers && interop_inject(app, target.harness) {
        app.tools().interop.register(config, target, parent, app.services.config.clone());
        let settings = app.services.config.clone();
        let tools = if interop::starting_child(app, target.session.as_str()) {
            app.tools().interop.delegated_tools(settings)
        } else {
            app.tools().interop.tools(settings)
        };
        config.host_tools.extend(tools);
    }
}

pub fn answer_delegated_question(app: &mut App, id: &SessionId, decision: NodeId, answer: &Answer) -> Option<Result<(), String>> {
    interop::launch_review::answer_card(app, id, decision, answer)
        .or_else(|| interop::child_decisions::answer_card(app, id, decision, answer))
}

pub fn finish_delegation(app: &mut App, id: &str, status: omgui_core::JobStatus, text: String) -> Task<Message> {
    let delegation = interop::finish(app, id, status, text);
    let jam = if status == omgui_core::JobStatus::Error { jam::runner::send_failed(app, id) } else { Task::none() };
    Task::batch([delegation, jam])
}

pub fn release_delegation_results(app: &mut App, id: &omgui_bus::SessionId) -> Task<Message> {
    let delegation = interop::release_ready(app, id);
    let notice = jam::runner::release(app, id).unwrap_or_else(|| jam::release(app, id));
    Task::batch([delegation, notice, jam::pings::release_blocked(app, id)])
}

pub fn reserve_delegated_turn(app: &mut App, id: &str) -> Result<(), &'static str> { interop::reserve_turn(app, id) }

pub fn starting_delegation(app: &App, id: &str) -> bool { interop::starting_child(app, id) }

pub fn detach_delegation(app: &mut App, parent: &str, id: &str) -> Task<Message> { interop::detach(app, parent, id) }

pub fn close_delegations(app: &mut App, id: &str) -> Task<Message> { interop::closing(app, id) }

pub fn is_active_child(app: &App, parent: &str, id: &str) -> bool { interop::is_active_child(app, parent, id) }

pub fn cancel_delegation(app: &mut App, parent: &str, id: &str) -> Task<Message> { interop::cancel(app, parent, id) }

pub fn begin_delegated_send(app: &mut App, id: &str) -> Option<DelegatedSend> { interop::begin_send(app, id) }

pub fn opens_current_turn(send: &DelegatedSend, app: &App, id: &str) -> bool { interop::opens_current_turn(send, app, id) }

pub fn subscription(app: &App) -> Subscription<Message> {
    let (mcp, queue) = (app.services.node.mcp.clone(), Arc::clone(&app.tools().remote.queue));
    Subscription::batch([
        app.tools().interop.subscription(),
        jam::subscription(app),
        watch("tools.mcp", move || mcp.events(), |_| Some(Message::from(Msg::ServersChanged))),
        watch(PtrKey(&app.tools().remote.queue), move || queue.subscribe(), |()| Some(Message::from(Msg::PromptsChanged))),
    ])
}

pub fn view_tab<'a>(app: &'a App, id: &str) -> Option<Element<'a, Message>> { (id == TAB).then(|| page::view(app)) }

pub fn plugins_cwd_changed(app: &mut App) -> Task<Message> { plugins::cwd_changed(app) }

#[cfg(test)]
mod tests {
    use super::page::{self, Draft};
    use omgui_contracts::harness::McpTransport;

    #[test]
    fn server_and_host_forms_save_domain_specs() {
        let mut server = Draft::new(true);
        server.values.insert("name", "tools".into());
        for (http, key, value, error) in [
            (false, "command", "FOO=bar tool 'one two'", None),
            (false, "command", "FOO=bar", Some("the command line is empty")),
            (true, "url", "https://localhost:445/mcp", None),
            (true, "url", "file:///local", Some("the scheme must be http or https")),
        ] {
            server.http = http;
            server.values.insert(key, value.into());
            match page::server_spec(&server, std::iter::empty::<&str>()) {
                Err(errors) => assert!(errors.get(key).zip(error).is_some_and(|(message, expected)| message.ends_with(expected))),
                Ok(spec) => {
                    assert!(error.is_none());
                    match spec.transport {
                        McpTransport::Stdio { command, args, env } => assert_eq!((command.as_str(), args[0].as_str(), env["FOO"].as_str()), ("tool", "one two", "bar")),
                        McpTransport::Http { url, .. } => assert_eq!(url, value),
                    }
                }
            }
        }
        let mut host = Draft::new(false);
        host.values.extend([("alias", "build".into()), ("hostname", "build.internal".into()), ("port", "2222".into())]);
        let (alias, saved) = page::host(&host, &Default::default()).unwrap();
        assert_eq!((alias.as_str(), saved.host.as_str(), saved.port), ("build", "build.internal", Some(2222)));
        assert!(saved.read_only && !saved.commands && !saved.auto_approve && saved.allowed_paths.is_empty());
        let mut limits = super::Limits { alias, host: saved, path: String::new(), error: None };
        for (path, error) in [(" /srv ", None), ("/srv", Some("path is already allowed")), ("srv", Some("path must start with '/' or '~'"))] {
            limits.path = path.into();
            page::add_path(&mut limits);
            assert_eq!((limits.host.allowed_paths.as_slice(), limits.error), (&["/srv".to_owned()][..], error));
        }
    }
}
