use super::Msg as M;
use crate::kit::icons::{Icon, tinted};
use crate::kit::style::{self, ButtonKind as B, Tone};
use crate::kit::theme::{LayoutRole, SpaceRole as S, TextRole as T, sp, width};
use crate::kit::widgets::{action, check, confirm, dot, field, label, menu_row, pick, scroll, section};
use iced::widget::{Column, button, column, row, rule};
use iced::{Alignment, Element, Fill};
use omgui_p2p::{Availability, DiscoverySource, Endpoint, GrantDirection, GrantInfo, KeySource, NearbyPeer, NearbySource, Node, NodeId, NodeStatus, PeerInfo, RemoteSession, SharedFolder, TransportKind};
use omgui_trust::{Action, GrantId, Resource, Scope, is_file_tree};
use omgui_util::error::{Context, Errc, Error, Result, fail};
use omgui_util::time::ago;
use omgui_updater::model::Standing;
use omgui_updater::peers::{parse_version, standing};
use std::borrow::Cow;

omgui_util::str_enum! {
    #[derive(Default)]
    pub PeerSort { #[default] Name => "Name", OnlineFirst => "Online first", RecentlySeen => "Recently seen", Version => "App version" }
}

omgui_util::str_enum! {
    #[derive(Default)]
    pub Permission {
        View => "view",
        Suggest => "suggest",
        Drive => "drive",
        #[default] Fork => "fork",
        ReadUpdates => "Read updates",
        SubmitRequests => "Submit requests",
        ApproveActions => "Approve actions",
        ActAsRunner => "Act as runner",
        AuthorizeHandoff => "Authorize handoff",
        ReadHistory => "Read history",
        EditFiles => "Edit files offline",
    }
}

impl Permission {
    fn actions(self, resource: &Resource) -> Option<&'static [Action]> {
        use Action as A;
        Some(match (resource, self) {
            (Resource::PersonalAgent, Self::ReadUpdates) => &[A::Read],
            (Resource::PersonalAgent, Self::SubmitRequests) => &[A::Submit],
            (Resource::PersonalAgent, Self::ApproveActions) => &[A::Approve],
            (Resource::PersonalAgent, Self::ActAsRunner) => &[A::Run],
            (Resource::PersonalAgent, Self::AuthorizeHandoff) => &[A::Handoff],
            (Resource::PersonalAgent, _) | (_, Self::ReadUpdates | Self::SubmitRequests | Self::ApproveActions | Self::ActAsRunner | Self::AuthorizeHandoff) => return None,
            (Resource::RunHistory { .. }, Self::ReadHistory) => &[A::Read],
            (Resource::RunHistory { run_id, .. }, Self::EditFiles) if is_file_tree(run_id) => &[A::Read, A::Write],
            (Resource::RunHistory { .. }, _) | (_, Self::ReadHistory | Self::EditFiles) => return None,
            (Resource::Sandbox, Self::Drive) => &[A::Exec],
            (Resource::Sandbox, _) => return None,
            (Resource::Folder { .. } | Resource::Ssh { .. }, Self::View) => &[A::Read],
            (Resource::Folder { .. }, Self::Drive) => &[A::Read, A::Write],
            (Resource::Ssh { .. }, Self::Drive) => &[A::Read, A::Write, A::Exec],
            (Resource::Folder { .. } | Resource::Ssh { .. } | Resource::Surface { .. }, Self::Suggest | Self::Fork) => return None,
            (_, Self::View) => &[A::View],
            (_, Self::Suggest) => &[A::Suggest],
            (_, Self::Drive) => &[A::Drive],
            (_, Self::Fork) => &[A::Fork],
        })
    }
}

