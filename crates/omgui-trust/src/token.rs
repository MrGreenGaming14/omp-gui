use crate::GrantStore;
use crate::key::{Challenge, NodeIdentity, Proof, PublicKey, proof_valid};
use crate::scope::{Action, KINDS, PERSONAL_AGENT, Request, SANDBOX, Scope, Target, folder_ancestors};
use biscuit_auth::builder::{Fact, Term, fact, int, set, string};
use biscuit_auth::error::{FailedCheck, Logic, Token as BiscuitError};
use biscuit_auth::{AuthorizerBuilder, AuthorizerLimits, Biscuit, BiscuitBuilder, BlockBuilder};
use omgui_util::error::{Errc, Error, Result, fail};
use serde::{Deserialize, Serialize};
use std::collections::{BTreeSet, HashMap};
use std::sync::LazyLock;
use std::time::Duration;

#[derive(Clone, Debug, PartialEq, Eq, Hash, PartialOrd, Ord, Serialize, Deserialize)]
pub struct GrantId(pub String);

impl GrantId {
    pub(crate) fn random() -> Self { Self(omgui_util::text::random_hex(16)) }
    pub fn as_str(&self) -> &str { &self.0 }
}

impl std::fmt::Display for GrantId { fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result { f.write_str(&self.0) } }

#[derive(Serialize, Deserialize)]
struct BlockContext {
    g: GrantId,
    h: String,
    e: i64,
    r: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Link {
    pub grant: GrantId,
    pub holder: PublicKey,
    pub issuer: PublicKey,
    pub expires_ms: i64,
    pub reshare: bool,
}

#[derive(Clone, Debug)]
pub(crate) struct Chain {
    pub biscuit: Biscuit,
    pub links: Vec<Link>,
}

impl Chain {
    pub fn last(&self) -> &Link {
        &self.links[self.links.len() - 1]
    }

