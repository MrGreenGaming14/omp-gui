mod conversation;
mod panel;
mod recovery;

use std::net::{Ipv4Addr, SocketAddr};
use std::sync::Arc;

use iced::widget::{button, column, container, row, scrollable, text_editor};
use iced::{Alignment, Element, Fill, Subscription, Task};
use omgui_bus::SessionId;
use omgui_contracts::harness::{Answer, Prompt};
use omgui_p2p::{AgentReply, AgentRequest, Endpoint, FolderEntry, Node, NodeConfig, NodeEvent, NodeId, RelayConfig, RemoteView};
use omgui_settings::app::Relay;
use omgui_trust::{GrantId, Resource};
use omgui_util::error::{Errc, Error, Result};

use crate::app::{App, Message};
use crate::commands::Command;
use crate::kit::icons::{Icon, tinted};
use crate::kit::style::{self, ButtonKind, Tone};
use crate::kit::text::format_bytes;
use crate::kit::theme::{LayoutRole, SpaceRole, TextRole, sp, text_size as ts, tokens, width};
use crate::kit::widgets::{card, icon_button, label, text_button};
use crate::sessions::{self, Change};
use crate::shell;
use crate::watch::watch;
use crate::decisions;
use panel::{Confirm, Edit, Panel};

const TAB: &str = "peers";
const SCREEN: &str = "peers";

type Answered<T> = std::result::Result<T, String>;

#[derive(Clone, Debug)]
pub enum Msg {
    Started(Answered<()>),
    Node(NodeEvent),
    Done(Answered<Outcome>),
    Resources(Vec<(Resource, String)>),
    Stopped,
    Edit(Edit),
    AddPeer,
    AddNearby(String),
    Copy(String),
    Confirm,
    SaveRename,
    SubmitGrant,
    RenewGrant(String),
    Check,
    ScanTailnet,
    ConnectAgent(NodeId),
    OpenAgent(NodeId),
    Conversation(conversation::Msg),
    Recovery(recovery::Msg),
    OpenRemote { peer: String, session: String },
    ForkRemote { peer: String, session: String },
    Browse { peer: String, folder: String },
    Enter(String),
    Crumb(usize),
    Refresh,
    Listed(String, Answered<Vec<FolderEntry>>),
    OpenFile(String),
    Opened(String, Answered<Vec<u8>>),
    EditFile(text_editor::Action),
    Save,
    Saved(String, Answered<()>),
    CloseFile,
    CloseFolder,
}

#[derive(Clone, Debug)]
pub enum Outcome {
    Done,
    Notice(String),
    AgentVerified(NodeId, Vec<omgui_trust::Action>),
    Opened(Arc<RemoteView>),
    Forked(String),
    Folder { peer: String, folder: String, entries: Vec<FolderEntry>, can_write: bool },
}

#[derive(Default)]
pub struct State {
    panel: Panel,
    generation: u64,
    folder: Option<Browser>,
    conversation: conversation::State,
}

enum Preview {
    Text(text_editor::Content),
    Binary(usize),
}

struct OpenFile {
    path: String,
    preview: Preview,
    dirty: bool,
    saving: bool,
}

struct Browser {
    peer: String,
    peer_name: String,
    folder: String,
    path: String,
    entries: Vec<FolderEntry>,
    can_write: bool,
    file: Option<OpenFile>,
    loading: bool,
}

fn own(msg: Msg) -> Message { Message::Peers(msg) }

pub const COMMANDS: &[Command] = &[
    Command::new("peers.copy_key", "Copy this node's key", "Peers", |app, _| {
        app.notify("Key copied");
        iced::clipboard::write(app.services.node.key.clone())
    }),
    Command::new("peers.refresh", "Check peers now", "Peers", |app, _| update(app, Msg::Check)),
    Command::new("peers.scan_tailnet", "Scan the tailnet for nodes", "Peers", |app, _| update(app, Msg::ScanTailnet)),
    Command::new("peers.restart", "Restart the peer endpoint with the network settings", "Peers", |app, _| restart(app)),
];

pub fn boot(app: &mut App) -> Task<Message> { open_node(app) }

fn node_config(app: &mut App) -> NodeConfig {
    let network = app.read_config("network settings, using the defaults").unwrap_or_default().network;
    let mut config = NodeConfig::new(omgui_p2p::data_dir(&app.services.dirs.data), app.services.node.label.clone(), env!("CARGO_PKG_VERSION"));
    config.bind = SocketAddr::from((Ipv4Addr::UNSPECIFIED, network.port));
    config.relay = relay_config(network.relay);
    config.mdns = network.discovery.mdns;
    if !network.discovery.tailscale {
        config.tailscale = None;
    }
    config
}

