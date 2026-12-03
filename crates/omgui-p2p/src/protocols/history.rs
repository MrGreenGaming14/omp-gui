mod price;
pub(crate) mod repair;
pub(crate) mod writer;

pub(crate) use price::input_cost;

use crate::history::model::{MAX_PART, Manifest, Part, digest};
use crate::history::{HistoryHash, HistoryRun, HistorySync, RepairParts};
use crate::node::{CALL_TIMEOUT, Node};
use crate::transport::{Connection, Stream};
use crate::wire::{self, Envelope, FolderReply, FolderRequest};
use crate::{NodeId, protocol};
use omgui_trust::{Action, PublicKey, Request, VerifiedGrant};
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::time::now_ms;
use prost::{Message, Oneof};
use std::{collections::{HashMap, HashSet}, sync::Arc, time::Duration};

pub(super) const OPEN: &str = "history";
const EXCHANGE_TIMEOUT: Duration = Duration::from_secs(120);
const MAX_REQUESTS: u32 = 16_385;
const MAX_COMMITS: usize = 1024;
const MAX_REFS: usize = 65_536;
const MAX_BYTES: usize = 512 * 1024 * 1024;

#[derive(Clone, PartialEq, Message)]
struct Packet {
    #[prost(bytes = "vec", tag = "1")]
    to: Vec<u8>,
    #[prost(uint32, tag = "2")]
    seq: u32,
    #[prost(oneof = "Direction", tags = "3, 4")]
    body: Option<Direction>,
}

#[derive(Clone, PartialEq, Oneof)]
enum Direction {
    #[prost(message, tag = "3")]
    Request(Command),
    #[prost(message, tag = "4")]
    Reply(Answer),
}

#[derive(Clone, PartialEq, Message)]
struct Command {
    #[prost(bytes = "vec", tag = "1")]
    agent: Vec<u8>,
    #[prost(string, tag = "2")]
    run_id: String,
    #[prost(oneof = "Query", tags = "3, 4, 5, 6, 7, 8")]
    query: Option<Query>,
}

#[derive(Clone, PartialEq, Oneof)]
enum Query {
    #[prost(message, tag = "3")]
    Tip(()),
    #[prost(bytes, tag = "4")]
    Complete(Vec<u8>),
    #[prost(bytes, tag = "5")]
    Commit(Vec<u8>),
    #[prost(bytes, tag = "6")]
    Chunk(Vec<u8>),
    #[prost(message, tag = "7")]
    Price(price::Request),
    #[prost(bytes, tag = "8")]
    Writer(Vec<u8>),
}

#[derive(Clone, PartialEq, Message)]
struct Answer {
    #[prost(oneof = "Outcome", tags = "1, 2, 3, 4, 5, 6, 7, 8, 9")]
    outcome: Option<Outcome>,
}

#[derive(Clone, PartialEq, Oneof)]
enum Outcome {
    #[prost(bytes, tag = "1")]
    Data(Vec<u8>),
    #[prost(message, tag = "2")]
    Verified(()),
    #[prost(message, tag = "3")]
    Absent(()),
    #[prost(message, tag = "4")]
    Denied(()),
    #[prost(message, tag = "5")]
    Invalid(()),
    #[prost(message, tag = "6")]
    Corrupt(()),
    #[prost(message, tag = "7")]
    Unavailable(()),
    #[prost(uint64, tag = "8")]
    TransferBytes(u64),
    #[prost(message, tag = "9")]
    Writer(wire::PresentedGrant),
}

impl Packet {
    fn new(to: NodeId, seq: u32, body: Direction) -> Self { Self { to: to.as_bytes().to_vec(), seq, body: Some(body) } }

    fn addressed(self, to: NodeId, seq: u32) -> Result<Direction> {
        if self.to.as_slice() != to.as_bytes() || self.seq != seq { return Err(protocol("incorrect history message recipient or sequence")); }
        self.body.ok_or_else(|| protocol("missing history message body"))
    }
}