    pub fn expires_ms(&self) -> i64 { self.links.iter().map(|l| l.expires_ms).min().unwrap_or(i64::MIN) }
    pub fn parse(token: &[u8], root: &PublicKey) -> Result<Self> {
        let bad = |e: String| Error::new(Errc::PermissionDenied, format!("the token doesn't parse or isn't signed by this node: {e}"));
        let key = biscuit_auth::PublicKey::try_from(*root).map_err(|e| bad(e.msg))?;
        let biscuit = Biscuit::from(token, key).map_err(|e| bad(e.to_string()))?;
        let mut links: Vec<Link> = Vec::new();
        for (block, (context, signer)) in biscuit.context().iter().zip(biscuit.external_public_keys()).enumerate() {
            let broken = || Error::new(Errc::PermissionDenied, format!("block {block} isn't signed by the holder before it"));
            let context: BlockContext = context.as_deref().and_then(|c| serde_json::from_str(c).ok()).ok_or_else(broken)?;
            let holder = PublicKey::from_hex(&context.h).map_err(|_| broken())?;
            let issuer = match links.last() {
                None => *root,
                Some(previous) => {
                    let signer = signer.as_ref().and_then(|s| PublicKey::try_from(s).ok()).filter(|s| *s == previous.holder).ok_or_else(broken)?;
                    if !previous.reshare {
                        return crate::denied(format!("block {block} re-shares a grant that may not be re-shared"));
                    }
                    signer
                }
            };
            links.push(Link { grant: context.g, holder, issuer, expires_ms: context.e, reshare: context.r });
        }
        if links.is_empty() {
            return crate::denied("the token has no authority block");
        }
        Ok(Self { biscuit, links })
    }
}

fn engine(e: BiscuitError) -> Error { Error::new(Errc::Internal, format!("biscuit: {e}")) }

pub(crate) fn mint(issuer: &NodeIdentity, grant: &GrantId, holder: &PublicKey, scopes: &[Scope], expires_ms: i64, reshare: bool) -> Result<Vec<u8>> {
    let mut builder = BiscuitBuilder::new();
    for scope in scopes {
        let (kind, values) = scope.resource.parts();
        for action in &scope.actions {
            let terms: Vec<Term> = values.iter().cloned().chain([string(action.as_str())]).collect();
            builder = builder.fact(fact(kind.right, &terms)).map_err(engine)?;
        }
    }
    let builder = builder.code_with_params(EXPIRY_CHECK, expiry_param(expires_ms), HashMap::new()).map_err(engine)?;
    let builder = builder.context(context_json(grant, holder, expires_ms, reshare)?);
    builder.build(&issuer.biscuit()?).and_then(|b| b.to_vec()).map_err(engine)
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn attenuate(parent: &Chain, holder: &NodeIdentity, grant: &GrantId, new_holder: &PublicKey, scopes: Option<&[Scope]>, expires_ms: i64, reshare: bool) -> Result<Vec<u8>> {
    let mut block = BlockBuilder::new().code_with_params(EXPIRY_CHECK, expiry_param(expires_ms), HashMap::new()).map_err(engine)?;
    if let Some(scopes) = scopes {
        let (source, params) = narrowing_check(scopes);
        block = block.code_with_params(source, params, HashMap::new()).map_err(engine)?;
    }
    let block = block.context(context_json(grant, new_holder, expires_ms, reshare)?);
    let pair = holder.biscuit()?;
    let signed = parent.biscuit.third_party_request().and_then(|r| r.create_block(&pair.private(), block)).map_err(engine)?;
    parent.biscuit.append_third_party(pair.public(), signed).and_then(|b| b.to_vec()).map_err(engine)
}

// Biscuit's 1 ms default is intended for lightweight queries. Scope display runs
// one query per resource kind and Biscuit charges the queries cumulatively.
const GRANT_LIMITS: AuthorizerLimits = AuthorizerLimits {
    max_facts: 1000,
    max_iterations: 100,
    max_time: Duration::from_millis(250),
};

pub(crate) fn token_scopes(token: &[u8], root: &PublicKey) -> Result<Vec<Scope>> {
    let biscuit = Biscuit::from(token, biscuit_auth::PublicKey::try_from(*root)?).map_err(engine)?;
    let mut authorizer = AuthorizerBuilder::new().set_limits(GRANT_LIMITS).build(&biscuit).map_err(engine)?;
    let mut scopes: Vec<Scope> = Vec::new();
    for kind in &KINDS {
        let vars = kind.vars();
        let rights: Vec<Fact> = authorizer.query(format!("r({vars}$a) <- {}({vars}$a)", kind.right).as_str()).map_err(engine)?;
        for right in rights {
            let malformed = || Error::new(Errc::Parse, format!("bad {} right {right}", kind.name));
            let (action, values) = right.predicate.terms.split_last().ok_or_else(malformed)?;
            let action = if let Term::Str(a) = action { Action::parse(a) } else { None }.ok_or_else(malformed)?;
            let resource = (kind.build)(values).ok_or_else(malformed)?;
            match scopes.iter_mut().find(|s| s.resource == resource) {
                Some(scope) => _ = scope.actions.insert(action),
                None => scopes.push(Scope { resource, actions: BTreeSet::from([action]) }),
            }
        }
    }
    Ok(scopes)
}

const EXPIRY_CHECK: &str = "check if time_ms($t), $t < {expires};";

fn expiry_param(expires_ms: i64) -> HashMap<String, Term> { HashMap::from([("expires".to_owned(), int(expires_ms))]) }

fn context_json(grant: &GrantId, holder: &PublicKey, expires_ms: i64, reshare: bool) -> Result<String> {
    Ok(serde_json::to_string(&BlockContext { g: grant.clone(), h: holder.to_string(), e: expires_ms, r: reshare })?)
}

fn narrowing_check(scopes: &[Scope]) -> (String, HashMap<String, Term>) {
    let mut params = HashMap::new();
    let mut bodies = Vec::with_capacity(scopes.len());
    for (i, scope) in scopes.iter().enumerate() {
        let (kind, values) = scope.resource.parts();
        params.insert(format!("a{i}"), set(scope.actions.iter().map(|a| string(a.as_str())).collect()));
        for (j, value) in values.into_iter().enumerate() {
            params.insert(format!("v{i}x{j}"), value);
        }
        let body = kind.covers_with(|j| format!("{{v{i}x{j}}}"));
        bodies.push(format!("action($a), {body}, {{a{i}}}.contains($a)"));
    }
    let any = if bodies.is_empty() { "false".to_owned() } else { bodies.join(" or ") };
    (format!("check if {any};"), params)
}

static RULES: LazyLock<String> = LazyLock::new(|| {
    let rules = KINDS.iter().map(|k| format!("granted($a) <- {}({}$a), {};\n", k.right, k.vars(), k.covers_with(|i| format!("$v{i}"))));
    rules.chain(["allow if action($a), granted($a);".to_owned()]).collect()
});

impl GrantStore {
    pub fn verify(&self, root: &PublicKey, token: &[u8], proof: &Proof, requester: &PublicKey, challenge: &Challenge, now_ms: i64) -> Result<VerifiedGrant> {
        let grant = self.grant_for(root, token, requester, now_ms)?;
        if !proof_valid(requester, challenge, token, proof) {
            return fail(Errc::Auth, "the holder's proof doesn't match the challenge");
        }
        Ok(grant)
    }

    /// Check this identity's own persisted grants while offline. Not proof for an incoming connection.
    pub fn permits_local(&self, identity: &NodeIdentity, root: &PublicKey, request: &Request<'_>, now_ms: i64) -> Result<bool> {
        let holder = identity.public_key();
        Ok(self.received_all()?.into_iter().filter(|g| g.root == *root && g.live(now_ms)).any(|g| {
            self.grant_for(root, &g.token, &holder, now_ms).and_then(|grant| grant.authorize(request, now_ms)).is_ok()
        }))
    }

    fn grant_for(&self, root: &PublicKey, token: &[u8], requester: &PublicKey, now_ms: i64) -> Result<VerifiedGrant> {
        let chain = Chain::parse(token, root)?;
        let holder = chain.last().holder;
        if holder != *requester {
            return crate::denied(format!("the token was issued to {holder}, not to {requester}"));
        }
        if let Some(link) = chain.links.iter().find(|l| self.is_revoked(&l.grant)) {
            return crate::denied(format!("grant {} is revoked", link.grant));
        }
        let grant = VerifiedGrant { chain };
        grant.live(now_ms)?;
        Ok(grant)
    }
}

#[derive(Clone, Debug)]
pub struct VerifiedGrant {
    chain: Chain,
}

impl VerifiedGrant {
    pub fn chain(&self) -> &[Link] { &self.chain.links }
    pub fn expires_ms(&self) -> i64 { self.chain.expires_ms() }
    fn expired(&self) -> Error { Error::new(Errc::PermissionDenied, format!("the token expired at {}", self.expires_ms())) }
    fn live(&self, now_ms: i64) -> Result<()> { if now_ms >= self.expires_ms() { Err(self.expired()) } else { Ok(()) } }

    pub fn authorize(&self, request: &Request<'_>, now_ms: i64) -> Result<()> {
        self.live(now_ms)?;
        let action = request.action;
        let resource = match request.target {
            Target::Session { turn: Some(_), .. } => "prompt",
            Target::Session { .. } => "session",
            Target::Ssh { .. } => "ssh host",
            Target::Surface { .. } => "surface",
            Target::Sandbox => "sandbox",
            Target::Folder { .. } => "folder",
            Target::PersonalAgent => "personal agent",
            Target::RunHistory { .. } => "run history",
        };
        let not_granted = || Error::new(Errc::PermissionDenied, format!("the grant has no `{action}` right on this {resource}"));
        if let Target::RunHistory { agent, run_id } = request.target && action == Action::Write {
            let [root] = self.chain() else { return Err(not_granted()); };
            if !crate::is_file_tree(run_id) || root.reshare || root.issuer.to_string() != agent { return Err(not_granted()); }
        }
        let mut facts = vec![fact("action", &[string(action.as_str())]), fact("time_ms", &[int(now_ms)])];
        match request.target {
            Target::Session { session, turn } => {
                facts.extend([fact("session", &[string(&session.id)]), fact("created", &[int(session.created_ms)])]);
                facts.extend(session.project.iter().map(|project| fact("project", &[string(project)])));
                if let Some(turn) = turn {
                    facts.push(fact("turn", &[int(i64::try_from(turn.0).map_err(|_| not_granted())?)]));
                }
            }
            Target::Ssh { host } => facts.push(fact("ssh_host", &[string(host)])),
            Target::Surface { uri } => facts.push(fact("surface", &[string(uri)])),
            Target::Sandbox => facts.push(fact("sandbox", &[string(SANDBOX)])),
            Target::Folder { path } => facts.extend(folder_ancestors(path).ok_or_else(not_granted)?.iter().map(|folder| fact("folder", &[string(folder)]))),
            Target::PersonalAgent => facts.push(fact("personal_agent", &[string(PERSONAL_AGENT)])),
            Target::RunHistory { agent, run_id } => facts.push(fact("run_history", &[string(agent), string(run_id)])),
        }
        let mut builder = AuthorizerBuilder::new().code(RULES.as_str()).map_err(engine)?.set_limits(GRANT_LIMITS);
        for f in facts {
            builder = builder.fact(f).map_err(engine)?;
        }
        match builder.build(&self.chain.biscuit).map_err(engine)?.authorize() {
            Ok(_) => Ok(()),
            Err(BiscuitError::FailedLogic(Logic::NoMatchingPolicy { .. })) => Err(not_granted()),
            Err(BiscuitError::FailedLogic(Logic::Unauthorized { checks, .. })) => {
                match checks.iter().find_map(|c| if let FailedCheck::Block(b) = c { (b.block_id > 0).then_some(b.block_id) } else { None }) {
                    Some(block) => crate::denied(format!("re-share {block} narrowed `{action}` on this {resource} away")),
                    None => Err(self.expired()),
                }
            }
            Err(e) => Err(engine(e)),
        }
    }
}
