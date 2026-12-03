mod repair;
mod tree;

pub(crate) use repair::{RepairParts, ReplicaInstall};
pub(super) use tree::TreeEdit;

use super::model::{Checkpoint, HistoryHash, HistoryRun, MAX_PART, Manifest, Part, digest};
use crate::NodeId;
use omgui_trust::NodeIdentity;
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use ring::{aead, digest as sha, hkdf, hmac, rand::{SecureRandom, SystemRandom}};
use rusqlite::types::ValueRef::{Blob, Null};
use rusqlite::{Connection, OptionalExtension, TransactionBehavior, params};
use std::collections::{HashMap, HashSet, hash_map::Entry};
use std::path::Path;
use std::sync::Mutex;

const MAX_COMMITS: usize = 4096;
const MAX_CHUNKS: usize = 65_536;
const MAX_GRAPH_BYTES: usize = 1024 * 1024 * 1024;

pub(crate) struct HistoryStore {
    owner: [u8; 32],
    key: aead::LessSafeKey,
    publication_key: hmac::Key,
    db: Mutex<Connection>,
}

impl HistoryStore {
    fn binding(&self, run: &HistoryRun, kind: Part, hash: &HistoryHash) -> sha::Digest {
        // All but the trailing run ID have fixed widths.
        let mut context = sha::Context::new(&sha::SHA256);
        context.update(&self.owner);
        context.update(run.agent.as_bytes());
        context.update(&[kind_index(kind)]);
        context.update(hash);
        context.update(run.run_id.as_bytes());
        context.finish()
    }

    fn seal_part(&self, run: &HistoryRun, kind: Part, hash: &HistoryHash, bytes: &[u8]) -> Result<([u8; aead::NONCE_LEN], Vec<u8>)> {
        let mut nonce = [0; aead::NONCE_LEN];
        SystemRandom::new().fill(&mut nonce).map_err(|_| crypto_error())?;
        let mut ciphertext = Vec::with_capacity(bytes.len() + self.key.algorithm().tag_len());
        ciphertext.extend_from_slice(bytes);
        let aad = aead::Aad::from(self.binding(run, kind, hash));
        self.key.seal_in_place_append_tag(aead::Nonce::assume_unique_for_key(nonce), aad, &mut ciphertext).map_err(|_| crypto_error())?;
        Ok((nonce, ciphertext))
    }

