use std::collections::HashSet;

use omgui_util::error::{Errc, Error, Result};
use prost::Message;
use ring::digest::{Context, SHA256};

use crate::NodeId;
use super::tree::model::Snapshot;

pub type HistoryHash = [u8; 32];

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HistoryRun {
    pub agent: NodeId,
    pub run_id: String,
}

impl HistoryRun {
    pub fn resource(&self) -> omgui_trust::Resource {
        omgui_trust::Resource::RunHistory { agent: omgui_trust::PublicKey::from(self.agent).to_string(), run_id: self.run_id.clone() }
    }

    pub(crate) fn validate(&self) -> Result<()> { validate_run_id(&self.run_id).map_err(invalid) }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, prost::Enumeration)]
#[repr(i32)]
pub enum EntryKind {
    Message = 1,
    Decision = 2,
    Memory = 3,
    Input = 4,
    File = 5,
    Result = 6,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HistoryEntry {
    pub kind: EntryKind,
    pub name: String,
    pub data: Vec<u8>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Checkpoint {
    pub attempt_id: String,
    pub adapter_version: String,
    pub next_step: String,
    pub completed_actions: Vec<String>,
    pub pending_decisions: Vec<String>,
    pub entries: Vec<HistoryEntry>,
}

pub(crate) const MAX_PART: usize = 512 * 1024;
const MAX_ENTRY: usize = 16 * 1024 * 1024;
const MAX_SNAPSHOT: usize = 128 * 1024 * 1024;
const MAX_ITEMS: usize = 4096;
const MAX_ID: usize = 1024;
const VERSION: u32 = 1;
const TREE_VERSION: u32 = 2;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Part { Commit, Chunk }

pub(crate) fn digest(kind: Part, data: &[u8]) -> HistoryHash {
    let mut ctx = Context::new(&SHA256);
    ctx.update(match kind {
        Part::Commit => b"omgui-history/1/commit\0",
        Part::Chunk => b"omgui-history/1/chunk\0",
    });
    ctx.update(data);
    ctx.finish().as_ref().try_into().expect("SHA-256 returns a 32-byte digest")
}

// The v1 wire format is ordered prost encoding, including ordered repeated fields.
#[derive(Clone, PartialEq, Message)]
struct WireManifest {
    #[prost(uint32, tag = "1")]
    version: u32,
    #[prost(bytes = "vec", tag = "2")]
    agent: Vec<u8>,
    #[prost(string, tag = "3")]
    run_id: String,
    #[prost(bytes = "vec", optional, tag = "4")]
    parent: Option<Vec<u8>>,
    #[prost(string, tag = "5")]
    attempt_id: String,
    #[prost(string, tag = "6")]
    adapter_version: String,
    #[prost(string, tag = "7")]
    next_step: String,
    #[prost(string, repeated, tag = "8")]
    completed_actions: Vec<String>,
    #[prost(string, repeated, tag = "9")]
    pending_decisions: Vec<String>,
    #[prost(message, repeated, tag = "10")]
    entries: Vec<WireEntry>,
    #[prost(message, optional, tag = "11")]
    tree: Option<Snapshot>,
    #[prost(bytes = "vec", optional, tag = "12")]
    merge_parent: Option<Vec<u8>>,
}

#[derive(Clone, PartialEq, Message)]
struct WireEntry {
    #[prost(enumeration = "EntryKind", tag = "1")]
    kind: i32,
    #[prost(string, tag = "2")]
    name: String,
    #[prost(uint32, tag = "3")]
    size: u32,
    #[prost(bytes = "vec", repeated, tag = "4")]
    chunks: Vec<Vec<u8>>,
}

#[derive(Debug)]
pub(crate) struct Manifest(WireManifest);

impl Manifest {
    pub(crate) fn build(run: &HistoryRun, parent: Option<HistoryHash>, snapshot: &Checkpoint, mut put: impl FnMut(&[u8]) -> Result<HistoryHash>) -> Result<Self> {
        run.validate()?;
        if run.run_id.starts_with(omgui_trust::FILE_TREE_PREFIX) { return Err(invalid("file trees are not runnable history")); }
        let Checkpoint { attempt_id, adapter_version, next_step, completed_actions, pending_decisions, entries } = snapshot;
        validate_metadata(attempt_id, adapter_version, next_step, completed_actions, pending_decisions).map_err(invalid)?;
        validate_entries(entries.iter().map(|e| Ok((e.kind, e.name.as_str(), e.data.len())))).map_err(invalid)?;
        let mut wire = WireManifest {
            version: VERSION,
            agent: run.agent.as_bytes().to_vec(),
            run_id: run.run_id.clone(),
            parent: parent.map(|h| h.to_vec()),
            attempt_id: attempt_id.clone(),
            adapter_version: adapter_version.clone(),
            next_step: next_step.clone(),
            completed_actions: completed_actions.clone(),
            pending_decisions: pending_decisions.clone(),
            entries: entries.iter().map(|e| WireEntry {
                kind: e.kind as i32,
                name: e.name.clone(),
                size: e.data.len() as u32,
                // Size the actual wire shape before writing any chunks.
                chunks: vec![vec![0; 32]; e.data.len().div_ceil(MAX_PART)],
            }).collect(),
            tree: None,
            merge_parent: None,
        };
        if wire.encoded_len() > MAX_PART { return Err(invalid("history manifest exceeds the part limit")); }
        for (entry, source) in wire.entries.iter_mut().zip(entries) {
            for (hash, data) in entry.chunks.iter_mut().zip(source.data.chunks(MAX_PART)) {
                hash.copy_from_slice(&put(data)?);
            }
        }
        Ok(Self(wire))
    }

    pub(crate) fn bytes(&self) -> Vec<u8> { self.0.encode_to_vec() }

    pub(crate) fn build_tree(run: &HistoryRun, parents: [Option<HistoryHash>; 2], snapshot: Snapshot) -> Result<Self> {
        if !omgui_trust::is_file_tree(&run.run_id) { return Err(invalid("invalid file workspace ID")); }
        snapshot.validate().map_err(invalid)?;
        let [parent, merge_parent] = parents;
        if merge_parent.is_some_and(|b| !parent.is_some_and(|a| a < b)) {
            return Err(invalid("invalid file workspace merge parents"));
        }
        let wire = WireManifest {
            version: TREE_VERSION,
            agent: run.agent.as_bytes().to_vec(),
            run_id: run.run_id.clone(),
            parent: parent.map(|hash| hash.to_vec()),
            merge_parent: merge_parent.map(|hash| hash.to_vec()),
            tree: Some(snapshot),
            ..WireManifest::default()
        };
        if wire.encoded_len() > MAX_PART { return Err(invalid("file workspace manifest exceeds the part limit")); }
        Ok(Self(wire))
    }

    pub(crate) fn parse(run: &HistoryRun, data: &[u8]) -> Result<Self> {
        if data.len() > MAX_PART { return Err(corrupt("history manifest exceeds the part limit")); }
        let wire = WireManifest::decode(data).map_err(|_| corrupt("malformed history manifest"))?;
        if wire.agent.as_slice() != run.agent.as_bytes() || wire.run_id != run.run_id {
            return Err(corrupt("history manifest belongs to a different run"));
        }
        validate_run_id(&wire.run_id).map_err(corrupt)?;
        let tree = omgui_trust::is_file_tree(&run.run_id);
        if (tree && wire.version != TREE_VERSION) || (!tree && (run.run_id.starts_with(omgui_trust::FILE_TREE_PREFIX) || wire.version != VERSION)) {
            return Err(corrupt("unsupported history manifest version or namespace"));
        }
        if wire.parent.as_ref().is_some_and(|hash| hash.len() != 32) { return Err(corrupt("malformed history parent hash")); }
        if tree {
            if !wire.attempt_id.is_empty() || !wire.adapter_version.is_empty() || !wire.next_step.is_empty()
                || !wire.completed_actions.is_empty() || !wire.pending_decisions.is_empty() || !wire.entries.is_empty()
                || wire.merge_parent.as_ref().is_some_and(|b| b.len() != 32 || !wire.parent.as_ref().is_some_and(|a| a < b))
            {
                return Err(corrupt("invalid file workspace manifest fields"));
            }
            wire.tree.as_ref().ok_or_else(|| corrupt("missing file workspace snapshot"))?.validate().map_err(corrupt)?;
        } else {
            if wire.tree.is_some() || wire.merge_parent.is_some() { return Err(corrupt("invalid checkpoint fields")); }
            validate_metadata(&wire.attempt_id, &wire.adapter_version, &wire.next_step, &wire.completed_actions, &wire.pending_decisions).map_err(corrupt)?;
            validate_entries(wire.entries.iter().map(|entry| {
                let kind = EntryKind::try_from(entry.kind).map_err(|_| "unknown history entry kind")?;
                let size = entry.size as usize;
                if entry.chunks.len() != size.div_ceil(MAX_PART) || entry.chunks.iter().any(|h| h.len() != 32) {
                    return Err("invalid history chunk references");
                }
                Ok((kind, entry.name.as_str(), size))
            })).map_err(corrupt)?;
        }
        // Reject other encodings of the same value (e.g., unknown tags, duplicate scalars, nonminimal varints).
        if wire.encoded_len() != data.len() || wire.encode_to_vec() != data { return Err(corrupt("noncanonical history manifest")); }
        Ok(Self(wire))
    }

    pub(crate) fn parent(&self) -> Option<HistoryHash> { self.0.parent.as_deref().map(hash_array) }
    pub(crate) fn parents(&self) -> impl Iterator<Item = HistoryHash> + '_ {
        self.parent().into_iter().chain(self.0.merge_parent.as_deref().map(hash_array))
    }
    pub(crate) fn into_tree(self) -> Result<Snapshot> {
        self.0.tree.ok_or_else(|| corrupt("expected a file workspace manifest"))
    }
    pub(crate) fn attempt_id(&self) -> &str { &self.0.attempt_id }
    pub(crate) fn adapter_version(&self) -> &str { &self.0.adapter_version }

    pub(crate) fn is_root_snapshot(&self, attempt: &str, adapter: &str, next_step: &str) -> bool {
        self.0.parent.is_none()
            && self.0.attempt_id == attempt
            && self.0.adapter_version == adapter
            && self.0.next_step == next_step
            && self.0.completed_actions.is_empty()
            && self.0.pending_decisions.is_empty()
    }

    pub(crate) fn entries(&self) -> impl ExactSizeIterator<Item = (EntryKind, &str, usize)> + '_ {
        self.0.entries.iter().map(|entry| (
            EntryKind::try_from(entry.kind).expect("validated history entry kind"),
            entry.name.as_str(),
            entry.size as usize,
        ))
    }