fn relay_config(relay: Relay) -> RelayConfig {
    match relay {
        Relay::Default | Relay::Off => RelayConfig::Off,
        Relay::Url(url) => RelayConfig::SelfHosted(url),
    }
}

#[cfg(test)]
#[test]
fn configured_relays_require_an_explicit_url() {
    assert_eq!(relay_config(Relay::Default), RelayConfig::Off);
    assert_eq!(relay_config(Relay::Off), RelayConfig::Off);
    let url = "https://relay.example.test".to_owned();
    assert_eq!(relay_config(Relay::Url(url.clone())), RelayConfig::SelfHosted(url));
}

fn open_node(app: &mut App) -> Task<Message> {
    app.peers.generation += 1;
    let config = node_config(app);
    let s = &app.services;
    match Node::open(config, &s.node.identity, s.node.key_source.clone(), Arc::clone(&s.library), Arc::clone(&s.node.grants)) {
        Ok(node) => {
            s.peer.set(Some(node.clone()));
            sync(app);
            Task::batch([Task::perform(async move { node.start().await.map_err(|e| e.to_string()) }, |r| own(Msg::Started(r))), resources(app)])
        }
        Err(error) => {
            s.peer.set(None);
            app.notify(format!("The peer node can't open its stores: {error}"));
            sync(app);
            Task::none()
        }
    }
}

pub fn nodes(app: &App) -> Vec<NodeStatus> {
    let local = &app.services.node;
    let data = &app.peers.panel.data;
    let running = app.services.peer.get().is_some();
    let online = running && data.status.as_ref().is_some_and(|s| matches!(s.endpoint, Endpoint::Listening { .. }));
    let mut nodes = vec![NodeStatus { key: local.key.clone(), name: local.label.clone(), online, local: true }];
    if running {
        nodes.extend(data.peers.iter().map(|peer| NodeStatus { key: peer.key.to_string(), name: data.peer_name(peer.key), online: peer.online, local: false }));
    }
    nodes
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NodeStatus {
    pub key: String,
    pub name: String,
    pub online: bool,
    pub local: bool,
}

pub fn name(app: &App, key: &str) -> String {
    let local = &app.services.node;
    if key == local.key && !local.label.is_empty() {
        return local.label.clone();
    }
    Node::parse_key(key).map_or_else(|_| key.to_owned(), |key| app.services.peer.get().map_or_else(|| key.fmt_short().to_string(), |node| node.peer_name(&key)))
}

pub fn node(app: &App, key: &str) -> NodeStatus {
    nodes(app).into_iter().find(|n| n.key == key).unwrap_or_else(|| NodeStatus { key: key.to_owned(), name: name(app, key), online: false, local: false })
}

fn sync(app: &mut App) {
    if let Some(node) = app.services.peer.get() {
        app.peers.panel.refresh(&node, omgui_util::time::now_ms());
    }
    let shared = std::mem::take(&mut app.peers.panel.data.remote);
    sessions::remote::list(app, &shared);
    app.peers.panel.data.remote = shared;
}

fn resources(app: &mut App) -> Task<Message> {
    if app.services.peer.get().is_none() {
        return Task::none();
    }
    let hosts: Vec<String> = crate::tools::hosts(app).cloned().collect();
    let mcp = app.services.node.mcp.clone();
    Task::perform(async move {
        let labelled = |resource: Resource| { let label = omgui_p2p::resource_label(&resource); (resource, label) };
        let mut resources: Vec<(Resource, String)> = hosts.into_iter().map(|host| labelled(Resource::Ssh { host })).collect();
        for spec in mcp.specs() {
            for (uri, _) in mcp.surfaces(&spec.name).await.unwrap_or_default() {
                resources.push(labelled(Resource::Surface { uri: uri.to_string() }));
            }
        }
        resources
    }, |r| own(Msg::Resources(r)))
}

fn call<F: Future<Output = Result<Outcome>> + Send + 'static>(app: &mut App, work: impl FnOnce(Node) -> F) -> Task<Message> {
    let Some(node) = app.services.peer.get() else {
        app.notify("The peer node isn't running; see the notice from startup");
        return Task::none();
    };
    let work = work(node);
    Task::perform(async move { work.await.map_err(|e| e.to_string()) }, |r| own(Msg::Done(r)))
}

