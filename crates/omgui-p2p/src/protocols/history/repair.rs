use super::{EXCHANGE_TIMEOUT, Exchange, MAX_COMMITS, MAX_REFS, MAX_REQUESTS, Outcome, Query, bounded, count_bytes, hash, work_limit, writer};
use crate::history::{HistoryHash, HistoryRun, HistorySync, Manifest, Part, RepairParts, ReplicaInstall};
use crate::{Node, NodeId, protocol};
use omgui_util::error::{Errc, Result, fail};
use std::collections::{HashMap, HashSet, hash_map::Entry};
use std::sync::Arc;

pub(super) async fn replicate(node: &Node, peer: NodeId, run: &HistoryRun, pin: Option<HistoryHash>) -> Result<HistorySync> {
    transfer(node, peer, Arc::new(run.clone()), pin, ReplicaInstall::FastForward).await
}

pub(crate) async fn from_replica(node: &Node, peer: NodeId, run: &HistoryRun, pin: HistoryHash, mode: ReplicaInstall) -> Result<HistorySync> {
    transfer(node, peer, Arc::new(run.clone()), Some(pin), mode).await
}

async fn transfer(node: &Node, peer: NodeId, run: Arc<HistoryRun>, pin: Option<HistoryHash>, mode: ReplicaInstall) -> Result<HistorySync> {
    let (sync, parts) = bounded(EXCHANGE_TIMEOUT, async {
        let pin = match pin {
            Some(pin) => pin,
            None => match Exchange::open(node, peer, &run).await?.call(&run, Query::Tip(())).await? {
                Outcome::Data(bytes) => hash(&bytes)?,
                Outcome::Absent(()) => return fail(Errc::NotFound, "the source has no history tip for this run"),
                _ => return Err(protocol("expected a history tip reply")),
            },
        };
        let mut exchange = Exchange::open(node, peer, &run).await?;
        // Even a wholly cached pin needs authenticated, currently published remote closure.
        if !exchange.complete(&run, pin).await? {
            return fail(Errc::NotFound, "the replica has no complete copy of the pinned history");
        }
        collect(node, &run, &mut exchange, pin).await
    }).await?;
    let (node, pin) = (node.clone(), sync.commit);
    tokio::task::spawn_blocking(move || node.0.history.install_replica(&run, pin, parts, mode, || {
        if mode == ReplicaInstall::TrustedPin && omgui_trust::is_file_tree(&run.run_id) { writer::local_read(&node, &run)?; }
        Ok(())
    })).await??;
    Ok(sync)
}

async fn collect(node: &Node, run: &Arc<HistoryRun>, exchange: &mut Exchange, pin: HistoryHash) -> Result<(HistorySync, RepairParts)> {
    let mut sync = HistorySync { commit: pin, fetched_commits: 0, fetched_chunks: 0 };
    let mut parts = RepairParts::recovering();
    let (mut commits, mut chunks) = (HashSet::new(), HashMap::new());
    let (mut bytes, mut refs) = (0, 0);
    let mut pending = vec![pin];
    while let Some(pin) = pending.pop() {
        if !commits.insert(pin) { continue; }
        if commits.len() > MAX_COMMITS || commits.len() + chunks.len() >= MAX_REQUESTS as usize { return Err(work_limit()); }
        let (data, fetched) = exchange.repair_part(node, run, Part::Commit, pin, &mut parts, &mut bytes).await?;
        sync.fetched_commits += fetched;
        let manifest = Manifest::parse(run, &data)?;
        pending.extend(manifest.parents());
        for (chunk, size) in manifest.chunk_sizes() {
            refs += 1;
            if refs > MAX_REFS { return Err(work_limit()); }
            match chunks.entry(chunk) {
                Entry::Occupied(old) if *old.get() != size => return fail(Errc::Corrupt, "inconsistent history chunk sizes"),
                Entry::Occupied(_) => continue,
                Entry::Vacant(entry) => { entry.insert(size); }
            }
            if commits.len() + chunks.len() >= MAX_REQUESTS as usize { return Err(work_limit()); }
            let (data, fetched) = exchange.repair_part(node, run, Part::Chunk, chunk, &mut parts, &mut bytes).await?;
            if data.len() != size { return fail(Errc::Corrupt, "the pinned history chunk has the wrong length"); }
            sync.fetched_chunks += fetched;
        }
    }
    Ok((sync, parts))
}

impl Exchange {
    pub(super) async fn repair_part(&mut self, node: &Node, run: &Arc<HistoryRun>, kind: Part, pin: HistoryHash, parts: &mut RepairParts, bytes: &mut usize) -> Result<(Vec<u8>, usize)> {
        let (local, scope) = (node.clone(), Arc::clone(run));
        let replace = parts.allows_replacement();
        let cached = tokio::task::spawn_blocking(move || {
            let store = &local.0.history;
            if replace { store.repair_cache(&scope, kind, pin) } else { store.part(&scope, kind, pin) }
        }).await??;
        if let Some(data) = cached {
            count_bytes(bytes, data.len())?;
            return Ok((data, 0));
        }
        let data = self.download_part(run, kind, pin).await?;
        count_bytes(bytes, data.len())?;
        let (local, scope) = (node.clone(), Arc::clone(run));
        let mut scratch = std::mem::take(parts);
        let (data, scratch) = tokio::task::spawn_blocking(move || -> Result<_> {
            scratch.add(&local.0.history, &scope, kind, pin, &data)?;
            Ok((data, scratch))
        }).await??;
        *parts = scratch;
        Ok((data, 1))
    }
}
