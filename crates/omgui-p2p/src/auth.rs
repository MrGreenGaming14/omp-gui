use crate::transport::Stream;
use crate::wire::{self, Body, Challenge as WireChallenge, Frame, Present, PresentedGrant};
use crate::{NodeId, protocol, refused};
use omgui_bus::{Authorize, NodeKey, SessionId};
use omgui_core::{Dom, Draft, NodeId as DomNodeId};
use omgui_trust::{Action, Challenge, GrantId, GrantStore, NodeIdentity, Proof, PublicKey, Request, Resource, Scope, SessionFacts, VerifiedGrant, prove, turn_of};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Result, fail};
use omgui_util::time::now_ms;
use std::collections::{HashMap, HashSet};
use std::sync::{Arc, Mutex};

const SESSION_ACTIONS: [Action; 4] = [Action::View, Action::Fork, Action::Suggest, Action::Drive];

pub(crate) struct GrantAccess {
    store: Arc<GrantStore>,
    held: Mutex<HashMap<NodeKey, Arc<[VerifiedGrant]>>>,
}

impl GrantAccess {
    fn live(&self, grant: &VerifiedGrant, now: i64) -> bool {
        grant.expires_ms() > now && !grant.chain().iter().any(|link| self.store.is_revoked(&link.grant))
    }

    pub fn allows_presented(&self, grants: &[VerifiedGrant], request: &Request<'_>, now: i64) -> bool {
        grants.iter().any(|g| self.live(g, now) && g.authorize(request, now).is_ok())
    }

    pub fn live_grants(&self, peer: &NodeKey, now: i64) -> Vec<VerifiedGrant> {
        let held = self.held.locked();
        held.get(peer).into_iter().flat_map(|grants| grants.iter()).filter(|g| self.live(g, now)).cloned().collect()
    }

    pub fn allows(&self, peer: &NodeKey, request: &Request<'_>, now: i64) -> bool {
        let grants = self.held.locked().get(peer).cloned();
        grants.is_some_and(|grants| self.allows_presented(&grants, request, now))
    }

    pub fn session_actions(&self, peer: &NodeKey, facts: &SessionFacts) -> Vec<Action> {
        let now = now_ms();
        SESSION_ACTIONS.into_iter().filter(|action| self.allows(peer, &Request::session(*action, facts), now)).collect()
    }

    pub fn turn_visible(&self, peer: &NodeKey, facts: &SessionFacts, turn: DomNodeId) -> bool {
        self.allows(peer, &Request::turn(Action::View, facts, turn), now_ms())
    }

    pub fn allows_in(&self, peer: &NodeKey, dom: &Dom, action: Action, node: Option<DomNodeId>) -> bool {
        let Some(facts) = SessionFacts::from_dom(dom) else { return false };
        let (now, turn) = (now_ms(), node.and_then(|node| turn_of(dom, node)));
        self.live_grants(peer, now).iter().any(|grant| {
            grant.authorize(&Request::session(action, &facts), now).is_ok()
                || turn.is_some_and(|turn| grant.authorize(&Request::turn(action, &facts, turn), now).is_ok())
        })
    }
}

pub(crate) fn target(draft: &Draft) -> DomNodeId {
    match draft {
        Draft::Insert { parent, .. } => *parent,
        Draft::Set { node, .. } | Draft::Append { node, .. } | Draft::Remove { node } => *node,
    }
}

impl Authorize for GrantAccess {
    fn authorize(&self, session: &SessionId, requester: &NodeKey, draft: &Draft, dom: &Dom) -> Result<()> {
        if self.allows_in(requester, dom, Action::Drive, Some(target(draft))) { Ok(()) } else { fail(Errc::PermissionDenied, format!("no drive grant on {session} for this peer")) }
    }
}

pub(crate) struct Refuse;