impl Outcome {
    fn from_result(result: Result<Self>) -> Self {
        match result {
            Ok(outcome) => outcome,
            Err(error) => match error.code {
                Errc::PermissionDenied => Self::Denied(()),
                Errc::InvalidArgument | Errc::Protocol => Self::Invalid(()),
                Errc::Corrupt => Self::Corrupt(()),
                _ => { tracing::warn!(%error, "could not serve history query"); Self::Unavailable(()) }
            },
        }
    }

    fn into_result(self) -> Result<Self> {
        match self {
            Self::Denied(()) => fail(Errc::PermissionDenied, "history read is not authorized for this run"),
            Self::Invalid(()) => Err(protocol("the peer rejected the history query")),
            Self::Corrupt(()) => fail(Errc::Corrupt, "the peer could not verify its stored history"),
            Self::Unavailable(()) => fail(Errc::Io, "the peer could not read its history store"),
            outcome => Ok(outcome),
        }
    }
}

async fn bounded<T>(duration: Duration, work: impl Future<Output = Result<T>>) -> Result<T> {
    tokio::time::timeout(duration, work).await.map_err(|_| Error::new(Errc::Timeout, "the history exchange timed out"))?
}

async fn step<T>(work: impl Future<Output = Result<T>>) -> Result<T> { bounded(CALL_TIMEOUT, work).await }

fn hash(bytes: &[u8]) -> Result<HistoryHash> { bytes.try_into().map_err(|_| protocol("expected a 32-byte history hash")) }
fn work_limit() -> Error { protocol("history exchange exceeds the work limit") }

fn count_bytes(total: &mut usize, len: usize) -> Result<()> {
    *total += len;
    if *total > MAX_BYTES { return Err(work_limit()); }
    Ok(())
}

fn dispatch(node: &Node, peer: NodeId, proven: &[VerifiedGrant], packet: Packet, seq: u32) -> Result<Outcome> {
    let Direction::Request(Command { agent, run_id, query: Some(query) }) = packet.addressed(node.key(), seq)? else {
        return Err(protocol("expected a history query"));
    };
    let agent = NodeId::try_from(PublicKey(hash(&agent)?)).map_err(|_| protocol("invalid history authority key"))?;
    let run = HistoryRun { agent, run_id };
    run.validate()?;
    if crate::source::is_source(&run.run_id) { return fail(Errc::PermissionDenied, "source-only files cannot be served"); }
    let workspace = run.run_id.starts_with(omgui_trust::FILE_TREE_PREFIX);
    let input = run.agent == node.key() && super::attachments::is_input(&run.run_id);
    let runner = || node.0.grants.access.allows_presented(proven, &Request::personal_agent(Action::Run), now_ms());
    let denied = || Error::new(Errc::PermissionDenied, "history read is not authorized for this run");
    if let Query::Price(request) = query {
        if seq != 1 || !input || !runner() { return Err(denied()); }
        let pin = hash(&request.pin)?;
        let planned = || node.0.agent.may_quote_input(&request.task, &run, pin);
        if !planned()? { return Err(denied()); }
        let price = price::published_bytes(node, &run, pin)?;
        return if runner() && planned()? { Ok(Outcome::TransferBytes(price)) } else { Err(denied()) };
    }
    let agent = PublicKey::from(run.agent).to_string();
    let read = Request::run_history(Action::Read, &agent, &run.run_id);
    let allows = || -> Result<bool> {
        if workspace { writer::local_read(node, &run)?; }
        Ok(node.0.grants.access.allows_presented(proven, &read, now_ms())
            || (input && runner() && node.0.agent.may_read_input(peer, &run)?))
    };
    if !allows()? { return Err(denied()); }

    let store = &node.0.history;
    let offer = |kind, pin: Vec<u8>| match store.offer(&run, kind, hash(&pin)?) {
        Ok(data) if allows()? => Ok(Outcome::Data(data)),
        Ok(_) => Err(denied()),
        Err(error) if error.code == Errc::NotFound => Ok(Outcome::Absent(())),
        Err(error) => Err(error),
    };
    match (seq, query) {
        (1, Query::Tip(())) => Ok(store.tip(&run)?.map_or(Outcome::Absent(()), |tip| Outcome::Data(tip.to_vec()))),
        (1, Query::Complete(pin)) => {
            let complete = store.complete(&run, hash(&pin)?);
            // Closure verification can outlast the grant checked before the disk work.
            if !allows()? { return Err(denied()); }
            Ok(if complete? { Outcome::Verified(()) } else { Outcome::Absent(()) })
        }
        (1, Query::Writer(nonce)) if workspace => {
            let proof = writer::present(node, peer, &run, &nonce)?;
            if !allows()? { return Err(denied()); }
            Ok(Outcome::Writer(proof))
        }
        (2.., Query::Commit(pin)) => offer(Part::Commit, pin),
        (2.., Query::Chunk(pin)) => offer(Part::Chunk, pin),
        _ => Err(protocol("expected one history tip or status query before part requests")),
    }
}