    pub(crate) fn open(path: &Path, id: &NodeIdentity) -> Result<Self> {
        let owner = id.public_key().0;
        let prk = hkdf::Salt::new(hkdf::HKDF_SHA256, b"omgui-maestro-history-store/1").extract(id.secret_bytes());
        let info: [&[u8]; 2] = [b"part-aes-256-gcm", &owner];
        let key = prk.expand(&info, &aead::AES_256_GCM).map_err(|_| crypto_error())?;
        let key = aead::LessSafeKey::new(aead::UnboundKey::from(key));
        let info: [&[u8]; 2] = [b"publication-hmac-sha256", &owner];
        let publication_key = hmac::Key::from(prk.expand(&info, hmac::HMAC_SHA256).map_err(|_| crypto_error())?);
        let db = Connection::open(path).map_err(db_error)?;
        db.execute_batch(
            "CREATE TABLE IF NOT EXISTS history_parts (
                 owner BLOB NOT NULL, agent BLOB NOT NULL, run_id TEXT NOT NULL,
                 kind INTEGER NOT NULL, hash BLOB NOT NULL,
                 nonce BLOB NOT NULL, ciphertext BLOB NOT NULL,
                 publication BLOB,
                 PRIMARY KEY (owner, agent, run_id, kind, hash)
             ) WITHOUT ROWID;
             CREATE TABLE IF NOT EXISTS history_heads (
                 owner BLOB NOT NULL, agent BLOB NOT NULL, run_id TEXT NOT NULL, hash BLOB NOT NULL,
                 PRIMARY KEY (owner, agent, run_id)
             ) WITHOUT ROWID;",
        ).map_err(db_error)?;
        Ok(Self { owner, key, publication_key, db: Mutex::new(db) })
    }

    pub(crate) fn runs(&self) -> Result<Vec<HistoryRun>> {
        let db = self.db.locked();
        let mut query = db.prepare("SELECT agent, run_id FROM history_heads WHERE owner = ?1 ORDER BY agent, run_id").map_err(db_error)?;
        let mut rows = query.query([&self.owner[..]]).map_err(db_error)?;
        let mut runs = Vec::new();
        while let Some(row) = rows.next().map_err(db_error)? {
            let agent: Vec<u8> = row.get(0).map_err(db_error)?;
            let agent = NodeId::from_bytes(&agent.try_into().map_err(|_| corrupt())?).map_err(|_| corrupt())?;
            let run = HistoryRun { agent, run_id: row.get(1).map_err(db_error)? };
            run.validate().map_err(|_| corrupt())?;
            runs.push(run);
        }
        Ok(runs)
    }

    pub(crate) fn tip(&self, run: &HistoryRun) -> Result<Option<HistoryHash>> {
        let db = self.db.locked();
        let scope = RunStore::new(self, &db, run)?;
        let head = scope.head()?;
        if let Some(hash) = head
            && scope.read(Part::Commit, hash, true)?.is_none()
        {
            return Err(corrupt());
        }
        Ok(head)
    }

    pub(crate) fn commit(&self, run: &HistoryRun, parent: Option<HistoryHash>, snapshot: &Checkpoint) -> Result<HistoryHash> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let scope = RunStore::new(self, &tx, run)?;
        if scope.head()? != parent {
            return fail(Errc::Conflict, "history head changed");
        }
        let manifest = Manifest::build(run, parent, snapshot, |bytes| {
            let hash = digest(Part::Chunk, bytes);
            scope.insert(Part::Chunk, hash, bytes)?;
            Ok(hash)
        })?;
        let bytes = manifest.bytes();
        let hash = digest(Part::Commit, &bytes);
        scope.insert(Part::Commit, hash, &bytes)?;
        scope.advance(hash, parent)?;
        tx.commit().map_err(db_error)?;
        Ok(hash)
    }

    pub(crate) fn restore(&self, run: &HistoryRun, hash: HistoryHash) -> Result<Checkpoint> {
        let db = self.db.locked();
        let scope = RunStore::new(self, &db, run)?;
        let bytes = scope.require_published(Part::Commit, hash)?;
        let manifest = Manifest::parse(run, &bytes)?;
        manifest.restore(|chunk| scope.require_published(Part::Chunk, chunk))
    }

    pub(crate) fn complete(&self, run: &HistoryRun, hash: HistoryHash) -> Result<bool> {
        let db = self.db.locked();
        Ok(RunStore::new(self, &db, run)?.verify(hash, true)?.is_some())
    }

    pub(crate) fn part(&self, run: &HistoryRun, kind: Part, hash: HistoryHash) -> Result<Option<Vec<u8>>> {
        let db = self.db.locked();
        Ok(RunStore::new(self, &db, run)?.read(kind, hash, false)?.map(|part| part.bytes))
    }

    pub(crate) fn offer(&self, run: &HistoryRun, kind: Part, hash: HistoryHash) -> Result<Vec<u8>> {
        let db = self.db.locked();
        RunStore::new(self, &db, run)?.require_published(kind, hash)
    }

    pub(crate) fn stage(&self, run: &HistoryRun, kind: Part, hash: HistoryHash, bytes: &[u8]) -> Result<()> {
        if bytes.is_empty() || bytes.len() > MAX_PART || digest(kind, bytes) != hash {
            return fail(Errc::Corrupt, "invalid history part size or digest");
        }
        if kind == Part::Commit { Manifest::parse(run, bytes)?; }
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        RunStore::new(self, &tx, run)?.insert(kind, hash, bytes)?;
        tx.commit().map_err(db_error)
    }

    // Reserve a single upload root before accepting its parts. A partial transfer can
    // then reuse staged chunks without allowing divergent retries to accumulate data.
    pub(crate) fn reserve_root(&self, run: &HistoryRun, hash: HistoryHash, bytes: &[u8]) -> Result<bool> {
        if digest(Part::Commit, bytes) != hash { return Err(corrupt()); }
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let scope = RunStore::new(self, &tx, run)?;
        let head = scope.head()?;
        let other: bool = tx.query_row(
            "SELECT EXISTS(SELECT 1 FROM history_parts
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND kind = ?4 AND hash <> ?5)",
            params![&self.owner[..], run.agent.as_bytes(), &run.run_id, kind_index(Part::Commit), &hash[..]],
            |row| row.get(0),
        ).map_err(db_error)?;
        if other || head.is_some_and(|head| head != hash) { return fail(Errc::Conflict, "the attachment snapshot has changed"); }
        if head == Some(hash) && scope.verify(hash, true)?.is_some() { return Ok(true); }
        scope.insert(Part::Commit, hash, bytes)?;
        tx.commit().map_err(db_error)?;
        Ok(false)
    }

    pub(crate) fn publish_root(&self, run: &HistoryRun, hash: HistoryHash, authorize: impl FnOnce() -> Result<()>) -> Result<()> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let scope = RunStore::new(self, &tx, run)?;
        let head = scope.head()?;
        if head.is_some_and(|head| head != hash) { return fail(Errc::Conflict, "the attachment snapshot has changed"); }
        scope.advance(hash, head)?;
        authorize()?;
        tx.commit().map_err(db_error)
    }

    #[cfg(test)]
    pub(crate) fn promote(&self, run: &HistoryRun, hash: HistoryHash) -> Result<()> {
        let mut db = self.db.locked();
        let tx = db.transaction_with_behavior(TransactionBehavior::Immediate).map_err(db_error)?;
        let scope = RunStore::new(self, &tx, run)?;
        scope.advance(hash, scope.head()?)?;
        tx.commit().map_err(db_error)
    }
}

