use super::{HistoryHash, HistoryRun, HistoryStore, LockExt, MAX_COMMITS, MAX_GRAPH_BYTES, Manifest, Part, RepairParts, RunStore, TransactionBehavior, corrupt, db_error, digest, graph_limit};
use crate::history::tree::FileTreeView;
use crate::history::tree::model::{Content, Snapshot};
use omgui_util::error::{Errc, Error, Result, fail};
use std::collections::{HashMap, HashSet};

const MAX_TREE_MANIFEST_BYTES: usize = 64 * 1024 * 1024;

pub(crate) enum TreeEdit<'a> {
    Set(Option<&'a [u8]>),
    Resolve(Option<HistoryHash>),
}

impl HistoryStore {
    pub(crate) fn create_tree(&self, run: &HistoryRun) -> Result<()> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let scope = RunStore::new(self, &tx, run)?;
        if scope.head()?.is_some() { return fail(Errc::Conflict, "the file workspace already exists"); }
        scope.save_tree([None; 2], Snapshot::default(), Vec::new())?;
        tx.commit().map_err(db_error)
    }

    pub(crate) fn tree_view(&self, run: &HistoryRun) -> Result<FileTreeView> {
        let db = self.db.locked();
        let scope = RunStore::new(self, &db, run)?;
        let head = scope.head()?.ok_or_else(|| Error::new(Errc::NotFound, "no local copy of this file workspace"))?;
        Ok(view(head, scope.tree_snapshot(head)?))
    }

    pub(crate) fn tree_version(&self, run: &HistoryRun, pin: HistoryHash, path: &str, version: HistoryHash) -> Result<Vec<u8>> {
        let db = self.db.locked();
        let scope = RunStore::new(self, &db, run)?;
        scope.tree_snapshot(pin)?.version(path, version)?.read(|hash| scope.require_published(Part::Chunk, hash))
    }

    /// Trusted, verified and published revisions form a reusable transfer boundary.
    pub(crate) fn has_tree_revision(&self, run: &HistoryRun, pin: HistoryHash) -> Result<bool> {
        let db = self.db.locked();
        Ok(RunStore::new(self, &db, run)?.read(Part::Commit, pin, true)?.is_some())
    }

    pub(crate) fn change_tree(&self, run: &HistoryRun, expected: HistoryHash, path: &str, edit: TreeEdit<'_>, authorize: impl FnOnce() -> Result<()>) -> Result<FileTreeView> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let scope = RunStore::new(self, &tx, run)?;
        if scope.head()? != Some(expected) { return fail(Errc::Conflict, "the file workspace changed; review the current revision"); }
        let mut snapshot = scope.tree_snapshot(expected)?;
        let mut parts = Vec::new();
        match edit {
            TreeEdit::Set(bytes) => {
                let content = bytes.map(|bytes| Content::build(bytes, |hash, data| {
                    scope.insert(Part::Chunk, hash, data)?;
                    parts.push((Part::Chunk, hash));
                    Ok(())
                })).transpose()?;
                if !snapshot.edit(path, content)? {
                    authorize()?;
                    return Ok(view(expected, snapshot));
                }
            }
            TreeEdit::Resolve(choice) => snapshot.resolve(path, choice)?,
        }
        let updated = scope.save_tree([Some(expected), None], snapshot, parts)?;
        authorize()?;
        tx.commit().map_err(db_error)?;
        Ok(updated)
    }

    pub(crate) fn install_tree(&self, run: &HistoryRun, remote: HistoryHash, parts: RepairParts, authorize_import: impl FnOnce() -> Result<()>, authorize_merge: impl Fn() -> Result<()>) -> Result<(FileTreeView, bool)> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let scope = RunStore::new(self, &tx, run)?;
        let local = scope.head()?;
        if local == Some(remote) {
            let snapshot = scope.tree_snapshot(remote)?;
            authorize_import()?;
            return Ok((view(remote, snapshot), false));
        }
        parts.replace(&scope)?;

        let (mut graph, pair) = if let Some(local) = local {
            // The common fast-forward case only reads the new chain and the prior head, not the old DAG.
            let short = Graph::read(&scope, [remote], Some(local))?;
            if short.by_hash.contains_key(&local) && !short.has_new_merge {
                (short, None)
            } else {
                let full = Graph::read(&scope, [local, remote], None)?;
                let index = full.by_hash[&local];
                if !full.revisions[index].published { return Err(corrupt()); }
                let remote_index = full.by_hash[&remote];
                let base = full.merge_base(index, remote_index)?;
                if base == remote_index {
                    // The peer is behind; a replay must not rewind or create a commit.
                    let mut full = full;
                    let snapshot = std::mem::take(&mut full.revisions[index].snapshot);
                    authorize_import()?;
                    return Ok((view(local, snapshot), false));
                }
                let pair = (base != index).then_some((index, remote_index, base));
                (full, pair)
            }
        } else {
            (Graph::read(&scope, [remote], None)?, None)
        };
        if pair.is_some() { authorize_merge()?; }
        let parts = graph.verify_new(&scope)?;
        scope.publish(parts)?;
        let result = if let Some((a, b, base)) = pair {
            let snapshot = graph.merge(a, b, base)?;
            let mut parents = [local, Some(remote)];
            parents.sort_unstable();
            let merged = scope.save_tree(parents, snapshot, Vec::new())?;
            authorize_merge()?;
            merged
        } else {
            let index = graph.by_hash[&remote];
            scope.set_head(remote)?;
            view(remote, std::mem::take(&mut graph.revisions[index].snapshot))
        };
        authorize_import()?;
        tx.commit().map_err(db_error)?;
        Ok((result, true))
    }
}