pub(super) async fn serve(node: Node, conn: Connection, mut stream: Stream, opening: FolderRequest) -> Result<()> {
    let peer = conn.remote();
    let proven = step(node.0.grants.challenge(peer, &mut stream)).await?;
    if !opening.folder.is_empty() || !opening.path.is_empty() || opening.size != 0 || !opening.data.is_empty() {
        return Err(protocol("history opt-in cannot include a filesystem path or upload"));
    }
    step(wire::send(&mut stream.send, &FolderReply::ack(None))).await?;
    bounded(EXCHANGE_TIMEOUT, async {
        let mut bytes = 0;
        for seq in 1..=MAX_REQUESTS {
            let Some(packet) = step(wire::recv(&mut stream.recv)).await? else { return Ok(()); };
            let (node, proven) = (node.clone(), proven.clone());
            let result = step(async {
                tokio::task::spawn_blocking(move || dispatch(&node, peer, &proven, packet, seq)).await?
            }).await.and_then(|outcome| {
                if let Outcome::Data(data) = &outcome && seq > 1 { count_bytes(&mut bytes, data.len())?; }
                Ok(outcome)
            });
            let rejected = result.is_err();
            let answer = Answer { outcome: Some(Outcome::from_result(result)) };
            step(wire::send(&mut stream.send, &Packet::new(peer, seq, Direction::Reply(answer)))).await?;
            if rejected { return Ok(()); }
        }
        Ok(())
    }).await
}

struct Exchange {
    conn: Connection,
    stream: Stream,
    local: NodeId,
    seq: u32,
}

impl Drop for Exchange {
    fn drop(&mut self) { self.conn.close(0, b"done"); }
}

impl Exchange {
    async fn open(node: &Node, peer: NodeId, run: &HistoryRun) -> Result<Self> {
        run.validate()?;
        if crate::source::is_source(&run.run_id) {
            return fail(Errc::PermissionDenied, "source-only references are not portable history");
        }
        step(async {
            let opening = FolderRequest { op: OPEN.into(), ..FolderRequest::default() };
            let (conn, stream) = super::open(node, peer, wire::FOLDER, &opening).await?;
            let mut exchange = Self { conn, stream, local: node.key(), seq: 0 };
            if exchange.conn.remote() != peer { return fail(Errc::Auth, "incorrect history source identity"); }
            let ack = wire::expect::<FolderReply>(&mut exchange.stream.recv).await?;
            if !ack.ready || ack.done || !ack.entries.is_empty() || !ack.data.is_empty() {
                return Err(protocol("the peer did not opt in to history exchange"));
            }
            Ok(exchange)
        }).await
    }

    async fn call(&mut self, run: &HistoryRun, query: Query) -> Result<Outcome> {
        self.seq += 1;
        if self.seq > MAX_REQUESTS { return Err(work_limit()); }
        let body = Direction::Request(Command { agent: run.agent.as_bytes().to_vec(), run_id: run.run_id.clone(), query: Some(query) });
        step(async {
            wire::send(&mut self.stream.send, &Packet::new(self.conn.remote(), self.seq, body)).await?;
            let packet: Packet = wire::recv(&mut self.stream.recv).await?.ok_or_else(|| protocol("history reply stream ended early"))?;
            let Direction::Reply(Answer { outcome: Some(outcome) }) = packet.addressed(self.local, self.seq)? else {
                return Err(protocol("expected a history reply"));
            };
            outcome.into_result()
        }).await
    }