struct RunStore<'a> {
    store: &'a HistoryStore,
    db: &'a Connection,
    run: &'a HistoryRun,
}

struct StoredPart {
    bytes: Vec<u8>,
    published: bool,
}

struct VerifiedGraph {
    commits: HashSet<HistoryHash>,
    unpublished: Vec<(Part, HistoryHash)>,
}

impl<'a> RunStore<'a> {
    fn new(store: &'a HistoryStore, db: &'a Connection, run: &'a HistoryRun) -> Result<Self> {
        run.validate()?;
        Ok(Self { store, db, run })
    }

    fn binding(&self, kind: Part, hash: &HistoryHash) -> sha::Digest {
        self.store.binding(self.run, kind, hash)
    }

    fn head(&self) -> Result<Option<HistoryHash>> {
        let bytes: Option<Vec<u8>> = self.db.query_row(
            "SELECT hash FROM history_heads WHERE owner = ?1 AND agent = ?2 AND run_id = ?3",
            params![&self.store.owner[..], self.run.agent.as_bytes(), &self.run.run_id],
            |row| row.get(0),
        ).optional().map_err(db_error)?;
        bytes.map(|bytes| bytes.try_into().map_err(|_| corrupt())).transpose()
    }

    fn read(&self, kind: Part, hash: HistoryHash, published: bool) -> Result<Option<StoredPart>> {
        let mut query = self.db.prepare_cached(
            "SELECT nonce, ciphertext, publication FROM history_parts
             WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND kind = ?4 AND hash = ?5
             AND (NOT ?6 OR publication IS NOT NULL)",
        ).map_err(db_error)?;
        let mut rows = query.query(params![&self.store.owner[..], self.run.agent.as_bytes(), &self.run.run_id, kind_index(kind), &hash[..], published]).map_err(db_error)?;
        let Some(row) = rows.next().map_err(db_error)? else { return Ok(None) };
        let (Blob(nonce), Blob(ciphertext)) = (row.get_ref(0).map_err(db_error)?, row.get_ref(1).map_err(db_error)?) else { return Err(corrupt()) };
        let nonce = aead::Nonce::try_assume_unique_for_key(nonce).map_err(|_| corrupt())?;
        let tag = self.store.key.algorithm().tag_len();
        if !(tag + 1..=tag + MAX_PART).contains(&ciphertext.len()) { return Err(corrupt()); }
        let binding = self.binding(kind, &hash);
        let published = match row.get_ref(2).map_err(db_error)? {
            Null => false,
            Blob(tag) => {
                hmac::verify(&self.store.publication_key, binding.as_ref(), tag).map_err(|_| corrupt())?;
                true
            }
            _ => return Err(corrupt()),
        };
        let mut bytes = ciphertext.to_vec();
        let plaintext = self.store.key.open_in_place(nonce, aead::Aad::from(binding), &mut bytes).map_err(|_| corrupt())?;
        if digest(kind, plaintext) != hash { return Err(corrupt()); }
        let len = plaintext.len();
        bytes.truncate(len);
        Ok(Some(StoredPart { bytes, published }))
    }