impl Authorize for Refuse {
    fn authorize(&self, _: &SessionId, _: &NodeKey, _: &Draft, _: &Dom) -> Result<()> { fail(Errc::PermissionDenied, "this node does not own the session") }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum GrantDirection {
    Given,
    Received,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GrantInfo {
    pub id: GrantId,
    pub peer: NodeId,
    pub direction: GrantDirection,
    pub scopes: Vec<Scope>,
    pub until_ms: Option<i64>,
    pub expires_ms: Option<i64>,
    pub renews_at_ms: Option<i64>,
    pub reshare: bool,
    pub ended: bool,
}

pub(crate) struct GrantService {
    pub store: Arc<GrantStore>,
    pub access: Arc<GrantAccess>,
    pub identity: NodeIdentity,
    pub renew_margin_ms: i64,
    pub undelivered: Mutex<HashSet<GrantId>>,
}

impl GrantService {
    pub fn new(store: Arc<GrantStore>, identity: NodeIdentity, renew_margin_ms: i64) -> Self {
        let access = Arc::new(GrantAccess { store: Arc::clone(&store), held: Mutex::default() });
        Self { access, store, identity, renew_margin_ms, undelivered: Mutex::default() }
    }

    pub fn key(&self) -> PublicKey { self.identity.public_key() }

    pub async fn challenge(&self, peer: NodeId, stream: &mut Stream) -> Result<Arc<[VerifiedGrant]>> {
        let challenge = Challenge::random()?;
        let reply: Frame = wire::call(stream, &Frame::from(Body::Challenge(WireChallenge { nonce: challenge.0.to_vec() }))).await?;
        let Some(Body::Present(present)) = reply.body else { return Err(protocol("expected the requester's grants")) };
        let (requester, root, now) = (PublicKey::from(peer), self.key(), now_ms());
        let proven = present.grants.iter().filter_map(|grant| {
            let proof = Proof(grant.proof.as_slice().try_into().ok()?);
            self.store.verify(&root, &grant.token, &proof, &requester, &challenge, now)
                .inspect_err(|denied| tracing::debug!(%peer, %denied, "presented grant refused")).ok()
        });
        let proven: Arc<[VerifiedGrant]> = proven.collect();
        self.access.held.locked().insert(requester.into(), Arc::clone(&proven));
        Ok(proven)
    }

    pub async fn present(&self, peer: NodeId, stream: &mut Stream) -> Result<()> {
        let Some(Body::Challenge(challenge)) = wire::expect::<Frame>(&mut stream.recv).await?.body else {
            return Err(protocol("expected a challenge"));
        };
        let challenge = Challenge(challenge.nonce.as_slice().try_into().map_err(|_| protocol("challenge is not 32 bytes"))?);
        let (root, now) = (PublicKey::from(peer), now_ms());
        let grants = self.store.received_all()?.into_iter().filter(|g| g.root == root && g.live(now));
        let grants = grants.map(|g| PresentedGrant { proof: prove(&self.identity, &challenge, &g.token).0.to_vec(), token: g.token }).collect();
        wire::send(&mut stream.send, &Frame::from(Body::Present(Present { grants }))).await
    }

    pub fn covers(&self, peer: NodeId, resource: &Resource, action: Action) -> bool {
        let request = match resource {
            Resource::Sandbox => Request::sandbox(action),
            Resource::Ssh { host } => Request::ssh(action, host),
            Resource::Surface { uri } => Request::surface(action, uri),
            Resource::Folder { path } => Request::folder(action, path),
            Resource::PersonalAgent => Request::personal_agent(action),
            Resource::RunHistory { agent, run_id } => Request::run_history(action, agent, run_id),
            _ => return false,
        };
        self.access.allows(&PublicKey::from(peer).into(), &request, now_ms())
    }

    pub fn infos(&self) -> Vec<GrantInfo> {
        let issued = self.store.issued().unwrap_or_default().into_iter().filter_map(|r| {
            let (scopes, ended) = (r.scopes.unwrap_or_default(), r.revoked_ms.is_some());
            let peer = NodeId::try_from(r.holder).ok()?;
            Some(GrantInfo { id: r.id, peer, direction: GrantDirection::Given, scopes, until_ms: r.until_ms, expires_ms: None, renews_at_ms: None, reshare: r.reshare, ended })
        });
        let received = self.store.received_all().unwrap_or_default().into_iter().filter_map(|r| {
            let (peer, scopes, ended) = (NodeId::try_from(r.issuer).ok()?, r.scopes().unwrap_or_default(), r.refused_ms.is_some());
            let renews_at_ms = (!ended).then(|| r.expires_ms - self.renew_margin_ms);
            Some(GrantInfo { id: r.id, peer, direction: GrantDirection::Received, scopes, until_ms: None, expires_ms: Some(r.expires_ms), renews_at_ms, reshare: r.reshare, ended })
        });
        issued.chain(received).collect()
    }

    pub fn holds_from(&self, peer: &NodeId) -> bool {
        let root = PublicKey::from(*peer);
        self.store.received_all().unwrap_or_default().iter().any(|g| g.root == root && g.refused_ms.is_none())
    }

    pub fn receive(&self, sender: NodeId, token: &[u8], root: &[u8]) -> Result<()> {
        let root = match root {
            [] => PublicKey::from(sender),
            bytes => PublicKey(bytes.try_into().map_err(|_| protocol("root key is not 32 bytes"))?),
        };
        let received = self.store.receive(&self.key(), &root, token)?;
        if received.issuer != PublicKey::from(sender) {
            return Err(refused("only a grant's issuer may deliver it"));
        }
        Ok(())
    }

    pub fn revoked_by(&self, sender: NodeId, id: &GrantId) -> Result<()> {
        let Some(held) = self.store.received(id)? else { return Ok(()) };
        if held.issuer != PublicKey::from(sender) {
            return Err(refused("only a grant's issuer may revoke it"));
        }
        self.store.record_revocation(id, &held.issuer, now_ms())?;
        self.store.mark_refused(id, now_ms())
    }
}