    pub(crate) fn chunk_sizes(&self) -> impl Iterator<Item = (HistoryHash, usize)> + '_ {
        self.0.entries.iter().flat_map(WireEntry::chunk_sizes)
            .chain(self.0.tree.iter().flat_map(Snapshot::contents).flat_map(super::tree::model::Content::chunk_sizes))
    }

    pub(crate) fn entry(&self, kind: EntryKind, name: &str, mut get: impl FnMut(HistoryHash) -> Result<Vec<u8>>) -> Result<Option<Vec<u8>>> {
        if self.0.tree.is_some() { return Err(invalid("file trees are not runnable history")); }
        self.0.entries.iter().find(|e| e.kind == kind as i32 && e.name == name)
            .map(|entry| entry.restore(&mut get)).transpose()
    }

    pub(crate) fn restore(&self, mut get: impl FnMut(HistoryHash) -> Result<Vec<u8>>) -> Result<Checkpoint> {
        if self.0.tree.is_some() { return Err(invalid("file trees are not runnable history")); }
        let wire = &self.0;
        let mut entries = Vec::with_capacity(wire.entries.len());
        for entry in &wire.entries {
            let data = entry.restore(&mut get)?;
            let kind = EntryKind::try_from(entry.kind).expect("validated history entry kind");
            entries.push(HistoryEntry { kind, name: entry.name.clone(), data });
        }
        Ok(Checkpoint {
            attempt_id: wire.attempt_id.clone(),
            adapter_version: wire.adapter_version.clone(),
            next_step: wire.next_step.clone(),
            completed_actions: wire.completed_actions.clone(),
            pending_decisions: wire.pending_decisions.clone(),
            entries,
        })
    }
}

