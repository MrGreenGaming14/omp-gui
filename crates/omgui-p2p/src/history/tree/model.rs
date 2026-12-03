use std::collections::{BTreeMap, HashSet};
use std::iter;

use omgui_util::error::{Errc, Error, Result, fail};
use prost::Message;
use ring::digest::{Context, SHA256, digest as sha};

use super::{MAX_TREE_FILE_BYTES, TreeFile};
use crate::history::model::{HistoryHash, MAX_PART, Part, digest, is_portable_filename};

const MAX_PATH: usize = 1024;
const MAX_PATHS: usize = 1024;
const MAX_VERSIONS: usize = 16;
const MAX_TREE_BYTES: usize = 128 * 1024 * 1024;

#[derive(Clone, PartialEq, Message)]
pub(crate) struct Snapshot {
    #[prost(message, repeated, tag = "1")]
    files: Vec<File>,
}

#[derive(Clone, PartialEq, Message)]
struct File {
    #[prost(string, tag = "1")]
    path: String,
    #[prost(message, repeated, tag = "2")]
    versions: Vec<Version>,
}

#[derive(Clone, PartialEq, Message)]
struct Version {
    #[prost(message, optional, tag = "1")]
    content: Option<Content>,
}

#[derive(Clone, PartialEq, Message)]
pub(crate) struct Content {
    #[prost(bytes = "vec", tag = "1")]
    digest: Vec<u8>,
    #[prost(uint32, tag = "2")]
    size: u32,
    #[prost(bytes = "vec", repeated, tag = "3")]
    chunks: Vec<Vec<u8>>,
}

pub(super) fn valid_path(path: &str) -> bool {
    // Use a portable, case-foldable namespace with no normalization aliases.
    path.len() <= MAX_PATH && path.is_ascii() && path.split('/').all(is_portable_filename)
}

impl Version {
    fn key(&self) -> Option<&[u8]> { self.content.as_ref().map(|content| content.digest.as_slice()) }
}

impl Content {
    pub(crate) fn build(bytes: &[u8], mut put: impl FnMut(HistoryHash, &[u8]) -> Result<()>) -> Result<Self> {
        if bytes.len() > MAX_TREE_FILE_BYTES { return fail(Errc::InvalidArgument, "file exceeds the workspace file size limit"); }
        let mut chunks = Vec::with_capacity(bytes.len().div_ceil(MAX_PART));
        for part in bytes.chunks(MAX_PART) {
            let hash = digest(Part::Chunk, part);
            put(hash, part)?;
            chunks.push(hash.to_vec());
        }
        Ok(Self { digest: sha(&SHA256, bytes).as_ref().to_vec(), size: bytes.len() as u32, chunks })
    }

    pub(crate) fn id(&self) -> HistoryHash { self.digest.as_slice().try_into().expect("validated tree content digest") }

    pub(crate) fn chunk_sizes(&self) -> impl Iterator<Item = (HistoryHash, usize)> + '_ {
        self.chunks.iter().enumerate().map(|(i, h)| (h.as_slice().try_into().expect("validated tree chunk hash"), (self.size as usize - i * MAX_PART).min(MAX_PART)))
    }

    fn validate(&self) -> bool {
        let size = self.size as usize;
        self.digest.len() == 32 && size <= MAX_TREE_FILE_BYTES && self.chunks.len() == size.div_ceil(MAX_PART)
            && self.chunks.iter().all(|h| h.len() == 32)
    }

    fn load(&self, mut get: impl FnMut(HistoryHash) -> Result<Vec<u8>>, mut consume: impl FnMut(Vec<u8>)) -> Result<()> {
        let mut hash = Context::new(&SHA256);
        for (chunk, size) in self.chunk_sizes() {
            let bytes = get(chunk)?;
            if bytes.len() != size { return fail(Errc::Corrupt, "tree content chunk has an incorrect size"); }
            hash.update(&bytes);
            consume(bytes);
        }
        if hash.finish().as_ref() != self.digest.as_slice() { return fail(Errc::Corrupt, "tree content digest does not match"); }
        Ok(())
    }

    pub(crate) fn verify(&self, get: impl FnMut(HistoryHash) -> Result<Vec<u8>>) -> Result<()> { self.load(get, drop) }

    pub(crate) fn read(&self, get: impl FnMut(HistoryHash) -> Result<Vec<u8>>) -> Result<Vec<u8>> {
        let mut data = if self.chunks.len() > 1 { Vec::with_capacity(self.size as usize) } else { Vec::new() };
        self.load(get, |part| {
            if self.chunks.len() == 1 { data = part; } else { data.extend_from_slice(&part); }
        })?;
        Ok(data)
    }
}

