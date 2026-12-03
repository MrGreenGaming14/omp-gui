use crate::node::{CALL_TIMEOUT, Node};
use crate::transport::{Connection, Stream};
use crate::wire::{self, Envelope, FolderReply, FolderRequest, WireEntry};
use crate::{NodeId, protocol};
use omgui_trust::{Action, PublicKey, Request};
use omgui_util::error::{Errc, Error, Result};
use omgui_util::time::now_ms;
use std::path::{Path, PathBuf};

const MAX_FILE: u64 = 16 * 1024 * 1024;
const CHUNK: usize = 512 * 1024;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FolderEntry {
    pub name: String,
    pub dir: bool,
    pub size: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SharedFolder {
    pub peer: NodeId,
    pub path: String,
    pub can_write: bool,
}

omgui_util::str_enum! { Op { List => "list", Read => "read", Write => "write" } }

fn too_big(verb: &str) -> String { format!("files over {} MiB can't be {verb} over the peer link", MAX_FILE >> 20) }

async fn blocking<T: Send + 'static>(work: impl FnOnce() -> Result<T, String> + Send + 'static) -> Result<T, String> {
    tokio::task::spawn_blocking(work).await.map_err(|e| e.to_string())?
}

fn reply(error: String) -> FolderReply { FolderReply::ack(Some(error)) }

pub(crate) async fn serve(node: Node, conn: Connection, mut stream: Stream) -> Result<()> {
    let request: FolderRequest = tokio::time::timeout(CALL_TIMEOUT, wire::recv(&mut stream.recv))
        .await.map_err(|_| Error::new(Errc::Timeout, "the folder request timed out"))??
        .ok_or_else(|| protocol("no request"))?;
    if request.op == super::history::OPEN { return super::history::serve(node, conn, stream, request).await; }
    if request.op == super::attachments::OPEN { return super::attachments::serve(node, conn, stream, request).await; }
    node.0.grants.challenge(conn.remote(), &mut stream).await?;
    let peer = PublicKey::from(conn.remote()).into();
    let op = Op::parse(&request.op);
    let checked = match op {
        None => Err("unknown folder request".to_owned()),
        Some(Op::Write) if request.size > MAX_FILE => Err(too_big("written")),
        Some(op) => {
            let (access, action) = (node.0.grants.access.clone(), if op == Op::Write { Action::Write } else { Action::Read });
            let covered = move |path: &str| access.allows(&peer, &Request::folder(action, path), now_ms());
            let (folder, path) = (request.folder.clone(), request.path.clone());
            blocking(move || resolve(&covered, op == Op::Write, &folder, &path)).await.map(|target| (op, target))
        }
    };
    let tx = &mut stream.send;
    let (op, target) = match checked {
        Ok(checked) => checked,
        Err(error) => return wire::send(tx, &reply(error)).await,
    };
    wire::send(tx, &FolderReply::ack(None)).await?;
    let done = |entries, data| FolderReply { entries, data, done: true, ..FolderReply::default() };
    match op {
        Op::List => wire::send(tx, &blocking(move || list(&target)).await.map_or_else(reply, |entries| done(entries, Vec::new()))).await,
        Op::Read => match blocking(move || read(&target)).await {
            Err(error) => wire::send(tx, &reply(error)).await,
            Ok(bytes) if bytes.is_empty() => wire::send(tx, &done(Vec::new(), Vec::new())).await,
            Ok(bytes) => {
                let mut chunks = bytes.chunks(CHUNK).peekable();
                while let Some(chunk) = chunks.next() {
                    wire::send(tx, &FolderReply { data: chunk.to_vec(), done: chunks.peek().is_none(), ..FolderReply::default() }).await?;
                }
                Ok(())
            }
        },
        Op::Write => {
            let size = request.size as usize;
            let mut bytes = Vec::with_capacity(size);
            while bytes.len() < size {
                let chunk: FolderRequest = wire::recv(&mut stream.recv).await?.unwrap_or_default();
                if chunk.data.is_empty() || bytes.len() + chunk.data.len() > size {
                    return wire::send(&mut stream.send, &reply("the file's bytes don't match its size".into())).await;
                }
                bytes.extend_from_slice(&chunk.data);
            }
            let written = blocking(move || omgui_util::fs::write_atomic(&target, &bytes, None).map_err(|e| e.to_string())).await;
            wire::send(&mut stream.send, &written.map_or_else(reply, |()| done(Vec::new(), Vec::new()))).await
        }
    }
}