    fn require_published(&self, kind: Part, hash: HistoryHash) -> Result<Vec<u8>> {
        self.read(kind, hash, true)?.map(|part| part.bytes).ok_or_else(|| Error::new(Errc::NotFound, "history part is not published"))
    }

    fn insert(&self, kind: Part, hash: HistoryHash, bytes: &[u8]) -> Result<()> {
        if self.read(kind, hash, false)?.is_some() { return Ok(()); }
        let (nonce, ciphertext) = self.store.seal_part(self.run, kind, &hash, bytes)?;
        self.db.prepare_cached(
            "INSERT INTO history_parts (owner, agent, run_id, kind, hash, nonce, ciphertext) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)",
        ).map_err(db_error)?.execute(params![&self.store.owner[..], self.run.agent.as_bytes(), &self.run.run_id, kind_index(kind), &hash[..], &nonce[..], ciphertext]).map_err(db_error)?;
        Ok(())
    }

    fn verify(&self, hash: HistoryHash, published: bool) -> Result<Option<VerifiedGraph>> {
        let mut graph = VerifiedGraph { commits: HashSet::new(), unpublished: Vec::new() };
        let mut chunks = HashMap::new();
        let mut total = 0;
        let mut visiting = HashSet::new();
        let mut pending = vec![(hash, false)];
        while let Some((hash, finished)) = pending.pop() {
            if finished {
                visiting.remove(&hash);
                graph.commits.insert(hash);
                continue;
            }
            if graph.commits.contains(&hash) { continue; }
            if !visiting.insert(hash) { return Err(corrupt()); }
            if graph.commits.len() + visiting.len() > MAX_COMMITS { return Err(graph_limit()); }
            let Some(part) = self.read(Part::Commit, hash, published)? else { return Ok(None) };
            if !part.published { graph.unpublished.push((Part::Commit, hash)); }
            total += part.bytes.len();
            if total > MAX_GRAPH_BYTES { return Err(graph_limit()); }
            let manifest = Manifest::parse(self.run, &part.bytes).map_err(|_| corrupt())?;
            for (hash, expected) in manifest.chunk_sizes() {
                let at_limit = chunks.len() >= MAX_CHUNKS;
                match chunks.entry(hash) {
                    Entry::Occupied(entry) if *entry.get() != expected => return Err(corrupt()),
                    Entry::Occupied(_) => continue,
                    Entry::Vacant(_) if at_limit || total + expected > MAX_GRAPH_BYTES => return Err(graph_limit()),
                    Entry::Vacant(entry) => {
                        let Some(part) = self.read(Part::Chunk, hash, published)? else { return Ok(None) };
                        if part.bytes.len() != expected { return Err(corrupt()); }
                        if !part.published { graph.unpublished.push((Part::Chunk, hash)); }
                        entry.insert(expected);
                        total += expected;
                    }
                }
            }
            pending.push((hash, true));
            pending.extend(manifest.parents().map(|parent| (parent, false)));
        }
        Ok(Some(graph))
    }