impl RunStore<'_> {
    fn tree_snapshot(&self, pin: HistoryHash) -> Result<Snapshot> {
        Manifest::parse(self.run, &self.require_published(Part::Commit, pin)?)?.into_tree()
    }

    fn save_tree(&self, parents: [Option<HistoryHash>; 2], snapshot: Snapshot, mut parts: Vec<(Part, HistoryHash)>) -> Result<FileTreeView> {
        let manifest = Manifest::build_tree(self.run, parents, snapshot)?;
        let bytes = manifest.bytes();
        let hash = digest(Part::Commit, &bytes);
        self.insert(Part::Commit, hash, &bytes)?;
        parts.push((Part::Commit, hash));
        self.publish(parts)?;
        self.set_head(hash)?;
        Ok(view(hash, manifest.into_tree()?))
    }
}

fn view(head: HistoryHash, snapshot: Snapshot) -> FileTreeView { FileTreeView { head, files: snapshot.view() } }

struct Revision {
    hash: HistoryHash,
    parents: [Option<usize>; 2],
    snapshot: Snapshot,
    published: bool,
}

#[derive(Default)]
struct Graph {
    by_hash: HashMap<HistoryHash, usize>,
    revisions: Vec<Revision>, // parents before children
    has_new_merge: bool,
}

impl Graph {
    fn read(scope: &RunStore<'_>, heads: impl IntoIterator<Item = HistoryHash>, stop_at: Option<HistoryHash>) -> Result<Self> {
        enum Visit {
            Enter(HistoryHash),
            Exit(HistoryHash, [Option<HistoryHash>; 2], Snapshot, bool),
        }
        let mut pending: Vec<_> = heads.into_iter().map(Visit::Enter).collect();
        let mut visiting = HashSet::new();
        let mut total = 0;
        let mut graph = Self::default();
        while let Some(visit) = pending.pop() {
            match visit {
                Visit::Enter(hash) => {
                    if graph.by_hash.contains_key(&hash) { continue; }
                    if !visiting.insert(hash) { return Err(corrupt()); }
                    if graph.revisions.len() + visiting.len() > MAX_COMMITS { return Err(graph_limit()); }
                    let part = scope.read(Part::Commit, hash, stop_at == Some(hash))?
                        .ok_or_else(|| Error::new(Errc::NotFound, "incomplete file workspace ancestry"))?;
                    total += part.bytes.len();
                    if total > MAX_TREE_MANIFEST_BYTES { return Err(graph_limit()); }
                    let manifest = Manifest::parse(scope.run, &part.bytes)?;
                    let parents = if stop_at == Some(hash) { [None; 2] } else {
                        let mut parents = manifest.parents();
                        [parents.next(), parents.next()]
                    };
                    if !part.published && parents[1].is_some() { graph.has_new_merge = true; }
                    pending.push(Visit::Exit(hash, parents, manifest.into_tree()?, part.published));
                    pending.extend(parents.into_iter().flatten().map(Visit::Enter));
                }
                Visit::Exit(hash, parents, snapshot, published) => {
                    visiting.remove(&hash);
                    let parents = parents.map(|p| p.map(|p| graph.by_hash[&p]));
                    if published && parents.iter().flatten().any(|&p| !graph.revisions[p].published) { return Err(corrupt()); }
                    graph.by_hash.insert(hash, graph.revisions.len());
                    graph.revisions.push(Revision { hash, parents, snapshot, published });
                }
            }
        }
        Ok(graph)
    }