fn done(app: &mut App, outcome: Outcome) -> Task<Message> {
    let mut task = Task::none();
    match outcome {
        Outcome::Done => {}
        Outcome::Notice(notice) => app.notify(notice),
        Outcome::AgentVerified(peer, rights) => app.peers.panel.verified_agent = Some((peer, rights)),
        Outcome::Opened(view) => {
            let name = app.peers.panel.data.peer_name(view.peer());
            app.peers.folder = None;
            conversation::dismiss(app);
            task = sessions::remote::opened(app, view, name);
        }
        Outcome::Forked(id) => {
            task = crate::shell::sidebar::open_session(app, id);
            app.notify("Forked into a session on this node; it runs on this node's harness and keys");
        }
        Outcome::Folder { peer, folder, entries, can_write } => {
            conversation::dismiss(app);
            let peer_name = name(app, &peer);
            app.peers.folder = Some(Browser { peer, peer_name, folder, path: String::new(), entries, can_write, file: None, loading: false });
            task = Task::batch([sessions::remote::close(app), shell::show_screen(app, SCREEN)]);
        }
    }
    sync(app);
    task
}

fn node_event(app: &mut App, event: NodeEvent) -> Task<Message> {
    match event {
        NodeEvent::Changed => {
            sync(app);
            Task::none()
        }
        NodeEvent::PromptRequested { peer, session, text } => {
            let opened = crate::shell::sidebar::open_session(app, session.clone());
            let notice = format!("{} sent a prompt to this session", app.peers.panel.data.peer_name(peer));
            let sent = sessions::send(app, SessionId::from(session), Prompt { text, attachments: Vec::new(), by: peer.to_string() });
            app.notify(notice);
            Task::batch([opened, sent])
        }
        NodeEvent::AnswerRequested { peer, session, decision, values, reason } => {
            decisions::answer(app, SessionId::from(session), decision, Answer { values, reason, by: peer.to_string() })
        }
    }
}

fn restart(app: &mut App) -> Task<Message> {
    app.peers.folder = None;
    conversation::reset(app);
    app.peers.panel.verified_agent = None;
    app.peers.panel.recovery = Default::default();
    let closed = sessions::remote::close(app);
    let stopped = match app.services.peer.get() {
        Some(node) => Task::perform(async move { node.stop().await }, |()| own(Msg::Stopped)),
        None => Task::done(own(Msg::Stopped)),
    };
    app.services.peer.set(None);
    Task::batch([closed, shell::close_screen(app, SCREEN), stopped])
}

fn open_remote(app: &mut App, peer: String, session: String) -> Task<Message> {
    call(app, |node| async move { Ok(Outcome::Opened(Arc::new(node.open_remote(&peer, &session).await?))) })
}

pub fn open_recent(app: &mut App, id: String) -> Task<Message> {
    let Some((peer, session)) = sessions::remote::split(&id) else { return Task::none() };
    if let Some(task) = sessions::remote::show(app, &id) {
        conversation::dismiss(app);
        app.peers.folder = None;
        return task;
    }
    open_remote(app, peer.to_owned(), session.to_owned())
}

fn open_agent(app: &mut App, peer: NodeId) -> Task<Message> {
    shell::windows::close_overlay(app);
    app.peers.folder = None;
    let close = sessions::remote::close(app);
    let show = shell::show_screen(app, SCREEN);
    Task::batch([close, show, conversation::open(app, peer)])
}

pub fn open(app: &mut App) -> Task<Message> {
    let tab = shell::open_tab(app, TAB);
    Task::batch([tab, refresh(app)])
}

pub fn refresh(app: &mut App) -> Task<Message> {
    sync(app);
    resources(app)
}