    fn advance(&self, hash: HistoryHash, head: Option<HistoryHash>) -> Result<()> {
        let Some(graph) = self.verify(hash, false)? else { return fail(Errc::NotFound, "history graph is incomplete") };
        if head.is_some_and(|head| !graph.commits.contains(&head)) {
            // Already published histories are prefixes of the local head.
            if graph.unpublished.is_empty() { return Ok(()); }
            return fail(Errc::Conflict, "history is not a fast-forward");
        }
        self.publish(graph.unpublished)?;
        if head != Some(hash) { self.set_head(hash)?; }
        Ok(())
    }

    fn publish(&self, parts: Vec<(Part, HistoryHash)>) -> Result<()> {
        if parts.is_empty() { return Ok(()); }
        let mut publish = self.db.prepare_cached(
            "UPDATE history_parts SET publication = ?6 WHERE owner = ?1 AND agent = ?2 AND run_id = ?3 AND kind = ?4 AND hash = ?5",
        ).map_err(db_error)?;
        for (kind, hash) in parts {
            // A transplanted or otherwise invalid marker cannot make staged bytes visible.
            let tag = hmac::sign(&self.store.publication_key, self.binding(kind, &hash).as_ref());
            publish.execute(params![&self.store.owner[..], self.run.agent.as_bytes(), &self.run.run_id, kind_index(kind), &hash[..], tag.as_ref()]).map_err(db_error)?;
        }
        Ok(())
    }

    fn set_head(&self, hash: HistoryHash) -> Result<()> {
        self.db.execute(
            "INSERT INTO history_heads (owner, agent, run_id, hash) VALUES (?1, ?2, ?3, ?4)
             ON CONFLICT (owner, agent, run_id) DO UPDATE SET hash = excluded.hash",
            params![&self.store.owner[..], self.run.agent.as_bytes(), &self.run.run_id, &hash[..]],
        ).map_err(db_error)?;
        Ok(())
    }
}

fn kind_index(kind: Part) -> u8 { match kind { Part::Commit => 0, Part::Chunk => 1 } }
fn db_error(_: rusqlite::Error) -> Error { Error::new(Errc::Io, "history database operation failed") }
fn crypto_error() -> Error { Error::new(Errc::Internal, "history encryption failed") }
fn corrupt() -> Error { Error::new(Errc::Corrupt, "corrupt history part") }
fn graph_limit() -> Error { Error::new(Errc::Rejected, "history graph exceeds verification limits") }

#[cfg(test)]
mod tests {
    use super::*;
    use crate::history::model::{EntryKind, HistoryEntry};

    fn run(id: &NodeIdentity, run_id: &str) -> HistoryRun {
        HistoryRun { agent: id.public_key().try_into().unwrap(), run_id: run_id.into() }
    }

    fn checkpoint(data: &[u8]) -> Checkpoint {
        Checkpoint {
            attempt_id: "attempt-1".into(),
            adapter_version: "private-adapter-version".into(),
            next_step: "restore".into(),
            completed_actions: vec![],
            pending_decisions: vec![],
            entries: vec![HistoryEntry { kind: EntryKind::File, name: "draft.txt".into(), data: data.into() }],
        }
    }

