use super::*;
use std::fs::File;
use std::io::{Read, Seek, Write};

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum ReplicaInstall {
    Exact,
    FastForward,
    TrustedPin,
}

/// A transfer can span hundreds of MiB; keep only metadata in memory. The scratch
/// file holds locally sealed parts and is never visible to read/serve paths.
#[derive(Default)]
pub(crate) struct RepairParts {
    file: Option<File>,
    parts: Vec<SealedPart>,
    replace_corrupt: bool,
}

struct SealedPart {
    kind: Part,
    hash: HistoryHash,
    nonce: [u8; aead::NONCE_LEN],
    len: usize,
}

impl RepairParts {
    pub(crate) fn recovering() -> Self { Self { replace_corrupt: true, ..Self::default() } }

    pub(crate) fn allows_replacement(&self) -> bool { self.replace_corrupt }

    pub(crate) fn add(&mut self, store: &HistoryStore, run: &HistoryRun, kind: Part, hash: HistoryHash, data: &[u8]) -> Result<()> {
        if data.is_empty() || data.len() > MAX_PART || digest(kind, data) != hash { return Err(corrupt()); }
        let (nonce, ciphertext) = store.seal_part(run, kind, &hash, data)?;
        if self.file.is_none() { self.file = Some(tempfile::tempfile().map_err(scratch_error)?); }
        let file = self.file.as_mut().expect("repair scratch file was created");
        file.write_all(&ciphertext).map_err(scratch_error)?;
        self.parts.push(SealedPart { kind, hash, nonce, len: ciphertext.len() });
        Ok(())
    }

    pub(super) fn replace(self, scope: &RunStore<'_>) -> Result<()> {
        let Some(mut file) = self.file else { return Ok(()) };
        file.rewind().map_err(scratch_error)?;
        let mut ciphertext = Vec::new();
        for part in self.parts {
            ciphertext.resize(part.len, 0);
            file.read_exact(&mut ciphertext).map_err(scratch_error)?;
            scope.replace_part(part, &ciphertext, self.replace_corrupt)?;
        }
        Ok(())
    }
}

impl HistoryStore {
    /// Corruption is only treated as a cache miss on paths that will obtain or
    /// price a verified replacement. Normal reads remain strict.
    pub(crate) fn repair_cache(&self, run: &HistoryRun, kind: Part, hash: HistoryHash) -> Result<Option<Vec<u8>>> {
        match self.part(run, kind, hash) {
            Err(error) if error.code == Errc::Corrupt => Ok(None),
            result => result,
        }
    }

    /// A recorded hash for checking ancestry/placement, not evidence of readable bytes.
    pub(crate) fn recorded_tip(&self, run: &HistoryRun) -> Result<Option<HistoryHash>> {
        let db = self.db.locked();
        RunStore::new(self, &db, run)?.head()
    }

    pub(crate) fn is_recorded_ancestor(&self, run: &HistoryRun, pin: HistoryHash) -> Result<bool> {
        let db = self.db.locked();
        let scope = RunStore::new(self, &db, run)?;
        match scope.head()? {
            Some(head) => scope.includes(head, pin),
            None => Ok(false),
        }
    }

    pub(crate) fn has_trusted_pin(&self, run: &HistoryRun, pin: HistoryHash) -> Result<bool> {
        let db = self.db.locked();
        RunStore::new(self, &db, run)?.trusted_pin(pin)
    }

    pub(crate) fn install_replica(&self, run: &HistoryRun, pin: HistoryHash, parts: RepairParts, mode: ReplicaInstall, authorize: impl FnOnce() -> Result<()>) -> Result<()> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let scope = RunStore::new(self, &tx, run)?;
        if mode == ReplicaInstall::TrustedPin && !scope.trusted_pin(pin)? {
            return fail(Errc::PermissionDenied, "repair from this storage requires a previously trusted pin");
        }
        parts.replace(&scope)?;
        let Some(graph) = scope.verify(pin, false)? else { return fail(Errc::NotFound, "pinned history is incomplete") };
        let advance = if mode == ReplicaInstall::FastForward {
            let head = scope.head()?;
            if let Some(head) = head && !graph.commits.contains(&head) {
                if !graph.unpublished.is_empty() && !scope.includes(head, pin)? {
                    return fail(Errc::Conflict, "history is not a fast-forward");
                }
                false
            } else {
                head != Some(pin)
            }
        } else {
            false
        };
        scope.publish(graph.unpublished)?;
        if advance { scope.set_head(pin)?; }
        authorize()?;
        tx.commit().map_err(db_error)
    }
}

