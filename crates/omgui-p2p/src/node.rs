use crate::agent_store::AgentStore;
use crate::auth::{GrantInfo, GrantService};
use crate::discovery::{Availability, Mdns, NearbyPeer, scan_tailnet};
use crate::history::HistoryStore;
use crate::peers_db::{DiscoverySource, PeerDirectory, PeerInfo};
use crate::protocols::agent::{self, AgentReply, AgentRequest, AgentSubmission};
use crate::protocols::extra::AddedProtocol;
use crate::protocols::folder::{FolderEntry, SharedFolder};
use crate::protocols::session::{RemoteSession, RemoteView};
use crate::protocols::{PROTOCOLS, control, extra, folder, handler, session};
use crate::sessions::Sessions;
use crate::transport::{Connection, Net, RelayConfig, Router, Stream, TransportKind};
use crate::wire::{self, Control, GrantDelivery, GrantRevocation, Hello, ProtocolVersion};
use crate::{DEFAULT_PORT, NodeId, projection};
use futures::FutureExt;
use omgui_session::library::Library;
use omgui_trust::{Action, GrantId, GrantSpec, GrantStore, KeySource, NodeIdentity, PublicKey, Resource, Scope};
use omgui_util::LockExt;
use omgui_util::error::{Context, Errc, Error, Result, fail};
use omgui_util::exec::which;
use omgui_util::time::now_ms;
use std::collections::{HashMap, HashSet};
use std::net::{Ipv4Addr, SocketAddr};
use std::path::{Path, PathBuf};
use std::str::FromStr;
use std::sync::{Arc, Mutex, Weak};
use std::time::Duration;
use tokio::sync::broadcast;
use tokio::task::JoinHandle;

pub fn resource_label(resource: &Resource) -> String {
    match resource {
        Resource::FutureSessions { .. } => "Every future session".into(),
        Resource::Project { id } => format!("Project {id}"),
        Resource::Folder { path } => format!("Folder {path}"),
        Resource::Sandbox => "Sandbox on this node".into(),
        Resource::Ssh { host } => format!("SSH {host}"),
        Resource::Surface { uri } => format!("Surface {uri}"),
        Resource::Session { id } => format!("Session {id}"),
        Resource::Prompt { session, turn } => format!("Prompt {} of session {session}", turn.0),
        Resource::PersonalAgent => "Personal agent".into(),
        Resource::RunHistory { agent, run_id } if omgui_trust::is_file_tree(run_id) => format!("File workspace {run_id} on {agent}"),
        Resource::RunHistory { agent, run_id } => format!("Run history {run_id} on agent {agent}"),
    }
}

pub(crate) const CALL_TIMEOUT: Duration = Duration::from_secs(5);

pub fn local_protocols() -> Vec<String> { PROTOCOLS.iter().map(|p| String::from_utf8_lossy(p.label).into_owned()).collect() }

pub fn data_dir(app_data: &Path) -> PathBuf { app_data.join("node") }

#[derive(Clone, Debug)]
pub struct NodeConfig {
    pub data_dir: PathBuf,
    pub bind: SocketAddr,
    pub relay: RelayConfig,
    pub mdns: bool,
    pub tailscale: Option<PathBuf>,
    pub name: String,
    pub app_version: String,
    pub presence_interval: Duration,
    pub renew_margin_ms: i64,
}

