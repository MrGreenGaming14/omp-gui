//! A candidate needs a transfer price, not a grant to read the submitted files.
use super::{Exchange, Outcome, Query};
use crate::history::HistoryStore;
use crate::history::model::{MAX_PART, Manifest, Part};
use crate::protocols::attachments::{MAX_FILES, MAX_FILE_BYTES};
use crate::{HistoryHash, HistoryRun, Node, protocol};
use omgui_util::error::{Errc, Error, Result, fail};
use prost::Message;
use std::collections::HashSet;

#[derive(Clone, PartialEq, Message)]
pub(super) struct Request {
    #[prost(string, tag = "1")]
    pub task: String,
    #[prost(bytes = "vec", tag = "2")]
    pub pin: Vec<u8>,
}

// Each submission owns one root. Repeated file contents only need one copy on the wire.
fn count(run: &HistoryRun, raw: &[u8], mut present: impl FnMut(HistoryHash, usize) -> Result<bool>) -> Result<u64> {
    let manifest = Manifest::parse(run, raw)?;
    if manifest.parent().is_some() { return fail(Errc::Corrupt, "a submitted input must be a root checkpoint"); }
    let mut seen = HashSet::new();
    let mut bytes = raw.len() as u64;
    for (chunk, size) in manifest.chunk_sizes() {
        if seen.insert(chunk) && present(chunk, size)? { bytes += size as u64; }
    }
    Ok(bytes)
}

pub(super) fn published_bytes(node: &Node, run: &HistoryRun, pin: HistoryHash) -> Result<u64> {
    let store = &node.0.history;
    if !store.complete(run, pin)? { return fail(Errc::NotFound, "no verified source for this submitted input"); }
    count(run, &store.offer(run, Part::Commit, pin)?, |_, _| Ok(true))
}

fn cached_bytes(store: &HistoryStore, run: &HistoryRun, pin: HistoryHash, is_authority: bool) -> Result<Option<u64>> {
    if let Some(head) = store.recorded_tip(run)? {
        if head != pin { return fail(Errc::Conflict, "different input already published for this submission"); }
        match store.complete(run, pin) {
            Ok(true) => return Ok(None),
            Ok(false) => {}
            Err(error) if error.code == Errc::Corrupt && !is_authority => {}
            Err(error) => return Err(error),
        }
    }
    // Without the immutable manifest there is no safe credit for cached chunks.
    let Some(raw) = store.repair_cache(run, Part::Commit, pin)? else { return Ok(Some(0)) };
    count(run, &raw, |chunk, size| match store.repair_cache(run, Part::Chunk, chunk)? {
        Some(data) if data.len() == size => Ok(true), None => Ok(false),
        Some(_) => fail(Errc::Corrupt, "cached input chunk has the wrong length"),
    }).map(Some)
}

pub(crate) async fn input_cost(node: &Node, run: &HistoryRun, pin: HistoryHash, task: &str) -> Result<u64> {
    let is_authority = node.key() == run.agent;
    let (local, scope) = (node.clone(), run.clone());
    let cached = tokio::task::spawn_blocking(move || cached_bytes(&local.0.history, &scope, pin, is_authority)).await??;
    let Some(cached) = cached else { return Ok(0) };
    if is_authority { return fail(Errc::NotFound, "the authority has no complete copy of its pinned input"); }
    let mut exchange = Exchange::open(node, run.agent, run).await?;
    let request = Request { task: task.into(), pin: pin.to_vec() };
    match exchange.call(run, Query::Price(request)).await? {
        Outcome::TransferBytes(total) if total > 0 && total <= (MAX_FILES * MAX_FILE_BYTES + MAX_PART) as u64 =>
            total.checked_sub(cached).ok_or_else(|| Error::new(Errc::Corrupt, "input quote is smaller than verified local data")),
        _ => Err(protocol("expected a bounded input transfer price")),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::history::model::digest;
    use crate::{Checkpoint, EntryKind, HistoryEntry};
    use omgui_trust::NodeIdentity;

    #[test]
    fn maestro_input_price_counts_only_missing_distinct_parts() {
        let run = HistoryRun { agent: NodeIdentity::from_secret_bytes(&[37; 32]).public_key().try_into().unwrap(), run_id: "input".into() };
        let input = |name: &str, data: &[u8]| HistoryEntry { kind: EntryKind::Input, name: name.into(), data: data.into() };
        let checkpoint = Checkpoint {
            attempt_id: "submission".into(), adapter_version: "input".into(), next_step: "submit".into(),
            completed_actions: vec![], pending_decisions: vec![],
            entries: vec![input("one", b"shared"), input("two", b"shared"), input("three", b"missing")],
        };
        let raw = Manifest::build(&run, None, &checkpoint, |part| Ok(digest(Part::Chunk, part))).unwrap().bytes();
        let full = count(&run, &raw, |_, _| Ok(true)).unwrap();
        let shared = digest(Part::Chunk, b"shared");
        let partial = count(&run, &raw, |chunk, _| Ok(chunk == shared)).unwrap();
        assert_eq!(full, raw.len() as u64 + 13);
        assert_eq!(full - partial, b"missing".len() as u64);
    }

    #[test]
    fn maestro_recovery_portable_pricing_excludes_corrupt_cached_bytes_without_replacing_them() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("history.sqlite");
        let identity = NodeIdentity::from_secret_bytes(&[38; 32]);
        let agent = NodeIdentity::from_secret_bytes(&[39; 32]).public_key().try_into().unwrap();
        let store = HistoryStore::open(&path, &identity).unwrap();
        let run = HistoryRun { agent, run_id: "input-v1-test".into() };
        let input = |name: &str, data: &[u8]| HistoryEntry { kind: EntryKind::Input, name: name.into(), data: data.into() };
        let checkpoint = Checkpoint {
            attempt_id: "submission".into(), adapter_version: "input".into(), next_step: "submit".into(),
            completed_actions: vec![], pending_decisions: vec![],
            entries: vec![input("good.txt", b"good"), input("broken.txt", b"broken")],
        };
        let pin = store.commit(&run, None, &checkpoint).unwrap();
        let raw = store.offer(&run, Part::Commit, pin).unwrap();
        let full = count(&run, &raw, |_, _| Ok(true)).unwrap();
        let broken = digest(Part::Chunk, b"broken");
        let db = rusqlite::Connection::open(path).unwrap();
        assert_eq!(db.execute("UPDATE history_parts SET publication = zeroblob(32) WHERE kind = 1 AND hash = ?1", [&broken[..]]).unwrap(), 1);
        assert_eq!(full - cached_bytes(&store, &run, pin, false).unwrap().unwrap(), b"broken".len() as u64);
        assert_eq!(cached_bytes(&store, &run, pin, true).unwrap_err().code, Errc::Corrupt, "the sole source cannot quote a nonexistent healthy transfer");
        assert_eq!(store.restore(&run, pin).unwrap_err().code, Errc::Corrupt, "placement pricing cannot repair or publish bytes");
    }
}