    async fn complete(&mut self, run: &HistoryRun, pin: HistoryHash) -> Result<bool> {
        match self.call(run, Query::Complete(pin.to_vec())).await? {
            Outcome::Verified(()) => Ok(true),
            Outcome::Absent(()) => Ok(false),
            _ => Err(protocol("expected a history verification reply")),
        }
    }

    async fn download_part(&mut self, run: &HistoryRun, kind: Part, pin: HistoryHash) -> Result<Vec<u8>> {
        let query = match kind { Part::Commit => Query::Commit(pin.to_vec()), Part::Chunk => Query::Chunk(pin.to_vec()) };
        match self.call(run, query).await? {
            Outcome::Data(data) if !data.is_empty() && data.len() <= MAX_PART => Ok(data),
            Outcome::Absent(()) => fail(Errc::NotFound, "the source does not offer a required history part"),
            _ => Err(protocol("expected a bounded history part")),
        }
    }
}

pub(crate) async fn complete(node: &Node, peer: NodeId, run: &HistoryRun, pin: HistoryHash) -> Result<bool> {
    let mut exchange = Exchange::open(node, peer, run).await?;
    exchange.complete(run, pin).await
}

pub(crate) async fn replicate(node: &Node, peer: NodeId, run: &HistoryRun, pin: Option<HistoryHash>) -> Result<HistorySync> {
    repair::replicate(node, peer, run, pin).await
}

/// Parcel the unseen branch into bounded local encrypted scratch without changing published history.
pub(crate) async fn fetch_tree_tip(node: &Node, peer: NodeId, run: &HistoryRun) -> Result<(HistoryHash, RepairParts)> {
    let run = Arc::new(run.clone());
    bounded(EXCHANGE_TIMEOUT, async {
        let mut exchange = Exchange::open(node, peer, &run).await?;
        let commit = match exchange.call(&run, Query::Tip(())).await? {
            Outcome::Data(bytes) => hash(&bytes)?,
            Outcome::Absent(()) => return fail(Errc::NotFound, "the source has no file workspace tip"),
            _ => return Err(protocol("expected a history tip reply")),
        };
        let (mut commits, mut chunks) = (HashSet::new(), HashMap::new());
        let mut parts = RepairParts::default();
        let (mut bytes, mut refs) = (0, 0);
        let mut pending = vec![commit];
        while let Some(pin) = pending.pop() {
            if !commits.insert(pin) { continue; }
            if commits.len() > MAX_COMMITS { return Err(work_limit()); }
            let (local, scope) = (node.clone(), Arc::clone(&run));
            if tokio::task::spawn_blocking(move || local.0.history.has_tree_revision(&scope, pin)).await?? { continue; }
            let (data, _) = exchange.repair_part(node, &run, Part::Commit, pin, &mut parts, &mut bytes).await?;
            let manifest = Manifest::parse(&run, &data)?;
            pending.extend(manifest.parents());
            for (chunk, size) in manifest.chunk_sizes() {
                refs += 1;
                if refs > MAX_REFS { return Err(work_limit()); }
                if let Some(previous) = chunks.insert(chunk, size) {
                    if previous != size { return fail(Errc::Corrupt, "inconsistent workspace chunk sizes"); }
                } else {
                    let (data, _) = exchange.repair_part(node, &run, Part::Chunk, chunk, &mut parts, &mut bytes).await?;
                    if data.len() != size { return fail(Errc::Corrupt, "workspace chunk has an incorrect size"); }
                }
            }
        }
        Ok((commit, parts))
    }).await
}

/// A read-only placement probe. Fetch manifests, never chunks, and neither stage nor publish a copy.
/// Shared ancestors and chunks are priced only once per run, including across multiple input pins.
#[derive(Default)]
pub(crate) struct InputCost {
    manifests: HashMap<HistoryHash, (Option<HistoryHash>, String, String)>,
    chunks: HashMap<HistoryHash, usize>,
    refs: usize,
    bytes: usize,
}