pub(super) fn agent_rights(contains: impl Fn(&Action) -> bool) -> String {
    Permission::ALL.iter()
        .filter(|p| p.actions(&Resource::PersonalAgent).is_some_and(|actions| actions.iter().any(&contains)))
        .fold(String::new(), |mut rights, p| {
            if !rights.is_empty() { rights.push_str(", "); }
            rights.push_str(p.as_str());
            rights
        })
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Confirm { RemovePeer(NodeId), RevokeGrant(GrantId), Ssh }

#[derive(Debug, Clone)]
pub enum Edit {
    Filter(String), Sort(PeerSort), Key(String), Address(String), Ask(Option<Confirm>),
    Rename(Option<(NodeId, String)>), SelectPeer(NodeId), ResourceFilter(String), Resource(Resource),
    Permission(Permission), Ttl(String), Reshare(bool), FutureSessions(bool), FolderPath(String), UseFolder,
}

#[derive(Default)]
pub(crate) struct Snapshot {
    pub status: Option<NodeStatus>,
    pub peers: Vec<PeerInfo>,
    pub remote: Vec<RemoteSession>,
    nearby: Vec<NearbyPeer>,
    grants: Vec<GrantInfo>,
    resources: Vec<(Resource, String)>,
    folders: Vec<SharedFolder>,
    tailnet: bool,
    now: i64,
    node: Option<Node>,
}

impl Snapshot {
    pub fn peer_name(&self, key: NodeId) -> String { self.node.as_ref().map_or_else(|| key.fmt_short().to_string(), |node| node.peer_name(&key)) }
    fn online(&self, key: NodeId) -> bool { self.peers.iter().any(|p| p.key == key && p.online) }
    fn given(&self, id: &GrantId) -> bool { self.grants.iter().any(|g| &g.id == id && g.direction == GrantDirection::Given) }

    fn agent_scopes(&self, key: NodeId) -> impl Iterator<Item = &Scope> {
        self.grants.iter().filter(move |g| g.peer == key && g.direction == GrantDirection::Received && !g.ended && g.expires_ms.is_none_or(|end| end > self.now))
            .flat_map(|g| &g.scopes).filter(|s| s.resource == Resource::PersonalAgent)
    }

    fn agent_available(&self, peer: &PeerInfo) -> bool {
        peer.protocols.iter().any(|p| p == "omp/agent/1") && self.agent_scopes(peer.key).next().is_some()
    }

    fn resource_label(&self, resource: &Resource) -> String {
        if let Some((_, label)) = self.resources.iter().find(|(r, _)| r == resource) { return label.clone(); }
        if let Resource::Session { id } = resource { return self.remote.iter().find(|s| s.id == *id).map_or_else(|| format!("Session {id}"), crate::sessions::remote::title); }
        omgui_p2p::resource_label(resource)
    }

    fn summary(&self, g: &GrantInfo) -> String {
        let future = |s: &Scope| matches!(s.resource, Resource::FutureSessions { .. });
        let Some(scope) = g.scopes.iter().find(|s| !future(s)).or_else(|| g.scopes.first()) else { return String::new() };
        let mut name = self.resource_label(&scope.resource);
        if matches!(scope.resource, Resource::Prompt { .. }) && g.scopes.iter().any(future) { name.push_str(" and every session from now on"); }
        let a = &scope.actions;
        let permission = if scope.resource == Resource::PersonalAgent { Cow::Owned(agent_rights(|action| a.contains(action))) }
            else if matches!(scope.resource, Resource::RunHistory { .. }) {
                Cow::Borrowed(if Permission::EditFiles.actions(&scope.resource).is_some() && a.contains(&Action::Write) {
                    Permission::EditFiles.as_str()
                } else { Permission::ReadHistory.as_str() })
            }
            else if [Action::Drive, Action::Exec, Action::Write].iter().any(|p| a.contains(p)) { Cow::Borrowed("drive") }
            else if a.contains(&Action::Suggest) { Cow::Borrowed("suggest") } else if a.contains(&Action::Fork) { Cow::Borrowed("fork") } else { Cow::Borrowed("view") };
        let end = if g.ended {
            if g.direction == GrantDirection::Given { "revoked" } else { "revoked by its issuer" }.into()
        } else {
            let mut end = match g.until_ms.or(g.expires_ms) {
                None => "no end date".into(),
                Some(at) if at <= self.now => "expired".into(),
                Some(at) => format!("expires in {}", remaining(at - self.now)),
            };
            match g.renews_at_ms {
                Some(at) if at > self.now => end.push_str(&format!("; renews in {}", remaining(at - self.now))),
                Some(_) => end.push_str("; renewal due"),
                None => {}
            }
            end
        };
        format!("{name}, {permission} · {end}")
    }
}

#[derive(Default)]
pub struct Panel {
    pub(crate) data: Snapshot,
    pub(super) verified_agent: Option<(NodeId, Vec<Action>)>,
    filter: String,
    sort: PeerSort,
    pub(crate) add_key: String,
    pub(crate) add_address: String,
    selected: Option<NodeId>,
    resource_filter: String,
    confirm: Option<Confirm>,
    pub(crate) rename: Option<(NodeId, String)>,
    form: GrantForm,
    pub(crate) extra: Vec<(Resource, String)>,
    pub(super) recovery: super::recovery::State,
}

struct GrantForm {
    resource: Option<Resource>,
    permission: Permission,
    ttl_hours: String,
    reshare: bool,
    future: bool,
    ssh_confirmed: bool,
    folder: String,
}

impl Default for GrantForm {
    fn default() -> Self {
        Self { resource: None, permission: Permission::Fork, ttl_hours: "24".into(), reshare: false, future: false, ssh_confirmed: false, folder: String::new() }
    }
}

impl GrantForm {
    fn ssh(&self) -> bool { matches!(self.resource, Some(Resource::Ssh { .. })) }
    fn can_reshare(&self) -> bool { !matches!(self.resource, Some(Resource::PersonalAgent | Resource::RunHistory { .. })) }

    fn ttl(&self) -> Option<i64> {
        let hours: u64 = self.ttl_hours.trim().parse().ok()?;
        let seconds = hours.checked_mul(3600).filter(|s| *s > 0)?;
        Some(i64::try_from(seconds).unwrap_or(i64::MAX).saturating_mul(1000))
    }

    fn ready(&self) -> bool {
        self.resource.as_ref().is_some_and(|r| self.permission.actions(r).is_some()) && self.ttl().is_some() && (!self.ssh() || self.ssh_confirmed)
    }
}

fn scopes(mut resource: Resource, permission: Permission, future: bool, now: i64) -> Result<Vec<Scope>> {
    match &mut resource {
        Resource::FutureSessions { after_ms } => *after_ms = now,
        Resource::Folder { path } => {
            if !std::path::Path::new(&*path).is_absolute() { return fail(Errc::InvalidArgument, format!("Can't share {path:?}: give the folder's full path")); }
            let real = omgui_util::fs::canonicalize(&*path).with_context(|| format!("Can't share {path}"))?;
            if !real.is_dir() { return fail(Errc::InvalidArgument, format!("Can't share {path}: not a folder")); }
            *path = real.into_os_string().into_string().map_err(|_| Error::new(Errc::InvalidArgument, format!("Can't share {path}: not a UTF-8 path")))?;
        }
        _ => {}
    }
    let actions = permission.actions(&resource).ok_or_else(|| Error::new(Errc::InvalidArgument, format!("{permission} does not apply to this resource")))?;
    let add_future = future && matches!(resource, Resource::Prompt { .. });
    let mut scopes = vec![Scope::new(resource, actions.iter().copied())?];
    if add_future { scopes.push(Scope::new(Resource::FutureSessions { after_ms: now }, actions.iter().copied())?); }
    Ok(scopes)
}

impl Panel {
    pub(crate) fn refresh(&mut self, node: &Node, now: i64) {
        let status = node.status();
        let tailnet = node.config().tailscale.is_some() && matches!(status.endpoint, Endpoint::Listening { .. });
        self.data = Snapshot { status: Some(status), peers: node.peers(), remote: node.remote_sessions(), nearby: node.nearby(), grants: node.grants().into_iter().filter(|g| !g.scopes.is_empty()).collect(), resources: node.resources().into_iter().chain(self.extra.iter().cloned()).collect(), folders: node.shared_folders(), tailnet, now, node: Some(node.clone()) };
        if self.verified_agent.as_ref().is_some_and(|(key, rights)| {
            !self.data.peers.iter().any(|p| p.key == *key && p.online && self.data.agent_available(p))
                || !rights.iter().all(|right| self.data.agent_scopes(*key).any(|s| s.actions.contains(right)))
        }) { self.verified_agent = None; }
        if self.confirm.as_ref().is_some_and(|c| !self.can_confirm(c)) { self.confirm = None; }
        if self.selected.is_some_and(|k| !self.is_peer(k)) { self.selected = None; self.form = GrantForm::default(); }
        if self.form.resource.as_ref().is_some_and(|r| !matches!(r, Resource::Folder { .. }) && !self.data.resources.iter().any(|(k, _)| k == r)) { self.form = GrantForm::default(); }
    }

    fn is_peer(&self, key: NodeId) -> bool { self.data.peers.iter().any(|p| p.key == key) }

    pub(super) fn can_open_conversation(&self, key: NodeId) -> bool {
        let client_right = |a: &Action| matches!(a, Action::Read | Action::Submit);
        self.verified_agent.as_ref().is_some_and(|(peer, rights)| *peer == key && rights.iter().any(client_right))
            || self.data.peers.iter().any(|p| p.key == key && !p.online && self.data.agent_available(p)
                && self.data.agent_scopes(key).any(|scope| scope.actions.iter().any(client_right)))
    }

    pub(crate) fn valid_key(&self) -> bool {
        self.data.status.as_ref().is_some_and(|s| Node::parse_key(self.add_key.trim()).is_ok_and(|key| key != s.key))
    }

    fn can_confirm(&self, confirm: &Confirm) -> bool {
        match confirm {
            Confirm::RemovePeer(key) => self.is_peer(*key),
            Confirm::RevokeGrant(id) => self.data.given(id),
            Confirm::Ssh => self.form.ssh(),
        }
    }

    pub(crate) fn take_confirm(&mut self) -> Option<Confirm> {
        match self.confirm.take()? {
            Confirm::Ssh => { self.form.ssh_confirmed = self.form.ssh(); None }
            other => Some(other),
        }
    }

    fn can_grant(&self, resource: &Resource, permission: Permission) -> bool {
        permission.actions(resource).is_some() && (permission != Permission::EditFiles ||
            matches!(resource, Resource::RunHistory { agent, .. } if self.data.status.as_ref()
                .is_some_and(|status| omgui_trust::PublicKey::from(status.key).to_string() == *agent)))
    }

    pub(crate) fn grant(&self, node: Node) -> Option<impl Future<Output = Result<()>> + Send + 'static + use<>> {
        let peer = self.selected.filter(|k| self.is_peer(*k))?;
        if !self.form.ready() { return None; }
        if !self.can_grant(self.form.resource.as_ref()?, self.form.permission) { return None; }
        let (r, p, ttl, future) = (self.form.resource.clone()?, self.form.permission, self.form.ttl()?, self.form.future);
        let reshare = self.form.can_reshare() && self.form.reshare;
        Some(async move {
            let now = omgui_util::time::now_ms();
            node.issue_grant(&peer.to_string(), scopes(r, p, future, now)?, Some(now.saturating_add(ttl)), reshare).await?;
            Ok(())
        })
    }

    fn select_resource(&mut self, resource: Resource) {
        if self.confirm == Some(Confirm::Ssh) { self.confirm = None; }
        let form = &mut self.form;
        if form.resource.as_ref() != Some(&resource) {
            (form.ssh_confirmed, form.future) = (false, false);
            form.permission = match resource {
                Resource::Folder { .. } | Resource::Ssh { .. } | Resource::Surface { .. } => Permission::View,
                Resource::Sandbox => Permission::Drive,
                Resource::PersonalAgent => Permission::ReadUpdates,
                Resource::RunHistory { .. } => Permission::ReadHistory,
                _ => Permission::Fork,
            };
        }
        form.resource = Some(resource);
    }

    pub(crate) fn edit(&mut self, edit: Edit) {
        match edit {
            Edit::Filter(s) => self.filter = s,
            Edit::Sort(s) => self.sort = s,
            Edit::Key(s) => self.add_key = s,
            Edit::Address(s) => self.add_address = s,
            Edit::Ask(c) => {
                if c.is_none() { self.rename = None; }
                self.confirm = c.filter(|c| self.can_confirm(c));
            }
            Edit::Rename(r) => self.rename = r,
            Edit::SelectPeer(k) => {
                self.selected = self.is_peer(k).then_some(k);
                (self.form, self.resource_filter) = Default::default();
                if self.confirm == Some(Confirm::Ssh) { self.confirm = None; }
            }
            Edit::ResourceFilter(s) => self.resource_filter = s,
            Edit::Resource(r) if self.form.resource.as_ref() == Some(&r) || self.data.resources.iter().any(|(key, _)| key == &r) => self.select_resource(r),
            Edit::Resource(_) => {}
            Edit::Permission(p) if self.form.resource.as_ref().is_some_and(|r| self.can_grant(r, p)) => self.form.permission = p,
            Edit::Permission(_) => {}
            Edit::Ttl(s) => self.form.ttl_hours = s,
            Edit::Reshare(b) => self.form.reshare = b,
            Edit::FutureSessions(b) => self.form.future = b,
            Edit::FolderPath(p) => self.form.folder = p,
            Edit::UseFolder => {
                let path = self.form.folder.trim();
                if !path.is_empty() { self.select_resource(Resource::Folder { path: path.into() }); }
            }
        }
    }

    pub(crate) fn view(&self) -> Element<'_, M> {
        let sort = pick(PeerSort::ALL, Some(self.sort), "", |s| M::Edit(Edit::Sort(s)));
        let filter = row![field("Filter peers", &self.filter, |s| M::Edit(Edit::Filter(s))).width(Fill), sort].spacing(sp(S::S));
        let peers = column![filter].extend(self.contacts(false).into_iter().map(|p| self.contact(p)));
        let near = self.contacts(true);
        let empty = near.is_empty().then(|| caption("No other nodes seen on the LAN or tailnet yet"));
        let near = Column::with_children(near.into_iter().map(|p| self.contact(p))).push(empty);
        let valid = self.valid_key();
        let near_add = column![field("Public key", &self.add_key, |s| M::Edit(Edit::Key(s))), field("Address (optional)", &self.add_address, |s| M::Edit(Edit::Address(s)))];
        let near_add = near_add.push((!valid && !self.add_key.trim().is_empty()).then(|| label("Invalid public key", T::Caption, Tone::Danger))).push(action("Add peer", B::Primary, valid.then_some(M::AddPeer)));
        let divider = || rule::horizontal(1).style(style::rule);
        scroll(column![self.node(), divider(), self.recovery.view(), divider(), section(None, "Peers", peers.spacing(sp(S::S))), section(None, "Discovered nearby", near.spacing(sp(S::S))), section(None, "Add by public key", near_add.spacing(sp(S::S))), divider(), self.sessions(), self.folders(), divider(), self.grants(), divider(), self.received()].spacing(sp(S::M)))
    }

    fn node(&self) -> Element<'_, M> {
        let Some(s) = &self.data.status else { return section(None, "This node", caption("The peer node isn't running")) };
        let line = |name: &'static str, value: String, tone| row![dot(tone), caption(name).width(width(LayoutRole::LabelColumn) / 2.0), label(value, T::Caption, Tone::Normal)].spacing(sp(S::S)).align_y(Alignment::Center);
        let availability = |name, a: &Availability| match a {
            Availability::Off(s) => line(name, format!("off: {s}"), Tone::Faint),
            Availability::Active(s) => line(name, s.clone(), Tone::Ok),
            Availability::Failed(s) => line(name, format!("failed: {s}"), Tone::Faint),
        };
        let endpoint = match &s.endpoint {
            Endpoint::Stopped => line("Endpoint", "not started".into(), Tone::Faint),
            Endpoint::Starting => line("Endpoint", "starting".into(), Tone::Danger),
            Endpoint::Listening { udp, tcp } => line("Endpoint", format!("UDP {} · TCP {tcp}", udp.iter().map(ToString::to_string).collect::<Vec<_>>().join(", ")), Tone::Ok),
            Endpoint::Failed(e) => line("Endpoint", format!("failed: {e}"), Tone::Danger),
        };
        let source = match &s.key_source {
            KeySource::Keychain => "OS keychain".into(),
            KeySource::File { path, keychain_error } => format!("{} (keychain unavailable: {keychain_error})", path.display()),
            KeySource::Memory { reason } => format!("in memory only ({reason})"),
        };
        let key = s.key.to_string();
        let name = row![label(s.name.as_str(), T::Body, Tone::Normal), caption(key.chars().take(12).collect::<String>())].spacing(sp(S::S));
        let buttons = row![action("Copy key", B::Ghost, Some(M::Copy(key))), action("Refresh", B::Ghost, Some(M::Check)), self.data.tailnet.then(|| action("Scan tailnet", B::Ghost, Some(M::ScanTailnet)))];
        section(None, "This node", column![name, line("Key", source, Tone::Ok), endpoint, availability("LAN", &s.mdns), availability("Tailscale", &s.tailscale), buttons.spacing(sp(S::Xs))].spacing(sp(S::Xs)))
    }

    fn contacts(&self, nearby: bool) -> Vec<Contact<'_>> {
        let mut rows: Vec<_> = if nearby {
            self.data.nearby.iter().filter(|p| !self.is_peer(p.key)).map(Contact::Nearby).collect()
        } else { self.data.peers.iter().map(Contact::Saved).collect() };
        let term = self.filter.trim().to_lowercase();
        if !term.is_empty() {
            rows.retain(|c| [c.name(&self.data), c.key().to_string(), c.source().to_owned()].iter().any(|s| s.to_lowercase().contains(&term)));
        }
        rows.sort_by_cached_key(|c| {
            let (online, seen, v) = c.status();
            let (offline, seen, v) = match self.sort {
                PeerSort::Name => (false, None, None),
                PeerSort::OnlineFirst => (!online, None, None),
                PeerSort::RecentlySeen => (false, seen, None),
                PeerSort::Version => (false, None, parse_version(v).ok()),
            };
            (offline, std::cmp::Reverse(seen), std::cmp::Reverse(v), c.name(&self.data).to_lowercase(), c.key().to_string())
        });
        rows
    }

    fn contact(&self, peer: Contact<'_>) -> Element<'_, M> {
        let key = peer.key();
        let mut actions = row![action("Copy full key", B::Ghost, Some(M::Copy(key.to_string())))].spacing(sp(S::Xs));
        actions = match peer {
            Contact::Nearby(_) => actions.push(action("Add", B::Ghost, Some(M::AddNearby(key.to_string())))),
            Contact::Saved(_) => actions
                .push(action("Grants", B::Ghost, Some(M::Edit(Edit::SelectPeer(key)))))
                .push(action("Rename", B::Ghost, Some(M::Edit(Edit::Rename(Some((key, peer.name(&self.data))))))))
                .push(action("Remove", B::Danger, Some(M::Edit(Edit::Ask(Some(Confirm::RemovePeer(key))))))),
        };
        let connect = matches!(peer, Contact::Saved(p) if self.data.agent_available(p))
            .then(|| action("Connect to personal agent", B::Ghost, Some(M::ConnectAgent(key))));
        let verified = self.verified_agent.as_ref().filter(|(id, _)| *id == key).map(|(_, rights)| {
            caption(format!("Verified personal agent ({key}): {}", agent_rights(|a| rights.contains(a))))
        });
        let conversation = self.can_open_conversation(key).then(|| action("Open agent conversation", B::Secondary, Some(M::OpenAgent(key))));
        let local = self.data.status.as_ref().and_then(|s| parse_version(&s.app_version).ok());
        let (online, seen, v) = peer.status();
        let relation = match local.map(|l| standing(&l, parse_version(v).ok().as_ref())) {
            Some(Standing::Current) => "current", Some(Standing::Behind { .. }) => "behind", Some(Standing::Ahead) => "ahead", _ => "version unknown",
        };
        let age = if online { "now".into() } else { seen.map_or_else(|| "never".into(), |at| ago(self.data.now, at)) };
        let (transport, protocol) = match peer { Contact::Saved(p) => (p.transport, p.shared_protocol), Contact::Nearby(_) => (None, None) };
        let transport = match transport { Some(TransportKind::Quic) => "direct", Some(TransportKind::Relay) => "relay", Some(TransportKind::Tcp) => "TCP fallback", None => "disconnected" };
        let protocol = match protocol { Some(true) => "Shared protocol available", Some(false) => "No shared protocol", None => "Not contacted yet" };
        let presence = if online { "online" } else { "offline" };
        let details = format!("{} · {presence} · {transport} · last seen {age} · {v} ({relation})", peer.source());
        let title = format!("{}  {}", peer.name(&self.data), key.to_string().chars().take(12).collect::<String>());
        let removing = (self.confirm == Some(Confirm::RemovePeer(key))).then(|| confirm("Remove this peer?", "Confirm remove", "Cancel", Some(M::Confirm), M::Edit(Edit::Ask(None))));
        let rename = self.rename.as_ref().filter(|(k, _)| *k == key).map(|(_, n)| {
            let typed = field("Peer name", n, move |s| M::Edit(Edit::Rename(Some((key, s))))).on_submit(M::SaveRename);
            row![typed, action("Save", B::Ghost, Some(M::SaveRename)), action("Cancel", B::Ghost, Some(M::Edit(Edit::Ask(None))))].spacing(sp(S::Xs)).align_y(Alignment::Center)
        });
        item(online, title, column![caption(details), caption(protocol), actions, connect, verified, conversation, removing, rename])
    }

    fn sessions(&self) -> Element<'_, M> {
        let rows = self.data.remote.iter().map(|s| {
            let up = self.data.online(s.peer);
            let (peer, session) = (s.peer.to_string(), s.id.clone());
            let open = action(if s.actions.contains(&Action::Drive) { "Open and drive" } else { "Open" }, B::Ghost, up.then(|| M::OpenRemote { peer: peer.clone(), session: session.clone() }));
            let fork = s.actions.contains(&Action::Fork).then(|| action("Fork to this node", B::Ghost, up.then(|| M::ForkRemote { peer, session })));
            let access = if s.actions.is_empty() { "some prompts".into() } else { s.actions.iter().map(|a| a.as_str()).collect::<Vec<_>>().join(", ") };
            let title = crate::sessions::remote::title(s);
            item(up, title, column![caption(format!("{} · {} · {access}", self.data.peer_name(s.peer), s.harness)), row![open, fork].spacing(sp(S::Xs))])
        });
        section(None, "Shared with you", Column::with_children(rows).push(self.data.remote.is_empty().then(|| caption("No peer has shared a session with this node"))).spacing(sp(S::S)))
    }

    fn folders(&self) -> Element<'_, M> {
        let rows = self.data.folders.iter().map(|f| {
            let up = self.data.online(f.peer);
            let browse = up.then(|| M::Browse { peer: f.peer.to_string(), folder: f.path.clone() });
            let browse = button(row![tinted(Icon::Folder, T::Caption, Tone::Muted), caption("Browse")].spacing(sp(S::Xs))).style(style::button(B::Ghost)).on_press_maybe(browse);
            item(up, f.path.as_str(), column![caption(format!("{} · {}", self.data.peer_name(f.peer), if f.can_write { "read, write" } else { "read" })), browse])
        });
        section(None, "Shared folders", Column::with_children(rows).push(self.data.folders.is_empty().then(|| caption("No peer has shared a folder with this node"))).spacing(sp(S::S)))
    }

    fn received(&self) -> Element<'_, M> {
        let received = self.data.grants.iter().filter(|g| g.direction == GrantDirection::Received);
        let empty = received.clone().next().is_none();
        let rows = received.map(|g| caption(format!("From {}: {}", self.data.peer_name(g.peer), self.data.summary(g))).into());
        section(None, "Received grants", Column::with_children(rows).push(empty.then(|| caption("No peer has granted this node anything"))).spacing(sp(S::Xs)))
    }

    fn grants(&self) -> Element<'_, M> {
        let Some(peer) = self.selected else { return caption("Select a peer to manage grants").into() };
        let lines = self.data.grants.iter().filter(|g| g.peer == peer).map(|g| {
            let given = g.direction == GrantDirection::Given;
            let direction = if given { "Given" } else { "Received" };
            let reshare = if g.reshare { "re-share allowed" } else { "no re-share" };
            let ask = Confirm::RevokeGrant(g.id.clone());
            let revoke = (given && !g.ended).then(|| action("Revoke", B::Danger, Some(M::Edit(Edit::Ask(Some(ask.clone()))))));
            let renew = given.then(|| action("Renew", B::Ghost, Some(M::RenewGrant(g.id.0.clone()))));
            let line = row![caption(format!("{direction}: {} · {reshare}", self.data.summary(g))).width(Fill), renew, revoke].spacing(sp(S::S)).align_y(Alignment::Center);
            column![line, (self.confirm.as_ref() == Some(&ask)).then(|| confirm("Revoke this grant?", "Confirm revoke", "Cancel", Some(M::Confirm), M::Edit(Edit::Ask(None))))].into()
        });
        column![section(None, format!("Grants with {}", self.data.peer_name(peer)), Column::with_children(lines).spacing(sp(S::Xs))), section(None, "New grant", self.form())].spacing(sp(S::M)).into()
    }

    fn form(&self) -> Column<'_, M> {
        const ROWS: usize = 8;
        let f = &self.form;
        let term = self.resource_filter.trim().to_lowercase();
        let matching: Vec<_> = self.data.resources.iter().filter(|(_, l)| l.to_lowercase().contains(&term)).collect();
        let choice = |r: &Resource, l: String| menu_row(None, l, f.resource.as_ref() == Some(r), M::Edit(Edit::Resource(r.clone())));
        let filter = (self.data.resources.len() > ROWS).then(|| field("Filter resources", &self.resource_filter, |s| M::Edit(Edit::ResourceFilter(s))));
        let hidden = f.resource.as_ref().filter(|r| !matching.iter().take(ROWS).any(|(x, _)| x == *r)).map(|r| choice(r, self.data.resource_label(r)));
        let more = (matching.len() > ROWS).then(|| caption(format!("{} more; filter to find them", matching.len() - ROWS)));
        let folder = field("Folder on this node, e.g. /home/me/shared", &f.folder, |s| M::Edit(Edit::FolderPath(s))).on_submit(M::Edit(Edit::UseFolder));
        let folder = row![folder.width(Fill), action("Use folder", B::Ghost, Some(M::Edit(Edit::UseFolder)))].spacing(sp(S::S)).align_y(Alignment::Center);
        let mut col = column![caption("Resource"), filter, hidden].extend(matching.iter().take(ROWS).map(|(r, l)| choice(r, l.clone()))).push(more).push(folder);
        if let Some(resource) = &f.resource {
            col = col.push(matches!(resource, Resource::Prompt { .. }).then(|| check(f.future, "Include every future session", |b| M::Edit(Edit::FutureSessions(b)))));
            col = col.push(caption("Permission")).extend(Permission::ALL.iter().filter(|&&p| self.can_grant(resource, p)).map(|&p| menu_row(None, p.as_str(), f.permission == p, M::Edit(Edit::Permission(p)))));
            if f.ssh() && !f.ssh_confirmed {
                col = col.push(caption("SSH access is off until explicitly confirmed.")).push(action("Enable SSH grant", B::Ghost, Some(M::Edit(Edit::Ask(Some(Confirm::Ssh))))));
                col = col.push((self.confirm == Some(Confirm::Ssh)).then(|| confirm("Allow this peer to request SSH access through this node?", "Confirm SSH access", "Cancel", Some(M::Confirm), M::Edit(Edit::Ask(None)))));
            }
        }
        let ttl = row![caption("Lasts (hours)"), field("hours", &f.ttl_hours, |s| M::Edit(Edit::Ttl(s))).width(width(LayoutRole::LabelColumn) / 2.0)].spacing(sp(S::S)).align_y(Alignment::Center);
        col.push(ttl).push(f.can_reshare().then(|| check(f.reshare, "Allow re-share", |b| M::Edit(Edit::Reshare(b))))).push(action("Create grant", B::Primary, f.ready().then_some(M::SubmitGrant))).spacing(sp(S::S))
    }
}