pub fn update(app: &mut App, msg: Msg) -> Task<Message> {
    use Msg as M;
    match msg {
        M::Started(result) => {
            let _ = app.report("The peer endpoint didn't start", result);
            sync(app);
            if let Some(node) = app.services.peer.get()
                && let Some(Some(peer)) = app.report("Can't restore the active personal agent", node.active_client_agent())
            {
                if app.peers.panel.data.peers.iter().any(|p| p.key == peer) { return open_agent(app, peer); }
                app.report("Can't clear the removed personal agent", node.set_active_client_agent(None));
            }
        }
        M::Node(event) => return node_event(app, event),
        M::Done(Ok(outcome)) => return done(app, outcome),
        M::Done(Err(error)) => {
            app.notify(error);
            sync(app);
        }
        M::Resources(resources) => {
            app.peers.panel.extra = resources;
            sync(app);
        }
        M::Stopped => return open_node(app),
        M::Edit(edit) => app.peers.panel.edit(edit),
        M::AddPeer if app.peers.panel.valid_key() => {
            let panel = &mut app.peers.panel;
            let (key, address) = (std::mem::take(&mut panel.add_key), std::mem::take(&mut panel.add_address));
            return call(app, |node| async move { node.add_peer(key.trim(), Some(address.trim()).filter(|a| !a.is_empty())).await.map(|()| Outcome::Done) });
        }
        M::AddPeer => {}
        M::AddNearby(key) => return call(app, |node| async move { node.add_nearby(&key).await.map(|()| Outcome::Done) }),
        M::Copy(text) => {
            app.notify("Copied to clipboard");
            return iced::clipboard::write(text);
        }
        M::Confirm => match app.peers.panel.take_confirm() {
            Some(Confirm::RemovePeer(key)) => return call(app, |node| async move { node.remove_peer(&key.to_string()).map(|()| Outcome::Done) }),
            Some(Confirm::RevokeGrant(id)) => return call(app, |node| async move { node.revoke_grant(&id).await.map(|()| Outcome::Notice("Grant revoked".into())) }),
            Some(Confirm::Ssh) | None => {}
        },
        M::SaveRename => match app.peers.panel.rename.take() {
            Some((key, name)) if !name.trim().is_empty() => return call(app, |node| async move { node.rename_peer(&key.to_string(), name.trim()).map(|()| Outcome::Done) }),
            _ => {}
        },
        M::SubmitGrant => {
            let Some(grant) = app.services.peer.get().and_then(|node| app.peers.panel.grant(node)) else { return Task::none() };
            return Task::perform(async move { grant.await.map(|()| Outcome::Notice("Grant created".into())).map_err(|e| e.to_string()) }, |r| own(M::Done(r)));
        }
        M::RenewGrant(id) => return call(app, |node| async move {
            let id = GrantId(id);
            let record = node.grant_store().issued()?.into_iter().find(|g| g.id == id).ok_or_else(|| Error::new(Errc::NotFound, "unknown grant"))?;
            let until = record.until_ms.map(|until| omgui_util::time::now_ms().saturating_add((until - record.created_ms).max(60_000)));
            node.renew_grant(&id, until).await.map(|()| Outcome::Notice("Grant renewed".into()))
        }),
        M::Check => return call(app, |node| async move {
            node.refresh_presence().await;
            Ok(Outcome::Done)
        }),
        M::ScanTailnet => return call(app, |node| async move {
            let found = node.scan_tailscale().await?;
            Ok(Outcome::Notice(format!("Tailnet scan found {found} node{}", if found == 1 { "" } else { "s" })))
        }),
        M::ConnectAgent(peer) => {
            app.peers.panel.verified_agent = None;
            return call(app, |node| async move {
                match node.agent_call(peer, AgentRequest::Connect).await? {
                    AgentReply::Connected(rights) => Ok(Outcome::AgentVerified(peer, rights)),
                    _ => Err(Error::new(Errc::Protocol, "expected a personal agent connection reply")),
                }
            });
        }
        M::OpenAgent(peer) => {
            if app.peers.panel.can_open_conversation(peer) { return open_agent(app, peer); }
        }
        M::Conversation(conversation::Msg::Close) => {
            conversation::dismiss(app);
            return shell::close_screen(app, SCREEN);
        }
        M::Conversation(msg) => return conversation::update(app, msg),
        M::Recovery(msg) => return recovery::update(app, msg),
        M::OpenRemote { peer, session } => return open_remote(app, peer, session),
        M::ForkRemote { peer, session } => return call(app, |node| async move { node.fork_remote(&peer, &session).await.map(Outcome::Forked) }),
        M::Browse { peer, folder } => return call(app, |node| async move {
            let entries = node.list_folder(&peer, &folder, "").await?;
            let can_write = node.shared_folders().iter().any(|f| f.peer.to_string() == peer && f.path == folder && f.can_write);
            Ok(Outcome::Folder { peer, folder, entries, can_write })
        }),
        msg => return folder_update(app, msg),
    }
    Task::none()
}