    #[test]
    fn maestro_history_store_encrypts_and_scopes_staging() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("history.sqlite");
        let id = NodeIdentity::from_secret_bytes(&[1; 32]);
        let other = NodeIdentity::from_secret_bytes(&[2; 32]);
        let store = HistoryStore::open(&path, &id).unwrap();
        let first = run(&id, "first");
        let second = run(&id, "second");
        let other_agent = run(&other, "first");
        let data = b"portable payload never written as plaintext";
        let chunk = digest(Part::Chunk, data);
        store.stage(&first, Part::Chunk, chunk, data).unwrap();
        assert_eq!(store.part(&first, Part::Chunk, chunk).unwrap().as_deref(), Some(data.as_slice()));
        assert_eq!(store.offer(&first, Part::Chunk, chunk).unwrap_err().code, Errc::NotFound);
        assert_eq!(store.part(&second, Part::Chunk, chunk).unwrap(), None);
        assert_eq!(store.part(&other_agent, Part::Chunk, chunk).unwrap(), None);
        assert!(store.runs().unwrap().is_empty());

        let commit = store.commit(&first, None, &checkpoint(data)).unwrap();
        let other_store = HistoryStore::open(&path, &other).unwrap();
        assert_eq!(other_store.tip(&first).unwrap(), None);
        assert_eq!(other_store.part(&first, Part::Chunk, chunk).unwrap(), None);
        assert!(other_store.runs().unwrap().is_empty());
        drop(other_store);
        drop(store);
        let disk = std::fs::read(&path).unwrap();
        for secret in [data.as_slice(), b"private-adapter-version", b"draft.txt"] {
            assert!(!disk.windows(secret.len()).any(|window| window == secret));
        }