impl RunStore<'_> {
    fn replace_part(&self, SealedPart { kind, hash, nonce, .. }: SealedPart, ciphertext: &[u8], replace_corrupt: bool) -> Result<()> {
        match self.read(kind, hash, false) {
            // Another transfer may have completed since we inspected the cache.
            Ok(Some(_)) => return Ok(()),
            Ok(None) => {}
            Err(error) if error.code == Errc::Corrupt && replace_corrupt => {}
            Err(error) => return Err(error),
        }
        self.db.prepare_cached(
            "INSERT INTO history_parts (owner, agent, run_id, kind, hash, nonce, ciphertext)
             VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)
             ON CONFLICT (owner, agent, run_id, kind, hash) DO UPDATE SET
             nonce = excluded.nonce, ciphertext = excluded.ciphertext, publication = NULL",
        ).map_err(db_error)?.execute(params![&self.store.owner[..], self.run.agent.as_bytes(), &self.run.run_id,
            kind_index(kind), &hash[..], &nonce[..], ciphertext]).map_err(db_error)?;
        Ok(())
    }

    fn trusted_pin(&self, pin: HistoryHash) -> Result<bool> {
        // A valid membership tag attests to the exact hash, even when its encrypted
        // bytes are damaged. Never trust a bare, unauthenticated head pointer.
        let published = self.db.prepare_cached(
            "SELECT publication FROM history_parts WHERE owner = ?1 AND agent = ?2
             AND run_id = ?3 AND kind = 0 AND hash = ?4",
        ).map_err(db_error)?.query_row(
            params![&self.store.owner[..], self.run.agent.as_bytes(), &self.run.run_id, &pin[..]],
            |row| Ok(matches!(row.get_ref(0)?, Blob(tag) if hmac::verify(&self.store.publication_key, self.binding(Part::Commit, &pin).as_ref(), tag).is_ok())),
        ).optional().map_err(db_error)?.unwrap_or(false);
        if published { return Ok(true); }
        match self.head()? {
            Some(head) if head != pin => self.includes(head, pin),
            _ => Ok(false),
        }
    }

    fn includes(&self, head: HistoryHash, pin: HistoryHash) -> Result<bool> {
        let mut pending = vec![head];
        let mut seen = HashSet::new();
        while let Some(hash) = pending.pop() {
            if hash == pin { return Ok(true); }
            if !seen.insert(hash) { continue; }
            if seen.len() > MAX_COMMITS { return Err(graph_limit()); }
            match self.read(Part::Commit, hash, true) {
                Ok(Some(part)) => pending.extend(Manifest::parse(self.run, &part.bytes)?.parents()),
                Ok(None) => {}
                Err(error) if error.code == Errc::Corrupt => {} // No authenticated ancestry through this node.
                Err(error) => return Err(error),
            }
        }
        Ok(false)
    }
}