impl WireEntry {
    fn chunk_sizes(&self) -> impl Iterator<Item = (HistoryHash, usize)> + '_ {
        self.chunks.iter().enumerate().map(|(i, hash)| (hash_array(hash), (self.size as usize - i * MAX_PART).min(MAX_PART)))
    }

    fn restore(&self, mut get: impl FnMut(HistoryHash) -> Result<Vec<u8>>) -> Result<Vec<u8>> {
        let mut load = |hash, size| {
            let data = get(hash)?;
            if data.len() != size || digest(Part::Chunk, &data) != hash { return Err(corrupt("history chunk size or hash does not match")); }
            Ok(data)
        };
        let size = self.size as usize;
        match self.chunks.as_slice() {
            [] => Ok(Vec::new()),
            [hash] => load(hash_array(hash), size),
            _ => {
                let mut data = Vec::with_capacity(size);
                for (hash, len) in self.chunk_sizes() { data.extend_from_slice(&load(hash, len)?); }
                Ok(data)
            }
        }
    }
}

fn hash_array(hash: &[u8]) -> HistoryHash { hash.try_into().expect("validated history hash length") }
fn invalid(msg: &'static str) -> Error { Error::new(Errc::InvalidArgument, msg) }
fn corrupt(msg: &'static str) -> Error { Error::new(Errc::Corrupt, msg) }

type Validation<T> = std::result::Result<T, &'static str>;

fn valid_id(id: &str) -> bool { id.len() <= MAX_ID && !id.trim().is_empty() && !id.chars().any(char::is_control) }

fn validate_run_id(run_id: &str) -> Validation<()> {
    if valid_id(run_id) { Ok(()) } else { Err("invalid history run ID") }
}

fn validate_metadata(attempt_id: &str, adapter_version: &str, next_step: &str, completed: &[String], pending: &[String]) -> Validation<()> {
    if ![attempt_id, adapter_version, next_step].into_iter().all(valid_id) { return Err("invalid history checkpoint metadata"); }
    for ids in [completed, pending] {
        if ids.len() > MAX_ITEMS { return Err("too many history checkpoint IDs"); }
        let mut seen = HashSet::with_capacity(ids.len());
        if ids.iter().any(|id| !valid_id(id) || !seen.insert(id.as_str())) { return Err("invalid or duplicate history checkpoint ID"); }
    }
    Ok(())
}

fn validate_entries<'a>(entries: impl ExactSizeIterator<Item = Validation<(EntryKind, &'a str, usize)>>) -> Validation<()> {
    if entries.len() > MAX_ITEMS { return Err("too many history entries"); }
    let mut seen = HashSet::with_capacity(entries.len());
    let mut total = 0;
    for entry in entries {
        let (kind, name, size) = entry?;
        if !valid_id(name) || (matches!(kind, EntryKind::Input | EntryKind::File | EntryKind::Result) && !portable_name(name)) {
            return Err("invalid history entry name");
        }
        if !seen.insert((kind, name)) { return Err("duplicate history entry name within kind"); }
        if size > MAX_ENTRY { return Err("history entry exceeds the size limit"); }
        total += size;
        if total > MAX_SNAPSHOT { return Err("history snapshot exceeds the size limit"); }
    }
    Ok(())
}