fn resolve(covered: &dyn Fn(&str) -> bool, write: bool, folder: &str, path: &str) -> Result<PathBuf, String> {
    let verb = if write { "write to" } else { "read" };
    if !covered(folder) {
        return Err(format!("no grant lets this node {verb} {folder}"));
    }
    let root = omgui_util::fs::canonicalize(folder).map_err(|e| format!("{folder} can't be opened: {e}"))?;
    if !root.to_str().is_some_and(covered) {
        return Err(format!("{folder} leads outside the shared folder"));
    }
    if write {
        match std::fs::symlink_metadata(root.join(path)) {
            Ok(meta) if meta.file_type().is_symlink() => return Err(format!("{path} is a symlink")),
            Err(e) if e.kind() != std::io::ErrorKind::NotFound => return Err(format!("{path}: {e}")),
            _ => {}
        }
    }
    let target = omgui_util::fs::confine(&root, Path::new(path)).map_err(|e| match e.kind() {
        std::io::ErrorKind::PermissionDenied => format!("{path} is outside the shared folder"),
        _ => format!("{path}: {e}"),
    })?;
    match (write, std::fs::metadata(&target)) {
        (true, _) if target == root => Err("name a file to write".into()),
        (true, Ok(meta)) if meta.is_dir() => Err(format!("{path} is a folder")),
        (false, Err(e)) => Err(format!("{path}: {e}")),
        _ => Ok(target),
    }
}

fn list(dir: &Path) -> Result<Vec<WireEntry>, String> {
    let mut entries = Vec::new();
    for entry in std::fs::read_dir(dir).map_err(|e| e.to_string())?.flatten() {
        let Ok(name) = entry.file_name().into_string() else { continue };
        let meta = std::fs::metadata(entry.path()).or_else(|_| entry.metadata()).map_err(|e| e.to_string())?;
        entries.push(WireEntry { name, dir: meta.is_dir(), size: if meta.is_dir() { 0 } else { meta.len() } });
    }
    entries.sort_by(|a, b| b.dir.cmp(&a.dir).then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase())));
    Ok(entries)
}

fn read(path: &Path) -> Result<Vec<u8>, String> {
    let meta = std::fs::metadata(path).map_err(|e| e.to_string())?;
    match () {
        _ if !meta.is_file() => Err("not a file".into()),
        _ if meta.len() > MAX_FILE => Err(too_big("opened")),
        _ => std::fs::read(path).map_err(|e| e.to_string()),
    }
}

async fn request(node: &Node, peer: NodeId, op: Op, folder: &str, path: &str, upload: &[u8], mut on_reply: impl FnMut(FolderReply) -> Result<bool>) -> Result<()> {
    let opening = FolderRequest { op: op.as_str().into(), folder: folder.into(), path: path.into(), size: upload.len() as u64, data: Vec::new() };
    let (conn, mut stream) = super::open(node, peer, wire::FOLDER, &opening).await?;
    let result = async {
        if !wire::expect::<FolderReply>(&mut stream.recv).await?.ready {
            return Err(protocol("expected the owner's go-ahead"));
        }
        for chunk in upload.chunks(CHUNK) {
            wire::send(&mut stream.send, &FolderRequest { data: chunk.to_vec(), ..FolderRequest::default() }).await?;
        }
        while !on_reply(wire::expect::<FolderReply>(&mut stream.recv).await?)? {}
        Ok(())
    }
    .await;
    conn.close(0, b"done");
    result
}

pub(crate) async fn list_remote(node: &Node, peer: NodeId, folder: &str, path: &str) -> Result<Vec<FolderEntry>> {
    let mut out = Vec::new();
    request(node, peer, Op::List, folder, path, &[], |reply| {
        out.extend(reply.entries.into_iter().map(|e| FolderEntry { name: e.name, dir: e.dir, size: e.size }));
        Ok(true)
    })
    .await?;
    Ok(out)
}

pub(crate) async fn read_remote(node: &Node, peer: NodeId, folder: &str, path: &str) -> Result<Vec<u8>> {
    let mut bytes = Vec::new();
    request(node, peer, Op::Read, folder, path, &[], |reply| {
        bytes.extend_from_slice(&reply.data);
        if bytes.len() as u64 > MAX_FILE {
            return Err(protocol("the file is larger than the owner said"));
        }
        Ok(reply.done)
    })
    .await?;
    Ok(bytes)
}

pub(crate) async fn write_remote(node: &Node, peer: NodeId, folder: &str, path: &str, bytes: &[u8]) -> Result<()> {
    if bytes.len() as u64 > MAX_FILE {
        return Err(Error::new(Errc::InvalidArgument, too_big("written")));
    }
    request(node, peer, Op::Write, folder, path, bytes, |_| Ok(true)).await
}
