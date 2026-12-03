//! Upload the immutable input of one authenticated submission, over the folder transport.
use crate::history::model::{Manifest, Part, digest};
use crate::node::CALL_TIMEOUT;
use crate::transport::{Connection, Stream};
use crate::wire::{self, Envelope, FolderReply, FolderRequest};
use crate::{Checkpoint, EntryKind, HistoryEntry, HistoryHash, HistoryRun, InputPin, Node, NodeId, protocol};
use omgui_trust::{Action, PublicKey, Request, VerifiedGrant};
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::time::now_ms;
use prost::{Message, Oneof};
use std::{collections::{BTreeMap, HashSet}, future::Future, sync::Arc, time::Duration};

pub(super) const OPEN: &str = "attachment/1";
const PREFIX: &str = "input-v1-";
const SUBMISSION_ID_BYTES: usize = 32;
pub(crate) const SCOPE_BYTES: usize = PREFIX.len() + 64 + 1 + SUBMISSION_ID_BYTES;
const ATTEMPT: &str = "submission";
const ADAPTER: &str = "maestro-attachment/1";
const NEXT: &str = "submitted";
const TRANSFER_TIMEOUT: Duration = Duration::from_secs(120);
pub(crate) const MAX_FILES: usize = 4;
pub(crate) const MAX_FILE_BYTES: usize = 16 * 1024 * 1024;

type Chunks = BTreeMap<HistoryHash, usize>;

pub(crate) fn is_input(run_id: &str) -> bool { run_id.starts_with(PREFIX) }

pub(crate) fn valid_submission_id(id: &str) -> bool {
    id.len() == SUBMISSION_ID_BYTES && id.bytes().all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
}

pub(crate) fn scope(agent: NodeId, client: NodeId, id: &str) -> Result<HistoryRun> {
    if !valid_submission_id(id) {
        return fail(Errc::InvalidArgument, "an attachment submission ID must be 32 lowercase hexadecimal characters");
    }
    // Both keys have fixed-width lowercase hex encodings; the agent key is already part of the history namespace.
    Ok(HistoryRun { agent, run_id: format!("{PREFIX}{}-{id}", PublicKey::from(client)) })
}

fn check_layout<'a>(entries: impl ExactSizeIterator<Item = (EntryKind, &'a str, usize)>) -> Result<()> {
    if !(1..=MAX_FILES).contains(&entries.len()) {
        return fail(Errc::InvalidArgument, "attach one to four files");
    }
    let mut folded = HashSet::with_capacity(entries.len());
    let mut last = None;
    for (kind, name, size) in entries {
        if kind != EntryKind::Input || !crate::is_portable_filename(name) || last.is_some_and(|last| last >= name) || !folded.insert(name.to_lowercase()) {
            return fail(Errc::InvalidArgument, "attachment names must be unique portable basenames");
        }
        if size > MAX_FILE_BYTES { return fail(Errc::InvalidArgument, "each attachment must be at most 16 MiB"); }
        last = Some(name);
    }
    Ok(())
}

fn parse(run: &HistoryRun, bytes: &[u8]) -> Result<Chunks> {
    let manifest = Manifest::parse(run, bytes)?;
    if !manifest.is_root_snapshot(ATTEMPT, ADAPTER, NEXT) {
        return fail(Errc::InvalidArgument, "an attachment snapshot must be a root input checkpoint");
    }
    check_layout(manifest.entries())?;
    let mut chunks = Chunks::new();
    for (hash, size) in manifest.chunk_sizes() {
        if chunks.insert(hash, size).is_some_and(|old| old != size) {
            return fail(Errc::Corrupt, "conflicting sizes for an attachment chunk");
        }
    }
    Ok(chunks)
}

pub(crate) fn snapshot(node: &Node, agent: NodeId, id: &str, mut files: Vec<HistoryEntry>) -> Result<HistoryHash> {
    let run = scope(agent, node.key(), id)?;
    files.sort_unstable_by(|a, b| a.name.cmp(&b.name));
    check_layout(files.iter().map(|e| (e.kind, e.name.as_str(), e.data.len())))?;
    let checkpoint = Checkpoint {
        attempt_id: ATTEMPT.into(), adapter_version: ADAPTER.into(), next_step: NEXT.into(),
        completed_actions: Vec::new(), pending_decisions: Vec::new(), entries: files,
    };
    let store = &node.0.history;
    match store.commit(&run, None, &checkpoint) {
        Err(error) if error.code == Errc::Conflict => {
            let manifest = Manifest::build(&run, None, &checkpoint, |data| Ok(digest(Part::Chunk, data)))?;
            let hash = digest(Part::Commit, &manifest.bytes());
            if store.tip(&run)? == Some(hash) && store.complete(&run, hash)? { return Ok(hash); }
            fail(Errc::Conflict, "the attachment snapshot has changed")
        }
        result => result,
    }
}

