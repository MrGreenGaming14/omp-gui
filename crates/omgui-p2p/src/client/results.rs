use super::files;
use crate::history::{Manifest, Part};
use crate::runner::model::{hash, key};
use crate::{EntryKind, HistoryHash, HistoryRun, Node, NodeId, RunPhase, RunState};
use omgui_trust::{Action, PublicKey, Request};
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::time::now_ms;
use std::path::PathBuf;

#[derive(Clone, Debug)]
pub struct ClientResult {
    pub name: String,
    pub size: u64,
    pub saved: Option<PathBuf>,
}

#[derive(Clone, PartialEq, Eq)]
struct ResultPin {
    run: HistoryRun,
    runner: NodeId,
    attempt: String,
    hash: HistoryHash,
}

impl ResultPin {
    fn new(agent: NodeId, state: &RunState) -> Result<Self> {
        state.validate()?;
        if state.phase() != RunPhase::Completed { return fail(Errc::Conflict, "this run is not confirmed complete"); }
        Ok(Self {
            run: HistoryRun { agent, run_id: state.run_id.clone() }, runner: key(&state.runner)?,
            attempt: state.attempt_id.clone(), hash: hash(&state.checkpoint)?,
        })
    }

    async fn authorize(&self, node: &Node) -> Result<()> {
        let state = node.agent_run_state(self.run.agent, &self.run.run_id).await?;
        if *self != Self::new(self.run.agent, &state)? {
            return fail(Errc::Conflict, "the authority's completed result differs from the displayed run; refresh it first");
        }
        Ok(())
    }

    fn manifest(&self, node: &Node) -> Result<Manifest> {
        let manifest = Manifest::parse(&self.run, &node.0.history.offer(&self.run, Part::Commit, self.hash)?)?;
        if manifest.attempt_id() != self.attempt {
            return fail(Errc::Corrupt, "the result checkpoint belongs to a different attempt");
        }
        Ok(manifest)
    }

    fn permits_cached_read(&self, node: &Node, source: NodeId) -> Result<bool> {
        if source == node.key() { return Ok(source == self.runner); }
        let authority = PublicKey::from(self.run.agent).to_string();
        node.grant_store().permits_local(&node.0.grants.identity, &PublicKey::from(source),
            &Request::run_history(Action::Read, &authority, &self.run.run_id), now_ms())
    }

    async fn verified_source(&self, node: &Node) -> Result<NodeId> {
        // A producer can read its own verified output after the same live authority
        // check. Other local copies need a still-valid grant from their proven replica.
        let cached = if self.runner == node.key() { Some(self.runner) }
            else { node.0.agent.client_result_source(&self.run, self.hash)? };
        let mut corrupt = false;
        if let Some(source) = cached && self.permits_cached_read(node, source)? {
            let (n, pin) = (node.clone(), self.clone());
            match tokio::task::spawn_blocking(move || -> Result<bool> {
                if !n.0.history.complete(&pin.run, pin.hash)? { return Ok(false); }
                pin.manifest(&n)?;
                Ok(true)
            }).await? {
                Ok(true) => return Ok(source),
                Ok(false) => {}
                Err(error) if error.code == Errc::Corrupt => corrupt = true,
                Err(error) => return Err(error),
            }
        }
        let now = now_ms();
        let resource = self.run.resource();
        let mut sources: Vec<_> = node.grant_store().received_all()?.into_iter()
            .filter(|g| g.live(now) && g.scopes().is_ok_and(|scopes| {
                scopes.iter().any(|s| s.resource == resource && s.actions.contains(&Action::Read))
            }))
            .filter_map(|g| NodeId::try_from(g.root).ok()).collect();
        sources.retain(|&source| source != node.key());
        sources.sort_unstable_by_key(|&source| (source != self.runner, source));
        sources.dedup();
        if sources.is_empty() {
            if corrupt { return fail(Errc::Corrupt, "the cached result is corrupt and no authorized replica is available"); }
            return fail(Errc::PermissionDenied, "result unavailable: no scoped history read grant from the runner or a replica");
        }
        let mut first_error = None;
        for source in sources {
            let error = match node.repair_history(&self.run, self.hash, &[source]).await {
                Ok(_) if self.permits_cached_read(node, source)? => {
                    node.0.agent.remember_client_result_source(&self.run, self.hash, source)?;
                    return Ok(source);
                }
                Ok(_) => Error::new(Errc::PermissionDenied, "the scoped history grant ended during transfer"),
                Err(e) => e,
            };
            if first_error.is_none() { first_error = Some(error); }
        }
        Err(first_error.expect("at least one result source was tried"))
    }
}

impl Node {
    /// List only verified outputs at the authority-confirmed completed checkpoint.
    pub async fn client_results(&self, agent: NodeId, state: &RunState) -> Result<Vec<ClientResult>> {
        let pin = ResultPin::new(agent, state)?;
        pin.authorize(self).await?;
        let source = pin.verified_source(self).await?;
        let node = self.clone();
        tokio::task::spawn_blocking(move || {
            let manifest = pin.manifest(&node)?;
            let mut saved = node.0.agent.client_saved_paths(&pin.run, pin.hash)?;
            if !pin.permits_cached_read(&node, source)? { return fail(Errc::PermissionDenied, "the scoped result history grant ended"); }
            Ok(manifest.entries().filter(|(kind, _, _)| *kind == EntryKind::Result).map(|(_, name, size)| ClientResult {
                name: name.to_owned(), size: size as u64, saved: saved.remove(name),
            }).collect())
        }).await?
    }

    /// Export a single verified output to an explicitly chosen destination without clobbering.
    /// A repeat returns the recorded path; an interrupted export resumes its reserved path.
    pub async fn save_client_result(&self, agent: NodeId, state: &RunState, name: &str, path: PathBuf) -> Result<PathBuf> {
        let pin = ResultPin::new(agent, state)?;
        pin.authorize(self).await?;
        let source = pin.verified_source(self).await?;
        if let Some(saved) = self.0.agent.client_saved_path(&pin.run, pin.hash, name)? {
            if !pin.permits_cached_read(self, source)? { return fail(Errc::PermissionDenied, "the scoped result history grant ended"); }
            return Ok(saved);
        }
        let (node, local_pin, name) = (self.clone(), pin.clone(), name.to_owned());
        let (name, data) = tokio::task::spawn_blocking(move || {
            let entry = local_pin.manifest(&node)?.entry(EntryKind::Result, &name,
                |chunk| node.0.history.offer(&local_pin.run, Part::Chunk, chunk))?;
            let data = entry.ok_or_else(|| Error::new(Errc::NotFound, "no result with that name exists at the completed checkpoint"))?;
            Ok::<_, Error>((name, data))
        }).await??;
        // Do not publish if RunHistory or the authority's live Read ended during the download.
        pin.authorize(self).await?;
        let node = self.clone();
        tokio::task::spawn_blocking(move || {
            if !pin.permits_cached_read(&node, source)? { return fail(Errc::PermissionDenied, "the scoped result history grant ended"); }
            node.0.agent.publish_client_save(&pin.run, pin.hash, &name, || files::new_destination(&path),
                |stage| files::prepare_result(stage, &data),
                |target, stage| files::publish_result(target, stage, &data))
        }).await?
    }
}