fn join(dir: &str, name: &str) -> String { if dir.is_empty() { name.to_owned() } else { format!("{dir}/{name}") } }

fn ask<T, F>(app: &mut App, path: String, work: impl FnOnce(Node, String, String, String) -> F, done: fn(String, Answered<T>) -> Msg) -> Task<Message>
where
    T: Send + 'static,
    F: Future<Output = Result<T>> + Send + 'static,
{
    let (Some(node), Some(b)) = (app.services.peer.get(), &app.peers.folder) else { return Task::none() };
    let work = work(node, b.peer.clone(), b.folder.clone(), path.clone());
    Task::perform(async move { work.await.map_err(|e| e.to_string()) }, move |result| own(done(path, result)))
}

fn list(app: &mut App, path: String) -> Task<Message> {
    if let Some(b) = &mut app.peers.folder {
        b.loading = true;
    }
    ask(app, path, |node, peer, folder, path| async move { node.list_folder(&peer, &folder, &path).await }, Msg::Listed)
}

fn folder_update(app: &mut App, msg: Msg) -> Task<Message> {
    let Some(b) = &mut app.peers.folder else { return Task::none() };
    let name = b.peer_name.clone();
    match msg {
        Msg::Enter(entry) => {
            let path = join(&b.path, &entry);
            return list(app, path);
        }
        Msg::Crumb(depth) => {
            let path = b.path.split('/').filter(|p| !p.is_empty()).take(depth).collect::<Vec<_>>().join("/");
            return list(app, path);
        }
        Msg::Refresh => {
            let path = b.path.clone();
            return list(app, path);
        }
        Msg::Listed(path, result) => {
            b.loading = false;
            match result {
                Ok(entries) => (b.path, b.entries) = (path, entries),
                Err(e) => app.notify(format!("{name} didn't list the folder: {e}")),
            }
        }
        Msg::OpenFile(entry) => {
            let path = join(&b.path, &entry);
            return ask(app, path, |node, peer, folder, path| async move { node.read_folder_file(&peer, &folder, &path).await }, Msg::Opened);
        }
        Msg::Opened(path, Ok(bytes)) => {
            let size = bytes.len();
            let preview = match String::from_utf8(bytes) {
                Ok(text) if !text.contains('\0') => Preview::Text(text_editor::Content::with_text(&text)),
                _ => Preview::Binary(size),
            };
            b.file = Some(OpenFile { path, preview, dirty: false, saving: false });
        }
        Msg::Opened(path, Err(e)) => app.notify(format!("{name} didn't open {path}: {e}")),
        Msg::EditFile(action) => {
            let edit = action.is_edit();
            if (!edit || b.can_write) && let Some(OpenFile { preview: Preview::Text(content), dirty, .. }) = &mut b.file {
                content.perform(action);
                *dirty |= edit;
            }
        }
        Msg::Save => {
            let can_write = b.can_write;
            let Some(file) = b.file.as_mut().filter(|f| can_write && !f.saving) else { return Task::none() };
            let Preview::Text(content) = &file.preview else { return Task::none() };
            let (bytes, path) = (content.text().into_bytes(), file.path.clone());
            file.saving = true;
            return ask(app, path, move |node, peer, folder, path| async move { node.write_folder_file(&peer, &folder, &path, &bytes).await }, Msg::Saved);
        }
        Msg::Saved(path, result) => {
            if let Some(file) = b.file.as_mut().filter(|f| f.path == path) {
                (file.saving, file.dirty) = (false, file.dirty && result.is_err());
            }
            match result {
                Ok(()) => {
                    app.notify(format!("Saved {path} on {name}"));
                    let shown = app.peers.folder.as_ref().map(|b| b.path.clone()).unwrap_or_default();
                    return list(app, shown);
                }
                Err(e) => app.notify(format!("{name} didn't save {path}: {e}")),
            }
        }
        Msg::CloseFile => b.file = None,
        Msg::CloseFolder => {
            app.peers.folder = None;
            return shell::close_screen(app, SCREEN);
        }
        _ => {}
    }
    Task::none()
}

pub fn changed(app: &mut App, change: &Change) -> Task<Message> {
    if matches!(change, Change::Loaded(_) | Change::TurnStarted { .. } | Change::Closed(_)) {
        sync(app);
    }
    Task::none()
}