fn scratch_error(_: std::io::Error) -> Error { Error::new(Errc::Io, "could not read or write temporary history repair data") }

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{EntryKind, HistoryEntry};

    fn checkpoint(data: &[u8]) -> Checkpoint {
        Checkpoint {
            attempt_id: "attempt".into(), adapter_version: "local/1".into(), next_step: "resume".into(),
            completed_actions: vec![], pending_decisions: vec![],
            entries: vec![HistoryEntry { kind: EntryKind::File, name: "work.txt".into(), data: data.into() }],
        }
    }

    fn fixture() -> (HistoryStore, HistoryStore, HistoryRun) {
        let source = NodeIdentity::from_secret_bytes(&[25; 32]);
        let replica = NodeIdentity::from_secret_bytes(&[26; 32]);
        let run = HistoryRun { agent: source.public_key().try_into().unwrap(), run_id: "repair-test".into() };
        // In-memory fixtures still use the real encrypted, transaction-backed SQL store.
        let src = HistoryStore::open(Path::new(":memory:"), &source).unwrap();
        let dst = HistoryStore::open(Path::new(":memory:"), &replica).unwrap();
        (src, dst, run)
    }

    fn collect(source: &HistoryStore, replica: &HistoryStore, run: &HistoryRun, parts: &[(Part, HistoryHash)]) -> RepairParts {
        let mut pending = RepairParts::recovering();
        for &(kind, hash) in parts { pending.add(replica, run, kind, hash, &source.offer(run, kind, hash).unwrap()).unwrap(); }
        pending
    }

    #[test]
    fn maestro_recovery_replaces_only_verified_rows_after_the_whole_transaction_succeeds() {
        let (source, replica, run) = fixture();
        let original = checkpoint(b"original");
        let latest = checkpoint(b"new");
        let base = source.commit(&run, None, &original).unwrap();
        let tip = source.commit(&run, Some(base), &latest).unwrap();
        let old_chunk = digest(Part::Chunk, b"original");
        let new_chunk = digest(Part::Chunk, b"new");
        let all = [(Part::Commit, base), (Part::Commit, tip), (Part::Chunk, old_chunk), (Part::Chunk, new_chunk)];
        let install = |parts, mode| replica.install_replica(&run, tip, collect(&source, &replica, &run, parts), mode, || Ok(()));
        install(&all, ReplicaInstall::FastForward).unwrap();
        let unrelated = digest(Part::Chunk, b"unrelated staging");
        replica.stage(&run, Part::Chunk, unrelated, b"unrelated staging").unwrap();
        {
            let db = replica.db.locked();
            db.execute("UPDATE history_parts SET publication = zeroblob(32) WHERE kind = 0 AND hash = ?1", [&base[..]]).unwrap();
            db.execute("UPDATE history_parts SET ciphertext = zeroblob(length(ciphertext)) WHERE kind = 1 AND hash = ?1", [&new_chunk[..]]).unwrap();
        }

        let damaged = [(Part::Commit, base), (Part::Chunk, new_chunk)];
        assert_eq!(install(&damaged[..1], ReplicaInstall::Exact).unwrap_err().code, Errc::Corrupt);
        assert_eq!(replica.offer(&run, Part::Commit, base).unwrap_err().code, Errc::Corrupt);
        assert_eq!(replica.offer(&run, Part::Chunk, new_chunk).unwrap_err().code, Errc::Corrupt);
        let pending = collect(&source, &replica, &run, &damaged);
        assert_eq!(replica.install_replica(&run, tip, pending, ReplicaInstall::Exact, || fail(Errc::PermissionDenied, "grant ended"))
            .unwrap_err().code, Errc::PermissionDenied);
        assert_eq!(replica.offer(&run, Part::Commit, base).unwrap_err().code, Errc::Corrupt);
        assert_eq!(replica.offer(&run, Part::Chunk, new_chunk).unwrap_err().code, Errc::Corrupt);

        let pending = collect(&source, &replica, &run, &damaged[..1]);
        replica.install_replica(&run, base, pending, ReplicaInstall::TrustedPin, || Ok(())).unwrap();
        assert_eq!(replica.restore(&run, base).unwrap(), original, "authenticated ancestry allows repairing even a damaged publication tag");
        assert_eq!(replica.tip(&run).unwrap(), Some(tip));
        assert_eq!(replica.restore(&run, tip).unwrap_err().code, Errc::Corrupt, "an exact pin does not silently repair the rest of the branch");
        install(&damaged[1..], ReplicaInstall::FastForward).unwrap();
        assert_eq!(replica.restore(&run, tip).unwrap(), latest);
        assert_eq!(replica.offer(&run, Part::Chunk, unrelated).unwrap_err().code, Errc::NotFound);
    }

    #[test]
    fn maestro_recovery_staging_does_not_establish_a_trusted_pin() {
        let (source, replica, run) = fixture();
        let root = source.commit(&run, None, &checkpoint(b"original")).unwrap();
        let chunk = digest(Part::Chunk, b"original");
        replica.stage(&run, Part::Commit, root, &source.offer(&run, Part::Commit, root).unwrap()).unwrap();
        let pending = collect(&source, &replica, &run, &[(Part::Chunk, chunk)]);
        assert_eq!(replica.install_replica(&run, root, pending, ReplicaInstall::TrustedPin, || Ok(())).unwrap_err().code, Errc::PermissionDenied);
        assert_eq!(replica.restore(&run, root).unwrap_err().code, Errc::NotFound);
        assert!(replica.part(&run, Part::Chunk, chunk).unwrap().is_none());
        assert_eq!(replica.tip(&run).unwrap(), None);
    }
}