#[derive(Clone, Copy)]
enum Contact<'a> { Saved(&'a PeerInfo), Nearby(&'a NearbyPeer) }

impl<'a> Contact<'a> {
    fn key(self) -> NodeId { match self { Self::Saved(p) => p.key, Self::Nearby(p) => p.key } }
    fn name(self, data: &Snapshot) -> String { data.peer_name(self.key()) }
    fn status(self) -> (bool, Option<i64>, &'a str) {
        match self {
            Self::Saved(p) => (p.online, p.last_seen_ms, p.app_version.as_deref().unwrap_or_default()),
            Self::Nearby(p) => (true, Some(p.seen_ms), p.app_version.as_deref().unwrap_or_default()),
        }
    }
    fn source(self) -> &'static str {
        match self {
            Self::Saved(PeerInfo { source: DiscoverySource::Mdns, .. }) | Self::Nearby(NearbyPeer { source: NearbySource::Mdns, .. }) => "LAN (mDNS)",
            Self::Saved(PeerInfo { source: DiscoverySource::Tailscale, .. }) | Self::Nearby(NearbyPeer { source: NearbySource::Tailscale, .. }) => "Tailscale",
            Self::Saved(_) => "Added by key", Self::Nearby(_) => "Connected to this node",
        }
    }
}