pub fn subscription(app: &App) -> Subscription<Message> {
    let events = app.services.peer.get().map_or_else(Subscription::none, |node| {
        let opened = node.clone();
        watch((node.key(), app.peers.generation), move || opened.events(), |event| Some(own(Msg::Node(event.unwrap_or(NodeEvent::Changed)))))
    });
    Subscription::batch([events, conversation::subscription(app)])
}

pub fn view_tab<'a>(app: &'a App, id: &str) -> Option<Element<'a, Message>> { (id == TAB).then(|| app.peers.panel.view().map(own)) }

pub fn view_screen(app: &App) -> Element<'_, Message> {
    match &app.peers.folder {
        Some(browser) => browser_view(browser).map(own),
        None => conversation::view(app).or_else(|| sessions::remote::view(app)).unwrap_or_else(|| iced::widget::Space::new().into()),
    }
}

fn browser_view(b: &Browser) -> Element<'_, Msg> {
    let access = if b.can_write { "read, write" } else { "read only" };
    let title = column![label(b.folder.as_str(), TextRole::Title, Tone::Normal), label(format!("Shared by {} · {access}", b.peer_name), TextRole::Caption, Tone::Muted)];
    let actions = [text_button("Refresh", ButtonKind::Secondary, Some(Msg::Refresh)), icon_button(Icon::X, "Close", Some(Msg::CloseFolder))];
    let header = row![title.spacing(sp(SpaceRole::Xs)).width(Fill)].extend(actions).spacing(sp(SpaceRole::M)).align_y(Alignment::Center);
    let parts: Vec<&str> = b.path.split('/').filter(|part| !part.is_empty()).collect();
    let root = b.folder.rsplit('/').find(|part| !part.is_empty()).unwrap_or(b.folder.as_str());
    let crumbs = std::iter::once(root).chain(parts.iter().copied()).enumerate().map(|(depth, part)| {
        let chevron = (depth > 0).then(|| tinted(Icon::ChevronRight, TextRole::Caption, Tone::Muted));
        let crumb = button(label(part, TextRole::Label, Tone::Normal)).padding(sp(SpaceRole::Xs) / 2.0).style(style::button(ButtonKind::Row { selected: depth == parts.len() }));
        row![].push(chevron).push(crumb.on_press(Msg::Crumb(depth))).align_y(Alignment::Center).into()
    });
    let crumbs = row(crumbs).spacing(sp(SpaceRole::Xs) / 2.0);
    let empty = b.entries.is_empty().then(|| label(if b.loading { "Listing…" } else { "This folder is empty" }, TextRole::Label, Tone::Muted));
    let selected = b.file.as_ref().and_then(|f| {
        let (dir, name) = f.path.rsplit_once('/').unwrap_or(("", f.path.as_str()));
        (dir == b.path).then_some(name)
    });
    let entries = b.entries.iter().map(|entry| {
        let selected = selected == Some(entry.name.as_str());
        let (glyph, detail, message) = match entry.dir {
            true => (Icon::Folder, String::new(), Msg::Enter(entry.name.clone())),
            false => (Icon::FileText, format_bytes(entry.size), Msg::OpenFile(entry.name.clone())),
        };
        let content = row![tinted(glyph, TextRole::Body, Tone::Muted), label(entry.name.as_str(), TextRole::Label, Tone::Normal).width(Fill), label(detail, TextRole::Caption, Tone::Muted)];
        button(content.spacing(sp(SpaceRole::S)).align_y(Alignment::Center)).width(Fill).padding([sp(SpaceRole::Xs), sp(SpaceRole::S)]).style(style::button(ButtonKind::Row { selected })).on_press(message).into()
    });
    let list = column![].push(empty).extend(entries).spacing(sp(SpaceRole::Xs) / 2.0);
    let files = card(scrollable(list).height(Fill)).padding(sp(SpaceRole::Xs)).width(width(LayoutRole::ListWidth)).height(Fill);
    let preview = match &b.file {
        None => card(label("Pick a file to open it here", TextRole::Label, Tone::Muted)).center(Fill),
        Some(file) => {
            let editable = b.can_write && matches!(file.preview, Preview::Text(_));
            let state: Element<'_, Msg> = match editable {
                true => text_button(if file.saving { "Saving…" } else if file.dirty { "Save" } else { "Saved" }, ButtonKind::Primary, (file.dirty && !file.saving).then_some(Msg::Save)),
                false => label("View only", TextRole::Caption, Tone::Muted).into(),
            };
            let bar = row![tinted(Icon::FileText, TextRole::Body, Tone::Muted), label(file.path.as_str(), TextRole::Label, Tone::Normal).width(Fill), state, icon_button(Icon::X, "Close file", Some(Msg::CloseFile))];
            let body: Element<'_, Msg> = match &file.preview {
                Preview::Text(content) => {
                    let editor = text_editor(content).size(ts(TextRole::Label)).font(tokens().font(TextRole::Mono)).height(Fill).padding(sp(SpaceRole::S));
                    if editable { editor.on_action(Msg::EditFile).into() } else { editor.into() }
                }
                Preview::Binary(size) => container(label(format!("Binary file, {}; no text preview", format_bytes(*size as u64)), TextRole::Label, Tone::Muted)).center(Fill).into(),
            };
            card(column![bar.spacing(sp(SpaceRole::S)).align_y(Alignment::Center), body].spacing(sp(SpaceRole::S))).padding(sp(SpaceRole::S)).height(Fill)
        }
    };
    let panes = row![files, container(preview).width(Fill).height(Fill)].spacing(sp(SpaceRole::M)).height(Fill);
    column![header, crumbs, panes].spacing(sp(SpaceRole::M)).padding([sp(SpaceRole::L), sp(SpaceRole::Xl)]).into()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::app::tests::TestApp;
    use omgui_bus::{JournalOptions, Store};
    use omgui_p2p::{GrantDirection, KeySource, NodeSlot};
    use omgui_session::library::Library;
    use omgui_trust::{Action, GrantStore, NodeIdentity, Scope};
    use std::path::Path;
    use std::time::Duration;

    const CONNECT: &str = "Connect to personal agent";

    fn render(app: &App) -> iced_test::Simulator<'_, Message> {
        iced_test::Simulator::with_size(iced::Settings::default(), iced::Size::new(1280.0, 1600.0), view_tab(app, TAB).unwrap())
    }

    fn click(app: &App, label: &str) -> Message {
        let mut ui = render(app);
        ui.click(label).unwrap();
        ui.into_messages().next().unwrap_or_else(|| panic!("{label} did not produce an action"))
    }

    fn tap(test: &mut TestApp, label: &str) {
        test.send(click(&test.app, label));
    }

    fn loopback(data: &Path, name: &str) -> NodeConfig {
        let mut config = NodeConfig::new(omgui_p2p::data_dir(data), name, env!("CARGO_PKG_VERSION"));
        config.bind = SocketAddr::from((Ipv4Addr::LOCALHOST, 0));
        config.mdns = false;
        config.tailscale = None;
        config.presence_interval = Duration::from_secs(3600);
        config
    }

    fn address(node: &Node) -> String {
        match node.status().endpoint {
            Endpoint::Listening { udp, .. } => udp[0].to_string(),
            other => panic!("loopback node is not listening: {other:?}"),
        }
    }

    fn show_peer_panel(test: &mut TestApp, node: &Node) {
        test.app.services.peer.set(Some(node.clone()));
        test.send(own(Msg::Node(NodeEvent::Changed)));
    }

    #[test]
    fn maestro_grant_and_connect_use_live_agent_rights() {
        let authority_data = tempfile::tempdir().unwrap();
        let mut test = App::test("fake");
        let services = &test.app.services;
        let client = Node::open(
            loopback(&services.dirs.data, "Client"), &services.node.identity, services.node.key_source.clone(),
            Arc::clone(&services.library), Arc::clone(&services.node.grants),
        ).unwrap();

        let identity = NodeIdentity::from_secret_bytes(&[42; 32]);
        let data = authority_data.path();
        let store = Store::new(data.join("sessions"), JournalOptions::default()).unwrap();
        let slot = NodeSlot::default();
        let library = Arc::new(Library::new(store, identity.public_key().into(), Arc::new(slot.authorizer())));
        let grants = Arc::new(GrantStore::open(&data.join("grants.db")).unwrap());
        let authority = Node::open(loopback(data, "Maestro"), &identity, KeySource::Memory { reason: "test".into() }, library, grants).unwrap();
        slot.set(Some(authority.clone()));
        let start = {
            let (authority, client) = (authority.clone(), client.clone());
            async move {
                authority.start().await.unwrap();
                client.start().await.unwrap();
                client.add_peer(&authority.key().to_string(), Some(&address(&authority))).await.unwrap();
                authority.add_peer(&client.key().to_string(), Some(&address(&client))).await.unwrap();
            }
        };
        test.run(Task::perform(start, |()| own(Msg::Node(NodeEvent::Changed))));
        show_peer_panel(&mut test, &client);
        assert!(render(&test.app).find(CONNECT).is_err(), "advertisement alone is not enrollment");

        show_peer_panel(&mut test, &authority);
        tap(&mut test, "Grants");
        tap(&mut test, "Every future session");
        assert!(render(&test.app).find("Approve actions").is_err());
        assert!(render(&test.app).find("Authorize handoff").is_err());
        test.send(own(Msg::Edit(Edit::Reshare(true))));
        tap(&mut test, "Personal agent");
        {
            let mut ui = render(&test.app);
            for label in ["Read updates", "Submit requests", "Approve actions", "Act as runner", "Authorize handoff"] {
                ui.find(label).unwrap();
            }
            for label in ["view", "suggest", "drive", "fork"] {
                assert!(ui.find(label).is_err(), "{label} is not a personal-agent right");
            }
        }
        tap(&mut test, "Create grant");
        let received = client.grants().into_iter().find(|g| g.direction == GrantDirection::Received).expect("delivered grant");
        assert_eq!(received.scopes, [Scope::new(Resource::PersonalAgent, [Action::Read]).unwrap()]);
        assert!(!received.reshare);
        tap(&mut test, "Authorize handoff");
        tap(&mut test, "Create grant");
        let handoff = client.grants().into_iter().find(|g| g.direction == GrantDirection::Received && g.id != received.id).expect("delivered handoff grant");
        assert_eq!(handoff.scopes, [Scope::new(Resource::PersonalAgent, [Action::Handoff]).unwrap()]);
        assert!(!handoff.reshare);

        show_peer_panel(&mut test, &client);
        let connect = click(&test.app, CONNECT);
        test.send(connect.clone());
        let verified_handoff = format!("Verified personal agent ({}): Read updates, Authorize handoff", authority.key());
        render(&test.app).find(verified_handoff.as_str()).unwrap();
        let issuer = authority.clone();
        test.run(Task::perform(async move { issuer.revoke_grant(&handoff.id).await.unwrap() }, |()| own(Msg::Node(NodeEvent::Changed))));
        assert!(render(&test.app).find(verified_handoff.as_str()).is_err());
        test.send(connect.clone());
        let verified = format!("Verified personal agent ({}): Read updates", authority.key());
        render(&test.app).find(verified.as_str()).unwrap();
        let open = click(&test.app, "Open agent conversation");
        test.send(open.clone());
        assert_eq!(client.active_client_agent().unwrap(), Some(authority.key()));
        assert!(shell::screen_is(&test.app, SCREEN));
        test.send(own(Msg::Conversation(conversation::Msg::Close)));
        assert_eq!(client.active_client_agent().unwrap(), None, "explicitly leaving must not restore this screen on launch");
        let issuer = authority.clone();
        test.run(Task::perform(async move { issuer.revoke_grant(&received.id).await.unwrap() }, |()| own(Msg::Node(NodeEvent::Changed))));
        let mut ui = render(&test.app);
        assert!(ui.find(CONNECT).is_err() && ui.find(verified.as_str()).is_err(), "revocation removes both Connect and the verified rights");
        drop(ui);
        test.send(open);
        assert_eq!(client.active_client_agent().unwrap(), None, "a stale card cannot reopen a revoked personal agent");
        test.send(connect); // An action from before the revocation must still check live rights.
        let notice = test.app.shell.notice.as_deref().expect("connection failure notice");
        assert!(notice.contains("denied"), "{notice}");

        test.run(Task::perform(async move {
            client.stop().await;
            authority.stop().await;
        }, |()| own(Msg::Node(NodeEvent::Changed))));
    }

    #[test]
    fn peer_ids_and_recents_route_to_peers() {
        for (id, remote) in [("peer:abc:s1", true), ("omgui-1-2-3", false), ("peer", false)] {
            assert_eq!(sessions::remote::is_remote(id), remote);
        }
        let mut test = App::test("omp");
        assert!(nodes(&test.app).iter().any(|n| n.local && n.key == test.app.services.node.key), "this machine is listed");
        test.send(Message::Shell(shell::Msg::Sidebar(crate::shell::sidebar::Msg::Delete("peer:node:session".into()))));
        assert!(test.app.shell.notice.as_deref().unwrap_or_default().starts_with("A peer's session is deleted on its own node"));
    }
}
