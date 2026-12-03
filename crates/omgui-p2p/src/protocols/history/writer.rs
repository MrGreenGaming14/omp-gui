use super::{Exchange, Outcome, Query};
use crate::{HistoryRun, Node, NodeId, protocol, wire::PresentedGrant};
use omgui_trust::{Action, Challenge, Proof, PublicKey, Request, VerifiedGrant, prove};
use omgui_util::error::{Errc, Result, fail};
use omgui_util::time::now_ms;
use ring::digest::{Context, SHA256};

// Direct single-workspace grants are small. Do not sign or parse arbitrary peer-sized credentials.
const MAX_CREDENTIAL: usize = 16 * 1024;

pub(crate) fn local_right(node: &Node, tree: &HistoryRun, action: Action) -> Result<()> {
    if !omgui_trust::is_file_tree(&tree.run_id) { return fail(Errc::InvalidArgument, "expected a file workspace ID"); }
    if node.key() != tree.agent {
        let root = PublicKey::from(tree.agent);
        if !node.grant_store().permits_local(&node.0.grants.identity, &root,
            &Request::run_history(action, &root.to_string(), &tree.run_id), now_ms())? {
            return fail(Errc::PermissionDenied, "this device has no live workspace grant from its authority");
        }
    }
    Ok(())
}

pub(crate) fn local_read(node: &Node, tree: &HistoryRun) -> Result<()> { local_right(node, tree, Action::Read) }

// Do not sign a caller-supplied ordinary grant challenge. The proof is bound to this protocol,
// both authenticated endpoints, the authority, the exact workspace, and a fresh receiver nonce.
fn challenge(reader: NodeId, writer: NodeId, tree: &HistoryRun, nonce: &[u8; 32]) -> Challenge {
    let mut ctx = Context::new(&SHA256);
    for part in [b"omgui-workspace-writer/1\0".as_slice(), reader.as_bytes(), writer.as_bytes(), tree.agent.as_bytes(), tree.run_id.as_bytes(), nonce] {
        ctx.update(part);
    }
    Challenge(ctx.finish().as_ref().try_into().expect("SHA-256 is 32 bytes"))
}

pub(super) fn present(node: &Node, reader: NodeId, tree: &HistoryRun, nonce: &[u8]) -> Result<PresentedGrant> {
    let nonce = nonce.try_into().map_err(|_| protocol("workspace challenge must be 32 bytes"))?;
    let root = PublicKey::from(tree.agent);
    let resource = tree.resource();
    let now = now_ms();
    for g in node.grant_store().received_all()?.into_iter().rev() {
        if g.root != root || g.issuer != root || g.reshare || !g.live(now) || g.token.len() > MAX_CREDENTIAL || node.grant_store().is_revoked(&g.id) { continue; }
        let scopes = g.scopes()?;
        let [scope] = scopes.as_slice() else { continue; };
        if scope.resource == resource && scope.actions.contains(&Action::Write) {
            let proof = prove(&node.0.grants.identity, &challenge(reader, node.key(), tree, nonce), &g.token);
            return Ok(PresentedGrant { token: g.token, proof: proof.0.to_vec() });
        }
    }
    fail(Errc::PermissionDenied, "the source is not enrolled to write this workspace")
}

/// A read grant authorizes fetching bytes, not importing a previously unknown branch tip.
/// None is reserved for a source whose transport key is the workspace authority itself.
pub(crate) async fn writer_proof(node: &Node, peer: NodeId, tree: &HistoryRun) -> Result<Option<VerifiedGrant>> {
    local_read(node, tree)?;
    if peer == tree.agent { return Ok(None); }
    let nonce = Challenge::random()?;
    let mut exchange = Exchange::open(node, peer, tree).await?;
    let Outcome::Writer(wire) = exchange.call(tree, Query::Writer(nonce.0.to_vec())).await? else {
        return Err(protocol("expected the workspace authority's writer credential"));
    };
    if wire.token.len() > MAX_CREDENTIAL { return Err(protocol("workspace credential is too large")); }
    let proof = Proof(wire.proof.as_slice().try_into().map_err(|_| protocol("invalid workspace signature length"))?);
    let grant = node.grant_store().verify(&tree.agent.into(), &wire.token, &proof, &peer.into(), &challenge(node.key(), peer, tree, &nonce.0), now_ms())?;
    check_writer(node, tree, Some(&grant))?;
    Ok(Some(grant))
}

pub(crate) fn check_writer(node: &Node, tree: &HistoryRun, grant: Option<&VerifiedGrant>) -> Result<()> {
    if let Some(grant) = grant {
        let agent = PublicKey::from(tree.agent).to_string();
        let req = Request::run_history(Action::Write, &agent, &tree.run_id);
        if !node.0.grants.access.allows_presented(std::slice::from_ref(grant), &req, now_ms()) {
            return fail(Errc::PermissionDenied, "workspace writer grant is missing, expired or revoked");
        }
    }
    Ok(())
}