    /// Find the unique maximal common ancestor, discarding non-maximal ancestors even when
    /// different paths through the DAG reach them in a different number of edges.
    fn merge_base(&self, a: usize, b: usize) -> Result<usize> {
        const BOTH: u8 = 3;
        const NON_MAXIMAL: u8 = 4;
        let last = a.max(b);
        let mut marks = vec![0; last + 1];
        marks[a] = 1;
        marks[b] |= 2;
        let mut base = None;
        for i in (0..=last).rev() {
            let mut mark = marks[i];
            if mark == BOTH {
                if base.replace(i).is_some() { return fail(Errc::Conflict, "file workspace branches have ambiguous merge ancestors"); }
                mark |= NON_MAXIMAL;
            }
            for &p in self.revisions[i].parents.iter().flatten() { marks[p] |= mark; }
        }
        base.ok_or_else(|| Error::new(Errc::Conflict, "file workspace branches have no shared ancestor"))
    }

    fn merge(&self, a: usize, b: usize, base: usize) -> Result<Snapshot> {
        Snapshot::merge(&self.revisions[base].snapshot, &self.revisions[a].snapshot, &self.revisions[b].snapshot)
    }

    fn verify_new(&self, scope: &RunStore<'_>) -> Result<Vec<(Part, HistoryHash)>> {
        let mut publish = Vec::new();
        let mut contents = HashMap::new();
        let mut chunks = HashSet::new();
        let mut work = 0;
        for rev in self.revisions.iter().filter(|rev| !rev.published) {
            match rev.parents {
                [None, None] if rev.snapshot.is_empty() => {},
                [Some(a), None] => {
                    // Inherited descriptors were verified at their introducing revision. Only a
                    // new edit can introduce a descriptor or new chunks; merges only union versions.
                    if let Some(content) = rev.snapshot.edit_content(&self.revisions[a].snapshot)
                        .map_err(|reason| Error::new(Errc::Corrupt, reason))?
                    {
                        if let Some(old) = contents.insert(content.id(), content) {
                            if old != content { return fail(Errc::Corrupt, "workspace content digest has inconsistent descriptors"); }
                        } else {
                            content.verify(|hash| {
                                let part = scope.read(Part::Chunk, hash, false)?.ok_or_else(|| Error::new(Errc::NotFound, "missing workspace content chunk"))?;
                                work += part.bytes.len();
                                if work > MAX_GRAPH_BYTES { return Err(graph_limit()); }
                                if !part.published && chunks.insert(hash) { publish.push((Part::Chunk, hash)); }
                                Ok(part.bytes)
                            })?;
                        }
                    }
                }
                [Some(a), Some(b)] => {
                    let base = self.merge_base(a, b).map_err(|_| corrupt())?;
                    if base == a || base == b || self.merge(a, b, base).map_err(|_| corrupt())? != rev.snapshot {
                        return fail(Errc::Corrupt, "workspace merge does not follow from its two parents");
                    }
                }
                _ => return fail(Errc::Corrupt, "invalid file workspace root"),
            }
            publish.push((Part::Commit, rev.hash));
        }
        Ok(publish)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn maestro_recovery_tree_rejects_a_canonical_but_invented_merge() {
        let id = omgui_trust::NodeIdentity::from_secret_bytes(&[1; 32]);
        let store = HistoryStore::open(std::path::Path::new(":memory:"), &id).unwrap();
        let run = HistoryRun { agent: id.public_key().try_into().unwrap(), run_id: "files-v1-00000000000000000000000000000001".into() };
        store.create_tree(&run).unwrap();
        let base = store.tree_view(&run).unwrap().head;
        let local = store.change_tree(&run, base, "left", TreeEdit::Set(Some(b"left")), || Ok(())).unwrap();
        let stage = |parents, snapshot| {
            let data = Manifest::build_tree(&run, parents, snapshot).unwrap().bytes();
            let hash = digest(Part::Commit, &data);
            store.stage(&run, Part::Commit, hash, &data).unwrap();
            hash
        };
        let mut right = Snapshot::default();
        let content = Content::build(b"right", |hash, bytes| store.stage(&run, Part::Chunk, hash, bytes)).unwrap();
        let version = content.id();
        right.edit("right", Some(content)).unwrap();
        let remote = stage([Some(base), None], right.clone());
        let mut parents = [Some(local.head), Some(remote)];
        parents.sort_unstable();
        let invented = stage(parents, right); // A real merge cannot discard the left-only file.
        assert_eq!(store.install_tree(&run, invented, RepairParts::default(), || Ok(()), || Ok(())).unwrap_err().code, Errc::Corrupt);
        assert_eq!(store.tree_view(&run).unwrap(), local);
        assert_eq!(store.offer(&run, Part::Commit, remote).unwrap_err().code, Errc::NotFound);
        assert_eq!(store.install_tree(&run, remote, RepairParts::default(), || Ok(()), || fail(Errc::PermissionDenied, "read-only")).unwrap_err().code, Errc::PermissionDenied);
        let (merged, _) = store.install_tree(&run, remote, RepairParts::default(), || Ok(()), || Ok(())).unwrap();
        assert_eq!(merged.files.iter().map(|file| file.path.as_str()).collect::<Vec<_>>(), ["left", "right"]);
        assert_eq!(store.tree_version(&run, remote, "right", version).unwrap(), b"right");
        assert_eq!(store.change_tree(&run, local.head, "left", TreeEdit::Set(None), || Ok(())).unwrap_err().code, Errc::Conflict);
        assert_eq!(store.install_tree(&run, remote, RepairParts::default(), || Ok(()), || panic!("older tip cannot merge")).unwrap(), (merged, false));
    }

    fn dag(parents: &[[Option<usize>; 2]]) -> Graph {
        Graph { revisions: parents.iter().enumerate().map(|(i, &parents)| Revision {
            hash: [i as u8; 32], parents, snapshot: Snapshot::default(), published: true,
        }).collect(), ..Graph::default() }
    }

    #[test]
    fn maestro_recovery_tree_uses_maximal_base_not_shortest_path() {
        let graph = dag(&[
            [None, None], [Some(0), None], [Some(1), None], [Some(2), None],
            [Some(3), Some(0)], [Some(3), Some(1)],
        ]);
        assert_eq!(graph.merge_base(4, 5).unwrap(), 3);
        assert_eq!(graph.merge_base(5, 4).unwrap(), 3);
        assert_eq!(graph.merge_base(3, 4).unwrap(), 3);
    }

    #[test]
    fn maestro_recovery_tree_refuses_ambiguous_and_disconnected_bases() {
        let graph = dag(&[
            [None, None], [Some(0), None], [Some(0), None],
            [Some(1), Some(2)], [Some(1), Some(2)], [None, None],
        ]);
        assert_eq!(graph.merge_base(3, 4).unwrap_err().code, Errc::Conflict);
        assert_eq!(graph.merge_base(4, 5).unwrap_err().code, Errc::Conflict);
    }
}