pub(crate) fn verified(node: &Node, client: NodeId, id: &str, hash: HistoryHash) -> Result<InputPin> {
    let agent = node.key();
    let run = scope(agent, client, id)?;
    let stored = node.0.history.offer(&run, Part::Commit, hash)?;
    parse(&run, &stored)?;
    if !node.0.history.complete(&run, hash)? { return fail(Errc::NotFound, "the attachment snapshot is incomplete"); }
    Ok(InputPin { run_id: run.run_id, commit: hash.to_vec(), source: agent.as_bytes().to_vec() })
}

#[derive(Clone, PartialEq, Message)]
struct Packet {
    #[prost(bytes = "vec", tag = "1")]
    to: Vec<u8>,
    #[prost(oneof = "Body", tags = "2, 3, 4, 5")]
    body: Option<Body>,
}

#[derive(Clone, PartialEq, Oneof)]
enum Body {
    #[prost(message, tag = "2")]
    Begin(Begin),
    #[prost(bytes, tag = "3")]
    Chunk(Vec<u8>),
    #[prost(bytes, tag = "4")]
    Need(Vec<u8>),
    #[prost(enumeration = "Status", tag = "5")]
    Finished(i32),
}

#[derive(Clone, PartialEq, Message)]
struct Begin {
    #[prost(string, tag = "1")]
    submission_id: String,
    #[prost(bytes = "vec", tag = "2")]
    commit: Vec<u8>,
    #[prost(bytes = "vec", tag = "3")]
    manifest: Vec<u8>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, prost::Enumeration)]
#[repr(i32)]
enum Status { Accepted = 0, Denied = 1, Conflict = 2, Invalid = 3, Corrupt = 4, Unavailable = 5, Timeout = 6 }

impl Status {
    fn from_result(result: Result<()>) -> Self {
        let Err(error) = result else { return Self::Accepted; };
        match error.code {
            Errc::PermissionDenied => Self::Denied,
            Errc::Conflict => Self::Conflict,
            Errc::Protocol | Errc::InvalidArgument => Self::Invalid,
            Errc::Corrupt => Self::Corrupt,
            Errc::Timeout => Self::Timeout,
            _ => { tracing::debug!(%error, "attachment upload failed"); Self::Unavailable }
        }
    }

    fn into_result(self) -> Result<()> {
        match self {
            Self::Accepted => Ok(()),
            Self::Denied => fail(Errc::PermissionDenied, "attachment upload requires personal agent submit access"),
            Self::Conflict => fail(Errc::Conflict, "the attachment snapshot has changed"),
            Self::Invalid => Err(protocol("the agent rejected the attachment upload")),
            Self::Corrupt => fail(Errc::Corrupt, "the agent could not verify the attachment snapshot"),
            Self::Unavailable => fail(Errc::Io, "the agent could not store the attachment snapshot"),
            Self::Timeout => fail(Errc::Timeout, "the attachment transfer timed out"),
        }
    }
}

async fn bounded<T>(duration: Duration, work: impl Future<Output = Result<T>>) -> Result<T> {
    tokio::time::timeout(duration, work).await.map_err(|_| Error::new(Errc::Timeout, "the attachment transfer timed out"))?
}

async fn send(stream: &mut Stream, to: NodeId, body: Body) -> Result<()> {
    bounded(CALL_TIMEOUT, wire::send(&mut stream.send, &Packet { to: to.as_bytes().to_vec(), body: Some(body) })).await
}

async fn receive(stream: &mut Stream, local: NodeId) -> Result<Body> {
    let packet: Packet = bounded(CALL_TIMEOUT, wire::recv(&mut stream.recv)).await?.ok_or_else(|| protocol("attachment stream ended early"))?;
    if packet.to.as_slice() != local.as_bytes() { return Err(protocol("incorrect attachment recipient")); }
    packet.body.ok_or_else(|| protocol("missing attachment message"))
}

fn hash(bytes: &[u8]) -> Result<HistoryHash> { bytes.try_into().map_err(|_| protocol("expected a 32-byte attachment digest")) }

#[derive(Clone)]
struct Receiver {
    node: Node,
    proven: Arc<[VerifiedGrant]>,
}

impl Receiver {
    fn authorize(&self) -> Result<()> {
        if !self.node.0.grants.access.allows_presented(&self.proven, &Request::personal_agent(Action::Submit), now_ms()) {
            return fail(Errc::PermissionDenied, "attachment upload requires personal agent submit access");
        }
        Ok(())
    }