/// One portable filename, safe to append to a directory explicitly chosen by the user.
pub fn is_portable_filename(name: &str) -> bool { valid_id(name) && !name.contains('/') && portable_name(name) }

// Treat '/' as the only separator on all platforms. Reject Windows aliases and device names even on Unix.
fn portable_name(name: &str) -> bool {
    if name.bytes().any(|b| matches!(b, b'\\' | b':' | b'<' | b'>' | b'"' | b'|' | b'?' | b'*')) { return false; }
    name.split('/').all(|part| {
        if part.is_empty() || part.len() > 255 || part.starts_with(' ') || part.ends_with(' ') || part.ends_with('.') { return false; }
        let stem = part.split_once('.').map_or(part, |(stem, _)| stem).trim_end_matches(' ');
        if ["CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"].iter().any(|device| stem.eq_ignore_ascii_case(device)) { return false; }
        !stem.get(..3).is_some_and(|prefix| {
            (prefix.eq_ignore_ascii_case("COM") || prefix.eq_ignore_ascii_case("LPT"))
                && matches!(&stem[3..], "1" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9" | "¹" | "²" | "³")
        })
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn run() -> HistoryRun {
        // RFC 8032 test vector 1 public key.
        let key = [
            0xd7, 0x5a, 0x98, 0x01, 0x82, 0xb1, 0x0a, 0xb7, 0xd5, 0x4b, 0xfe, 0xd3, 0xc9, 0x64, 0x07, 0x3a,
            0x0e, 0xe1, 0x72, 0xf3, 0xda, 0xa6, 0x23, 0x25, 0xaf, 0x02, 0x1a, 0x68, 0xf7, 0x07, 0x51, 0x1a,
        ];
        HistoryRun { agent: NodeId::from_bytes(&key).unwrap(), run_id: "run-1".into() }
    }

    fn checkpoint(entries: Vec<HistoryEntry>) -> Checkpoint {
        Checkpoint {
            attempt_id: "attempt-1".into(), adapter_version: "v1".into(), next_step: "step-1".into(),
            completed_actions: Vec::new(), pending_decisions: Vec::new(), entries,
        }
    }

    fn entry(kind: EntryKind, name: &str, data: Vec<u8>) -> HistoryEntry { HistoryEntry { kind, name: name.into(), data } }
    fn build(run: &HistoryRun, snapshot: &Checkpoint) -> Result<Manifest> {
        Manifest::build(run, None, snapshot, |data| Ok(digest(Part::Chunk, data)))
    }

    #[test]
    fn maestro_history_v1_hashes_are_stable() {
        let bytes = build(&run(), &checkpoint(Vec::new())).unwrap().bytes();
        assert_eq!(digest(Part::Commit, &bytes), [
            0xfe, 0x9d, 0xbd, 0xfd, 0xa0, 0x61, 0xd3, 0x66, 0xc1, 0xa0, 0x23, 0x9d, 0x3d, 0x1d, 0xf7, 0x38,
            0x45, 0xb9, 0xc3, 0xbb, 0x5f, 0x98, 0x4b, 0x78, 0xde, 0x74, 0x69, 0x2d, 0x73, 0xcf, 0x97, 0xec,
        ]);
        assert_eq!(digest(Part::Chunk, b"abc"), [
            0xa9, 0xdf, 0x14, 0x33, 0x73, 0x56, 0x6c, 0xb4, 0x8e, 0x5e, 0x47, 0x0f, 0x01, 0xd0, 0x73, 0xbe,
            0x4d, 0x78, 0x74, 0xf8, 0x78, 0x27, 0x96, 0x69, 0x6f, 0x79, 0xab, 0x61, 0x17, 0x14, 0xe0, 0x8d,
        ]);
        assert_ne!(digest(Part::Commit, &bytes), digest(Part::Chunk, &bytes));
    }

    #[test]
    fn maestro_history_round_trip_preserves_order_parent_and_empty_entries() {
        let run = run();
        let mut snapshot = checkpoint(vec![
            entry(EntryKind::Message, "first", b"one".to_vec()),
            entry(EntryKind::Message, "second", b"two".to_vec()),
            entry(EntryKind::File, "inputs/report.txt", vec![7; MAX_PART + 3]),
            entry(EntryKind::Result, "output.txt", Vec::new()),
        ]);
        snapshot.completed_actions = vec!["said-first".into(), "said-second".into()];
        snapshot.pending_decisions = vec!["send-output".into()];
        let parent = [42; 32];
        let mut parts = std::collections::HashMap::new();
        let manifest = Manifest::build(&run, Some(parent), &snapshot, |data| {
            let hash = digest(Part::Chunk, data);
            parts.insert(hash, data.to_vec());
            Ok(hash)
        }).unwrap();
        let bytes = manifest.bytes();
        let parsed = Manifest::parse(&run, &bytes).unwrap();
        assert_eq!(parsed.parent(), Some(parent));
        assert_eq!(parsed.chunk_sizes().map(|(_, n)| n).collect::<Vec<_>>(), [3, 3, MAX_PART, 3]);
        assert_eq!(parsed.restore(|hash| Ok(parts.remove(&hash).unwrap())).unwrap(), snapshot);
        snapshot.entries.swap(0, 1);
        let reordered = Manifest::build(&run, Some(parent), &snapshot, |data| Ok(digest(Part::Chunk, data))).unwrap();
        assert_ne!(digest(Part::Commit, &bytes), digest(Part::Commit, &reordered.bytes()));
    }

    #[test]
    fn maestro_history_rejects_malformed_or_noncanonical_manifests() {
        let run = run();
        let bytes = build(&run, &checkpoint(vec![entry(EntryKind::File, "input", vec![0])])).unwrap().bytes();
        let wrong_run = HistoryRun { agent: run.agent, run_id: "run-2".into() };
        assert!(Manifest::parse(&wrong_run, &bytes).is_err());
        let mut noncanonical = bytes.clone();
        noncanonical.extend_from_slice(b"\x78\x01"); // well-formed but unknown field 15
        assert!(Manifest::parse(&run, &noncanonical).is_err());
        let assert_invalid = |change: fn(&mut WireManifest)| {
            let mut wire = WireManifest::decode(bytes.as_slice()).unwrap();
            change(&mut wire);
            assert_eq!(Manifest::parse(&run, &wire.encode_to_vec()).unwrap_err().code, Errc::Corrupt);
        };
        assert_invalid(|wire| wire.version += 1);
        assert_invalid(|wire| wire.agent.clear());
        assert_invalid(|wire| wire.attempt_id.clear());
        assert_invalid(|wire| wire.parent = Some(Vec::new()));
        assert_invalid(|wire| wire.entries[0].kind = 0);
        assert_invalid(|wire| wire.entries[0].chunks[0].pop().map(drop).unwrap());
        assert_invalid(|wire| wire.entries[0].size = 0);
        assert_invalid(|wire| wire.entries.push(wire.entries[0].clone()));
        assert_invalid(|wire| {
            let first = &mut wire.entries[0];
            first.size = MAX_ENTRY as u32;
            first.chunks.resize(MAX_ENTRY / MAX_PART, vec![0; 32]);
            wire.entries = (0..=MAX_SNAPSHOT / MAX_ENTRY).map(|i| WireEntry { name: format!("part-{i}"), ..wire.entries[0].clone() }).collect();
        });
    }

    #[test]
    fn maestro_history_rejects_unsafe_portable_paths() {
        let run = run();
        assert!(is_portable_filename("approved summary.txt"));
        for name in ["docs/result.txt", "../result", "C:\\result", "CON", "file:stream", "x\n", "file."] {
            assert!(!is_portable_filename(name), "not a single portable filename: {name:?}");
        }
        for kind in [EntryKind::Input, EntryKind::File, EntryKind::Result] {
            for name in ["", "/abs", "a//b", "a/./b", "a/../b", "a/", "a\\b", "C:relative", "C:/abs", "//host/share", "file:stream", "a\0b", "x/NuL.txt", "x/COM¹.txt", "x/PRN .txt", "y/file.", "z/file "] {
                assert_eq!(build(&run, &checkpoint(vec![entry(kind, name, Vec::new())])).unwrap_err().code, Errc::InvalidArgument, "{name:?}");
            }
        }
    }

    #[test]
    fn maestro_history_rejects_hash_valid_chunks_at_wrong_boundaries() {
        let run = run();
        let mut wire = build(&run, &checkpoint(vec![entry(EntryKind::File, "input", vec![0; MAX_PART + 1])])).unwrap().0;
        let first = vec![0; MAX_PART - 1];
        let last = vec![1; 2]; // Same total size, but not the canonical split.
        let first_hash = digest(Part::Chunk, &first);
        wire.entries[0].chunks = vec![first_hash.to_vec(), digest(Part::Chunk, &last).to_vec()];
        let manifest = Manifest::parse(&run, &wire.encode_to_vec()).unwrap();
        assert_eq!(manifest.restore(|hash| Ok(if hash == first_hash { first.clone() } else { last.clone() })).unwrap_err().code, Errc::Corrupt);
        assert_eq!(manifest.restore(|_| Ok(vec![2; MAX_PART])).unwrap_err().code, Errc::Corrupt);
    }
}