impl InputCost {
    pub(crate) async fn missing(&mut self, node: &Node, source: NodeId, run: &HistoryRun, pin: HistoryHash, resume: Option<(&str, &str)>) -> Result<u64> {
        let (n, r, resuming) = (node.clone(), run.clone(), resume.is_some());
        let (local, head) = tokio::task::spawn_blocking(move || -> Result<_> {
            let store = &n.0.history;
            let local = match store.complete(&r, pin) {
                Err(error) if error.code == Errc::Corrupt && source != n.key() => false,
                result => result?,
            };
            Ok((local, if !local || resuming { store.recorded_tip(&r)? } else { None }))
        }).await??;
        if local {
            if let Some((attempt, adapter)) = resume {
                let m = Manifest::parse(run, &node.0.history.offer(run, Part::Commit, pin)?)?;
                if head != Some(pin) || m.attempt_id() != attempt || m.adapter_version() != adapter {
                    return fail(Errc::Conflict, "local history is not at the stopped checkpoint for this adapter");
                }
            }
            return Ok(0);
        }
        if source == node.key() { return fail(Errc::NotFound, "no local copy of the pinned input"); }
        let mut exchange = Exchange::open(node, source, run).await?;
        if !exchange.complete(run, pin).await? { return fail(Errc::NotFound, "no complete source for the pinned input"); }
        let mut missing = 0u64;
        let mut current = Some(pin);
        while let Some(id) = current {
            if self.manifests.contains_key(&id) { break; }
            if self.manifests.len() >= MAX_COMMITS { return Err(work_limit()); }
            let (n, r) = (node.clone(), run.clone());
            let cached = tokio::task::spawn_blocking(move || n.0.history.repair_cache(&r, Part::Commit, id)).await??;
            let raw = match cached {
                Some(raw) => raw,
                None => {
                    let raw = exchange.download_part(run, Part::Commit, id).await?;
                    if digest(Part::Commit, &raw) != id { return fail(Errc::Corrupt, "pinned input manifest has the wrong digest"); }
                    missing += raw.len() as u64;
                    raw
                }
            };
            count_bytes(&mut self.bytes, raw.len())?;
            let m = Manifest::parse(run, &raw)?;
            current = m.parent();
            self.manifests.insert(id, (current, m.attempt_id().to_owned(), m.adapter_version().to_owned()));
            let mut check = Vec::new();
            for (chunk, size) in m.chunk_sizes() {
                self.refs += 1;
                if self.refs > MAX_REFS { return Err(work_limit()); }
                match self.chunks.insert(chunk, size) {
                    Some(old) if old != size => return fail(Errc::Corrupt, "inconsistent pinned input chunk sizes"),
                    Some(_) => {}
                    None => { count_bytes(&mut self.bytes, size)?; check.push((chunk, size)); }
                }
            }
            if self.manifests.len() + self.chunks.len() >= MAX_REQUESTS as usize { return Err(work_limit()); }
            if !check.is_empty() {
                let (n, r) = (node.clone(), run.clone());
                missing += tokio::task::spawn_blocking(move || -> Result<u64> {
                    let mut bytes = 0;
                    for (chunk, len) in check {
                        match n.0.history.repair_cache(&r, Part::Chunk, chunk)? {
                            None => bytes += len as u64, Some(data) if data.len() == len => {}
                            Some(_) => return fail(Errc::Corrupt, "cached input chunk has the wrong length"),
                        }
                    }
                    Ok(bytes)
                }).await??;
            }
        }
        let (_, attempt, adapter) = &self.manifests[&pin];
        if resume.is_some_and(|(a, v)| a != attempt || v != adapter) { return fail(Errc::Conflict, "checkpoint attempt or adapter changed"); }
        // A handoff needs the exact head. An ordinary input may also be a repaired ancestor.
        let mut cursor = Some(pin);
        for _ in 0..=self.manifests.len() {
            if cursor == head { return Ok(missing); }
            let Some((parent, _, _)) = cursor.and_then(|id| self.manifests.get(&id)) else { break; };
            cursor = *parent;
        }
        if resume.is_none() {
            let (n, r) = (node.clone(), run.clone());
            if tokio::task::spawn_blocking(move || n.0.history.is_recorded_ancestor(&r, pin)).await?? { return Ok(missing); }
        }
        fail(Errc::Conflict, "pinned history cannot fast-forward the runner's local copy")
    }
}