impl Snapshot {
    pub(crate) fn validate(&self) -> std::result::Result<(), &'static str> {
        if self.files.len() > MAX_PATHS { return Err("too many workspace paths"); }
        let mut total = 0;
        let mut names = BTreeMap::new();
        let mut dirs = HashSet::new();
        let mut previous: Option<&str> = None;
        for f in &self.files {
            if !valid_path(&f.path) || previous.is_some_and(|p| p >= f.path.as_str()) { return Err("invalid, duplicate or unordered workspace paths"); }
            previous = Some(&f.path);
            for (i, _) in f.path.match_indices('/').chain(iter::once((f.path.len(), ""))) {
                let prefix = &f.path[..i];
                let folded = prefix.to_ascii_lowercase();
                if names.get(&folded).is_some_and(|found| *found != prefix) { return Err("workspace paths have a case collision"); }
                if i != f.path.len() { dirs.insert(prefix); }
                names.insert(folded, prefix);
            }
            if f.versions.is_empty() || f.versions.len() > MAX_VERSIONS
                || f.versions.windows(2).any(|pair| pair[0].key() >= pair[1].key())
                || (f.versions.len() == 1 && f.versions[0].content.is_none())
            {
                return Err("invalid or duplicate workspace file versions");
            }
            for content in f.versions.iter().filter_map(|v| v.content.as_ref()) {
                if !content.validate() { return Err("invalid workspace content descriptor"); }
                total += content.size as usize;
                if total > MAX_TREE_BYTES { return Err("workspace snapshot exceeds the size limit"); }
            }
        }
        if self.files.iter().any(|file| dirs.contains(file.path.as_str())) { return Err("workspace file path collides with a directory"); }
        Ok(())
    }

    pub(crate) fn is_empty(&self) -> bool { self.files.is_empty() }

    pub(crate) fn contents(&self) -> impl Iterator<Item = &Content> {
        self.files.iter().flat_map(|f| f.versions.iter().filter_map(|v| v.content.as_ref()))
    }

    pub(crate) fn view(self) -> Vec<TreeFile> {
        self.files.into_iter().map(|file| TreeFile {
            path: file.path,
            versions: file.versions.into_iter().map(|v| v.content.map(|content| content.id())).collect(),
        }).collect()
    }

    fn index(&self, path: &str) -> std::result::Result<usize, usize> { self.files.binary_search_by(|f| f.path.as_str().cmp(path)) }

    pub(crate) fn version(&self, path: &str, choice: HistoryHash) -> Result<&Content> {
        self.index(path).ok().and_then(|i| self.files[i].versions.iter().filter_map(|v| v.content.as_ref()).find(|content| content.id() == choice))
            .ok_or_else(|| Error::new(Errc::NotFound, "that file version is not in the displayed workspace revision"))
    }

    pub(crate) fn edit(&mut self, path: &str, content: Option<Content>) -> Result<bool> {
        match (self.index(path), content) {
            (Ok(i), _) if self.files[i].versions.len() > 1 => fail(Errc::Conflict, "resolve the existing workspace conflict before editing this file"),
            (Ok(i), Some(content)) => {
                let entry = &mut self.files[i].versions[0].content;
                if entry.as_ref() == Some(&content) { return Ok(false); }
                *entry = Some(content);
                Ok(true)
            }
            (Ok(i), None) => { self.files.remove(i); Ok(true) }
            (Err(i), Some(content)) => {
                self.files.insert(i, File { path: path.into(), versions: vec![Version { content: Some(content) }] });
                Ok(true)
            }
            (Err(_), None) => Ok(false),
        }
    }

    pub(crate) fn resolve(&mut self, path: &str, choice: Option<HistoryHash>) -> Result<()> {
        let i = self.index(path).map_err(|_| Error::new(Errc::NotFound, "no workspace conflict at that path"))?;
        let file = &mut self.files[i];
        if file.versions.len() < 2 { return fail(Errc::Conflict, "the workspace file has no conflict to resolve"); }
        let keep = file.versions.binary_search_by(|v| v.key().cmp(&choice.as_ref().map(|h| h.as_slice())))
            .map_err(|_| Error::new(Errc::Conflict, "the selected version is not a conflict candidate"))?;
        if choice.is_some() {
            file.versions.swap(0, keep);
            file.versions.truncate(1);
        } else {
            self.files.remove(i);
        }
        Ok(())
    }

    pub(crate) fn edit_content(&self, parent: &Self) -> std::result::Result<Option<&Content>, &'static str> {
        let mut edited = false;
        let mut content_path = None;
        let deletion = Version { content: None };
        visit_paths([&parent.files, &self.files], |path, [old, new]| {
            if old == new { return Ok(()); }
            if edited || new.is_some_and(|file| file.versions.len() != 1) { return Err("not a single file edit"); }
            let chosen = new.map_or(&deletion, |f| &f.versions[0]);
            if let Some(old) = old.filter(|f| f.versions.len() > 1) {
                if !old.versions.contains(chosen) { return Err("conflict candidate was replaced"); }
            } else if new.is_some() {
                content_path = Some(path);
            }
            edited = true;
            Ok(())
        })?;
        if !edited { return Err("empty workspace edit"); }
        Ok(content_path.and_then(|path| self.index(path).ok()).and_then(|i| self.files[i].versions[0].content.as_ref()))
    }

    pub(crate) fn merge(base: &Self, a: &Self, b: &Self) -> Result<Self> {
        let mut files = Vec::new();
        visit_paths([&base.files, &a.files, &b.files], |path, [base, a, b]| {
            if a == b || b == base {
                files.extend(a.cloned());
            } else if a == base {
                files.extend(b.cloned());
            } else {
                let deletion = Version { content: None };
                let mut variants = BTreeMap::new();
                for side in [a, b] {
                    let list = side.map_or(std::slice::from_ref(&deletion), |f| f.versions.as_slice());
                    for version in list {
                        if variants.insert(version.key(), version).is_some_and(|v| v != version) { return Err("inconsistent workspace version digest"); }
                    }
                }
                files.push(File { path: path.into(), versions: variants.into_values().cloned().collect() });
            }
            Ok(())
        }).map_err(|error| Error::new(Errc::Conflict, error))?;
        let snapshot = Self { files };
        snapshot.validate().map_err(|error| Error::new(Errc::Conflict, error))?;
        Ok(snapshot)
    }
}