impl NodeConfig {
    pub fn new(data_dir: impl Into<PathBuf>, name: impl Into<String>, app_version: impl Into<String>) -> Self {
        Self {
            data_dir: data_dir.into(),
            bind: SocketAddr::from((Ipv4Addr::UNSPECIFIED, DEFAULT_PORT)),
            relay: RelayConfig::Off,
            mdns: true,
            tailscale: which("tailscale"),
            name: name.into(),
            app_version: app_version.into(),
            presence_interval: Duration::from_secs(30),
            renew_margin_ms: 3 * 60_000,
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Endpoint {
    Stopped,
    Starting,
    Listening { udp: Vec<SocketAddr>, tcp: SocketAddr },
    Failed(String),
}

#[derive(Clone, Debug)]
pub struct NodeStatus {
    pub key: NodeId,
    pub name: String,
    pub app_version: String,
    pub key_source: KeySource,
    pub endpoint: Endpoint,
    pub mdns: Availability,
    pub tailscale: Availability,
}

#[derive(Clone, Debug)]
pub enum NodeEvent {
    Changed,
    PromptRequested { peer: NodeId, session: String, text: String },
    AnswerRequested { peer: NodeId, session: String, decision: omgui_core::NodeId, values: Vec<String>, reason: Option<String> },
}

#[derive(Clone)]
pub struct Node(pub(crate) Arc<Inner>);

pub(crate) struct Inner {
    config: NodeConfig,
    key: NodeId,
    pub(crate) peers: PeerDirectory,
    pub(crate) grants: GrantService,
    pub(crate) agent: AgentStore,
    pub(crate) history: HistoryStore,
    pub(crate) runners: crate::runner::RunnerService,
    pub(crate) placement_wake: Arc<tokio::sync::Notify>,
    pub(crate) sessions: Sessions,
    remote: Mutex<HashMap<NodeId, Vec<RemoteSession>>>,
    net: Mutex<Option<Arc<Net>>>,
    state: Mutex<State>,
    events: broadcast::Sender<NodeEvent>,
}

struct State {
    status: NodeStatus,
    added: Vec<AddedProtocol>,
    tasks: Vec<JoinHandle<()>>,
}

fn timed_out(what: &str) -> Error { Error::new(Errc::Timeout, format!("{what} timed out")) }

fn not_running() -> Error { Error::new(Errc::Closed, "the peer endpoint is not running") }

impl Node {
    pub fn open(config: NodeConfig, identity: &NodeIdentity, key_source: KeySource, library: Arc<Library>, grants: Arc<GrantStore>) -> Result<Self> {
        std::fs::create_dir_all(&config.data_dir).with_context(|| config.data_dir.display())?;
        let key = NodeId::try_from(identity.public_key()).map_err(|e| Error::new(Errc::InvalidArgument, format!("not a node key: {e}")))?;
        let tailscale = match &config.tailscale {
            Some(path) => Availability::Active(format!("{} found; scan to look for nodes", path.display())),
            None if which("tailscale").is_some() => Availability::Off("turned off".into()),
            None => Availability::Off("tailscale is not installed".into()),
        };
        let mdns = Availability::Off(if config.mdns { "starts with the endpoint" } else { "turned off" }.into());
        let status = NodeStatus { key, name: config.name.clone(), app_version: config.app_version.clone(), key_source, endpoint: Endpoint::Stopped, mdns, tailscale };
        Ok(Self(Arc::new(Inner {
            peers: PeerDirectory::open(&config.data_dir.join("peers.sqlite"))?,
            agent: AgentStore::open(&config.data_dir.join("agent.sqlite"), key)?,
            history: HistoryStore::open(&config.data_dir.join("history.sqlite"), identity)?,
            runners: Default::default(),
            placement_wake: Default::default(),
            grants: GrantService::new(grants, identity.clone(), config.renew_margin_ms),
            sessions: Sessions::new(library),
            remote: Mutex::default(),
            config,
            key,
            net: Mutex::new(None),
            state: Mutex::new(State { status, added: Vec::new(), tasks: Vec::new() }),
            events: broadcast::channel(256).0,
        })))
    }

    pub fn key(&self) -> NodeId { self.0.key }
    pub fn config(&self) -> &NodeConfig { &self.0.config }
    pub fn status(&self) -> NodeStatus { self.0.state.locked().status.clone() }
    pub fn authorizer(&self) -> Arc<dyn omgui_bus::Authorize> { self.0.grants.access.clone() }
    pub fn grant_store(&self) -> &Arc<GrantStore> { &self.0.grants.store }
    pub fn events(&self) -> broadcast::Receiver<NodeEvent> { self.0.events.subscribe() }
    pub(crate) fn emit(&self, event: NodeEvent) { let _ = self.0.events.send(event); }
    pub(crate) fn changed(&self) { self.emit(NodeEvent::Changed) }
    pub(crate) fn network(&self) -> Result<Arc<Net>> { self.0.net.locked().clone().ok_or_else(not_running) }

    fn status_with(&self, change: impl FnOnce(&mut NodeStatus)) {
        change(&mut self.0.state.locked().status);
        self.changed();
    }

    pub async fn start(&self) -> Result<()> {
        if self.0.net.locked().is_some() {
            return Ok(());
        }
        self.status_with(|s| s.endpoint = Endpoint::Starting);
        let weak = Arc::downgrade(&self.0);
        let mut router = Router::default();
        for protocol in PROTOCOLS {
            router.0.insert(protocol.label.to_vec(), handler(weak.clone(), protocol.serve));
        }
        let added = self.0.state.locked().added.clone();
        for protocol in added {
            let serve = handler(weak.clone(), {
                let protocol = protocol.clone();
                move |node, conn, stream| extra::serve(node, conn, stream, protocol.clone()).boxed()
            });
            router.0.insert(protocol.label(), serve);
        }
        let (config, seed) = (&self.0.config, *self.0.grants.identity.secret_bytes());
        let net = match Net::bind(seed, config.bind, config.relay.clone(), router).await {
            Ok(net) => net,
            Err(error) => {
                self.status_with(|s| s.endpoint = Endpoint::Failed(error.to_string()));
                return Err(error);
            }
        };
        let (udp, tcp) = net.local_addrs();
        *self.0.net.locked() = Some(Arc::new(net));
        let mut tasks = vec![tokio::spawn(background(weak.clone(), config.presence_interval)),
            tokio::spawn(crate::runner::dispatcher(weak.clone(), self.0.placement_wake.clone()))];
        self.0.placement_wake.notify_one();
        let mdns = if !config.mdns {
            Availability::Off("turned off".into())
        } else {
            match Mdns::start(self.0.key, udp.first().map_or(0, SocketAddr::port), tcp.port(), &config.name) {
                Ok(mdns) => {
                    tasks.push(tokio::spawn(discover(weak, mdns)));
                    Availability::Active("announcing and browsing on the LAN".into())
                }
                Err(error) => Availability::Failed(error.to_string()),
            }
        };
        self.0.state.locked().tasks = tasks;
        self.status_with(|s| (s.endpoint, s.mdns) = (Endpoint::Listening { udp, tcp }, mdns));
        Ok(())
    }

    pub async fn stop(&self) {
        std::mem::take(&mut self.0.state.locked().tasks).iter().for_each(JoinHandle::abort);
        let net = self.0.net.locked().take();
        if let Some(net) = net {
            net.close().await;
        }
        self.0.peers.clear_transports();
        self.status_with(|s| {
            s.endpoint = Endpoint::Stopped;
            if matches!(s.mdns, Availability::Active(_)) {
                s.mdns = Availability::Off("stopped with the endpoint".into());
            }
        });
    }

    pub fn parse_key(text: &str) -> Result<NodeId> {
        let text = text.trim();
        let key = PublicKey::from_str(text.strip_prefix("ed25519/").unwrap_or(text)).ok().and_then(|key| NodeId::try_from(key).ok());
        key.ok_or_else(|| Error::new(Errc::InvalidArgument, format!("not a node key: {text:?}")))
    }

    pub async fn add_peer(&self, key: &str, address: Option<&str>) -> Result<()> {
        let key = Self::parse_key(key)?;
        if key == self.0.key {
            return fail(Errc::InvalidArgument, "this is this node's own key");
        }
        let addresses = match address.map(str::trim).filter(|a| !a.is_empty()) {
            Some(address) => resolve(address).await?,
            None => self.0.peers.hints(&key),
        };
        let name = self.0.peers.nearby().into_iter().find(|n| n.key == key).and_then(|n| n.name);
        self.0.peers.save(&key, name.as_deref(), &addresses, DiscoverySource::Manual)?;
        self.changed();
        self.probe(key).await;
        Ok(())
    }

    pub async fn add_nearby(&self, key: &str) -> Result<()> {
        let key = Self::parse_key(key)?;
        self.0.peers.save_nearby(&key)?;
        self.changed();
        self.probe(key).await;
        Ok(())
    }

    pub fn rename_peer(&self, key: &str, name: &str) -> Result<()> { self.known(key, |node, key| node.0.peers.rename(key, name.trim())) }

    pub fn remove_peer(&self, key: &str) -> Result<()> {
        self.known(key, |node, key| {
            node.0.remote.locked().remove(key);
            node.0.peers.remove(key)
        })
    }

    fn known(&self, key: &str, change: impl FnOnce(&Self, &NodeId) -> bool) -> Result<()> {
        let key = Self::parse_key(key)?;
        if !change(self, &key) {
            return fail(Errc::NotFound, format!("unknown peer {key}"));
        }
        self.changed();
        Ok(())
    }

    pub fn peers(&self) -> Vec<PeerInfo> { self.0.peers.list() }
    pub fn nearby(&self) -> Vec<NearbyPeer> { self.0.peers.nearby() }
    pub fn peer_name(&self, key: &NodeId) -> String { self.0.peers.name(key) }

    pub async fn refresh_presence(&self) {
        let mut probes = tokio::task::JoinSet::new();
        for peer in self.0.peers.keys() {
            let node = self.clone();
            probes.spawn(async move { node.probe(peer).await });
        }
        while probes.join_next().await.is_some() {}
    }

    async fn probe(&self, peer: NodeId) {
        if let Err(error) = self.control_call(peer, control::presence()).await {
            tracing::debug!(%peer, %error, "peer unreachable");
            self.0.peers.offline(&peer);
            return self.changed();
        }
        self.deliver_waiting(peer).await;
        if self.0.grants.holds_from(&peer) {
            let _ = self.list_remote(&peer.to_string()).await;
        } else if self.0.remote.locked().remove(&peer).is_some() {
            self.changed();
        }
    }

    pub(crate) fn observe(&self, peer: NodeId, hello: &Hello, kind: TransportKind) {
        self.0.peers.observe(peer, hello, kind);
        self.changed();
    }

    pub(crate) fn hello(&self) -> Hello {
        let protocols = local_protocols().into_iter().filter_map(|label| {
            let (name, version) = label.rsplit_once('/')?;
            Some(ProtocolVersion { name: name.to_owned(), version: version.parse().ok()? })
        });
        Hello { app_version: self.0.config.app_version.clone(), protocols: protocols.collect(), name: self.0.config.name.clone() }
    }

    pub(crate) async fn dial(&self, peer: NodeId, label: &[u8]) -> Result<Connection> {
        let (net, hints) = (self.network()?, self.0.peers.hints(&peer));
        tokio::time::timeout(CALL_TIMEOUT, net.dial(peer, &hints, label)).await.map_err(|_| timed_out("dialing the peer"))?
    }

    pub(crate) async fn control_call(&self, peer: NodeId, request: Control) -> Result<Control> {
        let conn = self.dial(peer, wire::CONTROL).await?;
        let answer = tokio::time::timeout(CALL_TIMEOUT, control::call(self, &conn, request)).await;
        conn.close(0, b"done");
        answer.map_err(|_| timed_out("the control request"))?
    }

    pub async fn scan_tailscale(&self) -> Result<usize> {
        let executable = self.0.config.tailscale.clone().ok_or_else(|| Error::new(Errc::Unsupported, "tailscale is not installed"))?;
        let port = match (self.0.config.bind.port(), self.status().endpoint) {
            (0, Endpoint::Listening { tcp, .. }) => tcp.port(),
            (0, _) => return Err(not_running()),
            (port, _) => port,
        };
        let found = scan_tailnet(&executable, port, |address| control::probe(self, address)).await.map(|found| {
            let others: Vec<NearbyPeer> = found.into_iter().filter(|peer| peer.key != self.0.key).collect();
            let count = others.len();
            others.into_iter().for_each(|peer| self.0.peers.found(peer));
            count
        });
        self.status_with(|s| {
            s.tailscale = match &found {
                Ok(count) => Availability::Active(format!("last scan found {count} node{}", if *count == 1 { "" } else { "s" })),
                Err(error) => Availability::Failed(error.to_string()),
            }
        });
        found
    }

    pub async fn issue_grant(&self, holder: &str, scopes: Vec<Scope>, until_ms: Option<i64>, reshare: bool) -> Result<GrantId> {
        let (holder, now) = (Self::parse_key(holder)?, now_ms());
        let ttl_ms = until_ms.map_or(omgui_trust::DEFAULT_TTL_MS, |until| (until - now).min(omgui_trust::DEFAULT_TTL_MS));
        let grants = &self.0.grants;
        let enrolled_runner = scopes.iter().any(|s| s.resource == Resource::PersonalAgent && s.actions.contains(&Action::Run));
        let issued = grants.store.issue(&grants.identity, PublicKey::from(holder), GrantSpec { scopes, ttl_ms, reshare, until_ms }, now)?;
        self.changed();
        self.deliver(holder, &issued.id, issued.token).await;
        if enrolled_runner { self.0.placement_wake.notify_one(); }
        Ok(issued.id)
    }

    pub async fn renew_grant(&self, id: &GrantId, until_ms: Option<i64>) -> Result<()> {
        let issued = self.0.grants.store.extend(&self.0.grants.identity, id, until_ms, now_ms())?;
        self.changed();
        if let Ok(holder) = NodeId::try_from(issued.holder) {
            self.deliver(holder, id, issued.token).await;
        }
        Ok(())
    }

    pub async fn revoke_grant(&self, id: &GrantId) -> Result<()> {
        let grants = &self.0.grants;
        grants.store.revoke(&grants.key(), id, now_ms())?;
        grants.undelivered.locked().remove(id);
        self.changed();
        let holder = grants.store.issued()?.into_iter().find(|g| &g.id == id).and_then(|g| NodeId::try_from(g.holder).ok());
        if let Some(holder) = holder {
            let notice = Control::GrantRevocation(GrantRevocation { grant_id: id.as_str().as_bytes().to_vec() });
            if let Err(error) = self.control_call(holder, notice).await {
                tracing::debug!(%holder, %error, "revocation notice not delivered; the grant ends at its next renewal");
            }
        }
        Ok(())
    }

    async fn deliver(&self, holder: NodeId, id: &GrantId, token: Vec<u8>) {
        let delivered = self.control_call(holder, Control::GrantDelivery(GrantDelivery { token, root: Vec::new() })).await;
        let mut waiting = self.0.grants.undelivered.locked();
        match delivered {
            Ok(_) => waiting.remove(id),
            Err(error) => {
                tracing::debug!(%holder, %error, "grant delivery deferred until the holder answers");
                waiting.insert(id.clone())
            }
        };
    }

    async fn deliver_waiting(&self, peer: NodeId) {
        let grants = &self.0.grants;
        let waiting: HashSet<GrantId> = grants.undelivered.locked().clone();
        let holder = PublicKey::from(peer);
        for record in grants.store.issued().unwrap_or_default().into_iter().filter(|g| g.holder == holder && waiting.contains(&g.id) && g.revoked_ms.is_none()) {
            match grants.store.extend(&grants.identity, &record.id, record.until_ms, now_ms()) {
                Ok(fresh) => self.deliver(peer, &record.id, fresh.token).await,
                Err(error) => {
                    tracing::debug!(id = %record.id, %error, "waiting grant can no longer be delivered");
                    grants.undelivered.locked().remove(&record.id);
                }
            }
        }
    }

    pub async fn renew_due(&self) -> Vec<(GrantId, Result<i64>)> {
        let grants = &self.0.grants;
        let key = grants.key();
        let renew = grants.store.renew_due(&key, grants.renew_margin_ms, now_ms(), |issuer, id| control::renew(self.clone(), issuer, id));
        let outcomes = renew.await.unwrap_or_default();
        if !outcomes.is_empty() {
            self.changed();
        }
        outcomes
    }

    pub fn grants(&self) -> Vec<GrantInfo> { self.0.grants.infos() }

    pub fn resources(&self) -> Vec<(Resource, String)> {
        let sessions = self.0.sessions.list();
        let mut projects: Vec<&str> = sessions.iter().filter_map(|session| session.facts.project.as_deref()).collect();
        projects.sort_unstable();
        projects.dedup();
        let labelled = |resource: Resource| { let label = resource_label(&resource); (resource, label) };
        let mut out = vec![labelled(Resource::FutureSessions { after_ms: 0 }), labelled(Resource::PersonalAgent)];
        out.extend(self.0.history.runs().unwrap_or_else(|e| { tracing::warn!(%e, "could not list local run histories"); Vec::new() }).into_iter().map(|r| labelled(r.resource())));
        out.extend(projects.into_iter().map(|id| labelled(Resource::Project { id: id.to_owned() })));
        for session in &sessions {
            let label = session.label();
            out.push((Resource::Session { id: session.facts.id.clone() }, label.clone()));
            out.extend(session.turns.iter().enumerate().map(|(i, turn)| {
                (Resource::Prompt { session: session.facts.id.clone(), turn: turn.id }, format!("{label} › prompt {}: {}", i + 1, turn.preview))
            }));
        }
        let state = self.0.state.locked();
        if state.added.iter().any(|protocol| protocol.required.0 == Resource::Sandbox) {
            out.push(labelled(Resource::Sandbox));
        }
        let issued = self.0.grants.store.issued().unwrap_or_default().into_iter().filter(|record| record.revoked_ms.is_none());
        let mut folders: Vec<String> = issued.flat_map(|record| record.scopes.unwrap_or_default()).filter_map(|scope| match scope.resource {
            Resource::Folder { path } => Some(path),
            _ => None,
        }).collect();
        folders.sort_unstable();
        folders.dedup();
        out.extend(folders.into_iter().map(|path| labelled(Resource::Folder { path })));
        out
    }

    pub fn add_protocol(&self, protocol: AddedProtocol) {
        let added = &mut self.0.state.locked().added;
        added.retain(|known| known.label() != protocol.label());
        added.push(protocol);
    }

    pub async fn open_stream(&self, peer: NodeId, name: &'static str, version: u32) -> Result<Stream> { extra::open(self, peer, name, version).await }

    /// Make one authenticated exchange with the explicitly addressed authority.
    pub async fn agent_call(&self, agent: NodeId, request: AgentRequest) -> Result<AgentReply> { agent::call(self, agent, request).await }

    pub fn pending_agent_submissions(&self, agent: NodeId) -> Result<Vec<AgentSubmission>> { self.0.agent.pending(agent) }

    pub fn assign_agent_run(&self, run_id: &str, runner: NodeId) -> Result<String> {
        if !self.runner_enrollments()?.get(&runner).is_some_and(|grants| crate::runner::enrolled(self, grants)) {
            return fail(Errc::PermissionDenied, "the runner has no active personal-agent enrollment");
        }
        self.0.agent.assign(run_id, runner)
    }

    fn live_received(&self) -> impl Iterator<Item = (NodeId, Vec<Scope>)> {
        let now = now_ms();
        let grants = self.0.grants.store.received_all().unwrap_or_default();
        grants.into_iter().filter(move |g| g.live(now)).filter_map(|g| Some((NodeId::try_from(g.root).ok()?, g.scopes().unwrap_or_default())))
    }

    pub fn granting_peers(&self, (resource, action): &(Resource, Action)) -> Vec<NodeId> {
        let granting: HashSet<NodeId> = self.live_received()
            .filter(|(_, scopes)| scopes.iter().any(|scope| scope.resource == *resource && scope.actions.contains(action)))
            .map(|(root, _)| root)
            .collect();
        self.peers().into_iter().filter(|peer| peer.online && granting.contains(&peer.key)).map(|peer| peer.key).collect()
    }

    pub fn shared_folders(&self) -> Vec<SharedFolder> {
        let mut out: Vec<SharedFolder> = Vec::new();
        for (peer, scope) in self.live_received().flat_map(|(root, scopes)| scopes.into_iter().map(move |scope| (root, scope))) {
            let Resource::Folder { path } = scope.resource else { continue };
            let can_write = scope.actions.contains(&Action::Write);
            match out.iter_mut().find(|folder| folder.peer == peer && folder.path == path) {
                Some(folder) => folder.can_write |= can_write,
                None => out.push(SharedFolder { peer, path, can_write }),
            }
        }
        out.sort_by(|a, b| a.peer.to_string().cmp(&b.peer.to_string()).then_with(|| a.path.cmp(&b.path)));
        out
    }

    pub async fn list_folder(&self, peer: &str, folder: &str, path: &str) -> Result<Vec<FolderEntry>> { folder::list_remote(self, Self::parse_key(peer)?, folder, path).await }

    pub async fn read_folder_file(&self, peer: &str, folder: &str, path: &str) -> Result<Vec<u8>> { folder::read_remote(self, Self::parse_key(peer)?, folder, path).await }

    pub async fn write_folder_file(&self, peer: &str, folder: &str, path: &str, bytes: &[u8]) -> Result<()> {
        folder::write_remote(self, Self::parse_key(peer)?, folder, path, bytes).await
    }

    pub async fn list_remote(&self, peer: &str) -> Result<Vec<RemoteSession>> {
        let peer = Self::parse_key(peer)?;
        let sessions = session::list(self, peer).await?;
        self.0.remote.locked().insert(peer, sessions.clone());
        self.changed();
        Ok(sessions)
    }

    pub fn remote_sessions(&self) -> Vec<RemoteSession> {
        let mut out: Vec<_> = self.0.remote.locked().values().flatten().cloned().collect();
        out.sort_by(|a, b| b.created_ms.cmp(&a.created_ms).then_with(|| a.id.cmp(&b.id)));
        out
    }

    pub async fn open_remote(&self, peer: &str, session: &str) -> Result<RemoteView> { session::open(self, Self::parse_key(peer)?, session).await }

    pub async fn fork_remote(&self, peer: &str, session: &str) -> Result<String> {
        let view = self.open_remote(peer, session).await?;
        if !view.can(Action::Fork) {
            return fail(Errc::PermissionDenied, "the grant does not allow forking this session");
        }
        let new_id = omgui_util::text::unique(&format!("{session}-fork"));
        projection::fork(self.0.sessions.library.store(), &view.patches(), &new_id, &self.0.key.to_string())?;
        Ok(new_id)
    }
}

async fn background(weak: Weak<Inner>, every: Duration) {
    let mut tick = tokio::time::interval(every);
    loop {
        tick.tick().await;
        let Some(node) = weak.upgrade().map(Node) else { break };
        node.refresh_presence().await;
        node.renew_due().await;
        node.0.placement_wake.notify_one();
    }
}

async fn discover(weak: Weak<Inner>, mut mdns: Mdns) {
    while let Some(found) = mdns.next().await {
        let Some(node) = weak.upgrade().map(Node) else { break };
        node.0.peers.found(found);
        node.changed();
    }
}

async fn resolve(address: &str) -> Result<Vec<SocketAddr>> {
    if let Ok(addr) = address.parse::<SocketAddr>() {
        return Ok(vec![addr]);
    }
    let has_port = address.rsplit_once(':').is_some_and(|(_, port)| port.parse::<u16>().is_ok());
    let target = if has_port { address.to_owned() } else { format!("{address}:{DEFAULT_PORT}") };
    let invalid = |reason: String| Error::new(Errc::InvalidArgument, format!("invalid address {address:?}: {reason}"));
    let found: Vec<SocketAddr> = tokio::net::lookup_host(&target).await.map_err(|e| invalid(e.to_string()))?.collect();
    if found.is_empty() { Err(invalid("no addresses".into())) } else { Ok(found) }
}