    async fn transfer(&self, peer: NodeId, stream: &mut Stream) -> Result<()> {
        let local = self.node.key();
        let body = receive(stream, local).await?;
        self.authorize()?;
        let Body::Begin(Begin { submission_id, commit, manifest }) = body else { return Err(protocol("expected an attachment upload manifest")); };
        let run = Arc::new(scope(local, peer, &submission_id)?);
        let commit = hash(&commit)?;
        let chunks = parse(&run, &manifest)?;
        let (receiver, scope) = (self.clone(), Arc::clone(&run));
        if tokio::task::spawn_blocking(move || {
            receiver.authorize()?;
            receiver.node.0.history.reserve_root(&scope, commit, &manifest)
        }).await?? { return self.authorize(); }
        for (hash, size) in chunks {
            let (receiver, scope) = (self.clone(), Arc::clone(&run));
            let cached = tokio::task::spawn_blocking(move || {
                receiver.authorize()?;
                receiver.node.0.history.part(&scope, Part::Chunk, hash)
            }).await??;
            self.authorize()?;
            if let Some(bytes) = cached {
                if bytes.len() != size { return fail(Errc::Corrupt, "staged attachment chunk has the wrong size"); }
                continue;
            }
            send(stream, peer, Body::Need(hash.to_vec())).await?;
            let Body::Chunk(data) = receive(stream, local).await? else { return Err(protocol("expected the requested attachment chunk")); };
            if data.len() != size { return fail(Errc::Corrupt, "attachment chunk has the wrong size"); }
            let (receiver, scope) = (self.clone(), Arc::clone(&run));
            tokio::task::spawn_blocking(move || {
                receiver.authorize()?;
                receiver.node.0.history.stage(&scope, Part::Chunk, hash, &data)
            }).await??;
        }
        let receiver = self.clone();
        tokio::task::spawn_blocking(move || {
            receiver.authorize()?;
            receiver.node.0.history.publish_root(&run, commit, || receiver.authorize())
        }).await?
    }
}

pub(super) async fn serve(node: Node, conn: Connection, mut stream: Stream, opening: FolderRequest) -> Result<()> {
    if !opening.folder.is_empty() || !opening.path.is_empty() || opening.size != 0 || !opening.data.is_empty() {
        return Err(protocol("attachment opt-in cannot include a filesystem path or upload"));
    }
    let peer = conn.remote();
    let proven = bounded(CALL_TIMEOUT, node.0.grants.challenge(peer, &mut stream)).await?;
    bounded(CALL_TIMEOUT, wire::send(&mut stream.send, &FolderReply::ack(None))).await?;
    let receiver = Receiver { node, proven };
    let result = bounded(TRANSFER_TIMEOUT, receiver.transfer(peer, &mut stream)).await;
    let status = Status::from_result(result.and_then(|()| receiver.authorize()));
    send(&mut stream, peer, Body::Finished(status as i32)).await
}

struct Upload { conn: Connection, stream: Stream }

impl Drop for Upload {
    fn drop(&mut self) { self.conn.close(0, b"done"); }
}

impl Upload {
    async fn open(node: &Node, agent: NodeId) -> Result<Self> {
        bounded(CALL_TIMEOUT, async {
            let opening = FolderRequest { op: OPEN.into(), ..FolderRequest::default() };
            let (conn, stream) = super::open(node, agent, wire::FOLDER, &opening).await?;
            let mut upload = Self { conn, stream };
            if upload.conn.remote() != agent { return fail(Errc::Auth, "incorrect attachment recipient identity"); }
            let ack = wire::expect::<FolderReply>(&mut upload.stream.recv).await?;
            if !ack.ready || ack.done || !ack.entries.is_empty() || !ack.data.is_empty() {
                return Err(protocol("the peer did not opt in to attachment uploads"));
            }
            Ok(upload)
        }).await
    }
}

pub(crate) async fn upload(node: &Node, agent: NodeId, id: &str, commit: HistoryHash) -> Result<()> {
    let local = node.key();
    let run = Arc::new(scope(agent, local, id)?);
    let (n, r) = (node.clone(), Arc::clone(&run));
    let (manifest, mut chunks) = tokio::task::spawn_blocking(move || -> Result<_> {
        let bytes = n.0.history.offer(&r, Part::Commit, commit)?;
        let chunks = parse(&r, &bytes)?;
        Ok((bytes, chunks))
    }).await??;
    let mut upload = Upload::open(node, agent).await?;
    let stream = &mut upload.stream;
    bounded(TRANSFER_TIMEOUT, async {
        send(stream, agent, Body::Begin(Begin { submission_id: id.into(), commit: commit.to_vec(), manifest })).await?;
        loop {
            match receive(stream, local).await? {
                Body::Need(key) => {
                    let hash = hash(&key)?;
                    let size = chunks.remove(&hash).ok_or_else(|| protocol("agent requested an unrelated or repeated attachment chunk"))?;
                    let (n, r) = (node.clone(), Arc::clone(&run));
                    let data = tokio::task::spawn_blocking(move || n.0.history.offer(&r, Part::Chunk, hash)).await??;
                    if data.len() != size { return fail(Errc::Corrupt, "local attachment chunk has the wrong size"); }
                    send(stream, agent, Body::Chunk(data)).await?;
                }
                Body::Finished(status) => return Status::try_from(status).map_err(|_| protocol("unknown attachment upload status"))?.into_result(),
                _ => return Err(protocol("expected an attachment upload reply")),
            }
        }
    }).await
}

#[cfg(test)]
mod tests;