fn visit_paths<'a, const N: usize>(mut lists: [&'a [File]; N], mut visit: impl FnMut(&'a str, [Option<&'a File>; N]) -> std::result::Result<(), &'static str>) -> std::result::Result<(), &'static str> {
    while let Some(path) = lists.iter().filter_map(|files| files.first().map(|file| file.path.as_str())).min() {
        let matches = lists.each_mut().map(|files| {
            let (file, rest) = (*files).split_first()?;
            if file.path != path { return None; }
            *files = rest;
            Some(file)
        });
        visit(path, matches)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn edit(mut tree: Snapshot, path: &str, bytes: Option<&[u8]>) -> Snapshot {
        assert!(tree.edit(path, bytes.map(|bytes| Content::build(bytes, |_, _| Ok(())).unwrap())).unwrap());
        tree
    }

    #[test]
    fn maestro_recovery_tree_three_way_union_keeps_conflicts_and_deletions() {
        let base = edit(edit(Snapshot::default(), "shared", Some(b"base")), "deleted", Some(b"base"));
        let a = edit(edit(edit(base.clone(), "a", Some(b"a")), "shared", Some(b"a")), "deleted", None);
        let b = edit(edit(edit(base.clone(), "b", Some(b"b")), "shared", Some(b"b")), "deleted", Some(b"edited"));
        let merged = Snapshot::merge(&base, &a, &b).unwrap();
        assert_eq!(merged, Snapshot::merge(&base, &b, &a).unwrap());
        let view = merged.clone().view();
        let version = |bytes: &[u8]| Some(sha(&SHA256, bytes).as_ref().try_into().unwrap());
        assert_eq!(view.iter().map(|f| f.path.as_str()).collect::<Vec<_>>(), ["a", "b", "deleted", "shared"]);
        assert_eq!(view[2].versions, [None, version(b"edited")]);
        let mut shared = [version(b"a"), version(b"b")];
        shared.sort_unstable();
        assert_eq!(view[3].versions, shared);
        let mut resolved = merged.clone();
        assert!(resolved.resolve("shared", None).is_err());
        assert!(resolved.edit("shared", None).is_err());
        resolved.resolve("deleted", None).unwrap();
        assert!(resolved.edit_content(&merged).unwrap().is_none());
        assert_eq!(Snapshot::merge(&merged, &resolved, &merged).unwrap(), resolved);
    }

    #[test]
    fn maestro_recovery_tree_rejects_cross_branch_path_aliases() {
        let root = Snapshot::default();
        let left = edit(root.clone(), "dir/file", Some(b"left"));
        assert!(Snapshot::merge(&root, &left, &edit(root.clone(), "Dir/another", Some(b"right"))).is_err());
        assert!(Snapshot::merge(&root, &left, &edit(root.clone(), "dir", Some(b"right"))).is_err());
        for invalid in ["../x", "dir//file", "NUL.txt", "./file", "dir\\file", "/file", "end/"] { assert!(!valid_path(invalid)); }
    }

    #[test]
    fn maestro_recovery_tree_rejects_invented_file_digest_with_valid_chunks() {
        let bytes = b"valid binary content\0";
        let mut content = Content::build(bytes, |_, _| Ok(())).unwrap();
        let expected_chunk = digest(Part::Chunk, bytes);
        content.digest[0] ^= 1;
        assert_eq!(content.verify(|chunk| {
            assert_eq!(chunk, expected_chunk);
            Ok(bytes.to_vec())
        }).unwrap_err().code, Errc::Corrupt);
    }
}