fn remaining(ms: i64) -> String {
    let n = u64::try_from(ms / 1000).unwrap_or(0);
    let (unit, name) = match n { 0..60 => (1, "s"), 60..3600 => (60, "m"), 3600..86400 => (3600, "h"), _ => (86400, "d") };
    format!("{}{name}", n.div_ceil(unit))
}

fn caption<'a>(s: impl iced::widget::text::IntoFragment<'a>) -> iced::widget::Text<'a> { label(s, T::Caption, Tone::Muted) }

fn item<'a>(up: bool, title: impl iced::widget::text::IntoFragment<'a>, lines: Column<'a, M>) -> Element<'a, M> {
    let head = row![dot(if up { Tone::Ok } else { Tone::Faint }), label(title, T::Body, Tone::Normal)].spacing(sp(S::S)).align_y(Alignment::Center);
    column![head, lines.spacing(sp(S::Xs))].spacing(sp(S::Xs)).into()
}

#[cfg(test)]
#[test]
fn grant_scopes_use_issue_time_and_resolve_folders() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().to_str().unwrap();
    let folder = Resource::Folder { path: path.into() };
    let now = 55;
    for (resource, permission, allowed) in [(Resource::FutureSessions { after_ms: 0 }, Permission::Fork, true), (folder.clone(), Permission::Drive, true), (folder.clone(), Permission::Suggest, false), (Resource::Sandbox, Permission::View, false)] {
        assert_eq!(scopes(resource, permission, false, now).is_ok(), allowed);
    }
    assert_eq!(scopes(Resource::FutureSessions { after_ms: 0 }, Permission::View, false, now).unwrap()[0].resource, Resource::FutureSessions { after_ms: now });
    let s = scopes(folder, Permission::Drive, false, now).unwrap();
    assert_eq!(s[0].resource, Resource::Folder { path: omgui_util::fs::canonicalize(path).unwrap().to_str().unwrap().into() });
    assert_eq!(s[0].actions, [Action::Read, Action::Write].into());
}