        let store = HistoryStore::open(&path, &id).unwrap();
        assert_eq!(store.runs().unwrap(), vec![first.clone()]);
        assert_eq!(store.restore(&first, commit).unwrap(), checkpoint(data));
        store.stage(&second, Part::Chunk, chunk, data).unwrap();
        store.db.locked().execute(
            "UPDATE history_parts SET publication = (
                 SELECT publication FROM history_parts
                 WHERE owner = ?1 AND agent = ?1 AND run_id = 'first' AND kind = 1 AND hash = ?2
             ) WHERE owner = ?1 AND agent = ?1 AND run_id = 'second' AND kind = 1 AND hash = ?2",
            params![&id.public_key().0[..], &chunk[..]],
        ).unwrap();
        assert_eq!(store.offer(&second, Part::Chunk, chunk).unwrap_err().code, Errc::Corrupt);
        store.db.locked().execute(
            "UPDATE history_parts SET publication = NULL, (nonce, ciphertext) = (
                 SELECT nonce, ciphertext FROM history_parts
                 WHERE owner = ?1 AND agent = ?1 AND run_id = 'first' AND kind = 1 AND hash = ?2
             ) WHERE owner = ?1 AND agent = ?1 AND run_id = 'second' AND kind = 1 AND hash = ?2",
            params![&id.public_key().0[..], &chunk[..]],
        ).unwrap();
        assert_eq!(store.part(&second, Part::Chunk, chunk).unwrap_err().code, Errc::Corrupt);
        assert_eq!(store.offer(&first, Part::Chunk, chunk).unwrap().as_slice(), data.as_slice());
    }

    #[test]
    fn maestro_history_store_promotes_only_full_ancestry_atomically() {
        let dir = tempfile::tempdir().unwrap();
        let id = NodeIdentity::from_secret_bytes(&[3; 32]);
        let source = HistoryStore::open(&dir.path().join("source.sqlite"), &id).unwrap();
        let replica = HistoryStore::open(&dir.path().join("replica.sqlite"), &id).unwrap();
        let run = run(&id, "run-1");
        let root = source.commit(&run, None, &checkpoint(b"original")).unwrap();
        let tip = source.commit(&run, Some(root), &checkpoint(b"revision")).unwrap();
        let original = digest(Part::Chunk, b"original");
        let revision = digest(Part::Chunk, b"revision");
        let stage = |kind, hash| replica.stage(&run, kind, hash, &source.offer(&run, kind, hash).unwrap()).unwrap();
        for hash in [root, tip] { stage(Part::Commit, hash); }
        stage(Part::Chunk, revision);
        assert_eq!(replica.promote(&run, tip).unwrap_err().code, Errc::NotFound);
        assert!(!replica.complete(&run, tip).unwrap());
        stage(Part::Chunk, original);
        assert!(!replica.complete(&run, tip).unwrap());

        replica.db.locked().execute_batch(
            "CREATE TRIGGER refuse_head BEFORE INSERT ON history_heads BEGIN SELECT RAISE(ABORT, 'unwritable head'); END;",
        ).unwrap();
        assert_eq!(replica.promote(&run, tip).unwrap_err().code, Errc::Io);
        assert_eq!(replica.tip(&run).unwrap(), None);
        for (kind, hash) in [(Part::Commit, root), (Part::Commit, tip), (Part::Chunk, original), (Part::Chunk, revision)] {
            assert_eq!(replica.offer(&run, kind, hash).unwrap_err().code, Errc::NotFound);
        }
        replica.db.locked().execute_batch("DROP TRIGGER refuse_head").unwrap();
        replica.promote(&run, tip).unwrap();
        replica.promote(&run, root).unwrap();
        assert_eq!(replica.tip(&run).unwrap(), Some(tip));
        assert!(replica.complete(&run, tip).unwrap());
        assert_eq!(replica.restore(&run, root).unwrap(), checkpoint(b"original"));

        let divergent = Manifest::build(&run, Some(root), &checkpoint(b"original"), |_| Ok(original)).unwrap().bytes();
        let sibling = digest(Part::Commit, &divergent);
        replica.stage(&run, Part::Commit, sibling, &divergent).unwrap();
        assert_eq!(replica.promote(&run, sibling).unwrap_err().code, Errc::Conflict);
        assert_eq!(replica.commit(&run, Some(root), &checkpoint(b"stale")).unwrap_err().code, Errc::Conflict);
        assert_eq!(replica.tip(&run).unwrap(), Some(tip));
        assert_eq!(replica.offer(&run, Part::Commit, sibling).unwrap_err().code, Errc::NotFound);
        assert_eq!(replica.part(&run, Part::Chunk, digest(Part::Chunk, b"stale")).unwrap(), None);

        replica.db.locked().execute(
            "UPDATE history_parts SET ciphertext = zeroblob(length(ciphertext)) WHERE kind = 1 AND hash = ?1",
            [&original[..]],
        ).unwrap();
        assert_eq!(replica.complete(&run, tip).unwrap_err().code, Errc::Corrupt);
        assert_eq!(replica.offer(&run, Part::Chunk, original).unwrap_err().code, Errc::Corrupt);
        assert_eq!(replica.restore(&run, root).unwrap_err().code, Errc::Corrupt);
    }

    #[test]
    fn maestro_history_store_checks_ancestor_chunk_lengths() {
        let dir = tempfile::tempdir().unwrap();
        let id = NodeIdentity::from_secret_bytes(&[4; 32]);
        let store = HistoryStore::open(&dir.path().join("history.sqlite"), &id).unwrap();
        let run = run(&id, "run-1");
        let actual = b"short";
        let chunk = digest(Part::Chunk, actual);
        let parent = Manifest::build(&run, None, &checkpoint(b"longer than the actual chunk"), |_| Ok(chunk)).unwrap().bytes();
        let root = digest(Part::Commit, &parent);
        let child = Manifest::build(&run, Some(root), &checkpoint(actual), |_| Ok(chunk)).unwrap().bytes();
        let tip = digest(Part::Commit, &child);
        store.stage(&run, Part::Chunk, chunk, actual).unwrap();
        store.stage(&run, Part::Commit, root, &parent).unwrap();
        store.stage(&run, Part::Commit, tip, &child).unwrap();
        assert_eq!(store.promote(&run, tip).unwrap_err().code, Errc::Corrupt);
        assert!(!store.complete(&run, tip).unwrap());
        assert_eq!(store.tip(&run).unwrap(), None);
    }
}