#[cfg(test)]
#[test]
fn maestro_history_grant_form_exposes_only_read() {
    fn render(panel: &Panel) -> iced_test::Simulator<'_, M> {
        iced_test::Simulator::with_size(iced::Settings::default(), iced::Size::new(800.0, 600.0), panel.form())
    }
    let resource = Resource::RunHistory { agent: omgui_trust::NodeIdentity::from_secret_bytes(&[42; 32]).public_key().to_string(), run_id: "run-1".into() };
    let mut panel = Panel::default();
    panel.data.resources = vec![(Resource::PersonalAgent, "Personal agent".into()), (resource.clone(), "History for run-1".into())];
    panel.edit(Edit::Resource(Resource::PersonalAgent));
    panel.edit(Edit::Permission(Permission::ApproveActions));
    let selection = {
        let mut ui = render(&panel);
        assert!(ui.find("Read history").is_err());
        ui.click("History for run-1").unwrap();
        ui.into_messages().next().unwrap()
    };
    let M::Edit(edit) = selection else { panic!("expected the history resource to be selectable") };
    panel.edit(edit);
    let mut ui = render(&panel);
    ui.find("Read history").unwrap();
    for &permission in Permission::ALL.iter().filter(|&&p| p != Permission::ReadHistory) {
        assert!(ui.find(permission.as_str()).is_err(), "{permission} must not apply to history");
    }
    assert!(ui.find("Allow re-share").is_err());
    ui.click("Create grant").unwrap();
    assert!(matches!(ui.into_messages().next(), Some(M::SubmitGrant)), "history read must be selected by default");
    let form = &panel.form;
    assert_eq!(scopes(form.resource.clone().unwrap(), form.permission, form.future, 0).unwrap(), [Scope::new(resource, [Action::Read]).unwrap()]);
}
