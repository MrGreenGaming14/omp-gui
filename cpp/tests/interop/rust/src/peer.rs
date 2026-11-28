//! `peer [--dir D] [--seed HEX] [--name N] [--bind ADDR] [--mdns]`: a Rust
//! `Node` driven by one command per stdin line. Every reply is one stdout line,
//! `OK <json>` or `ERR <message>`.

use crate::files::{hex_decode, hex_encode, seed};
use loa_bus::{Bus, JournalOptions, Persist, PersistError, SessionId, SessionWriter, Store, WriterConfig};
use loa_core::{Dom, Draft, ElementKind, NodeId as DomNodeId, Patch, PatchSink, Value, attr, now_ms, xml};
use loa_p2p::{BusSessions, DriveOutcome, Endpoint, GrantDirection, KeySource, Node, NodeConfig, NodeEvent, RemoteView, TransportKind};
use loa_trust::{Action, GrantId, NodeIdentity, Resource, Scope};
use serde_json::{Value as Json, json};
use std::collections::HashMap;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};

struct Discard;

impl Persist for Discard {
    fn append(&mut self, _: &Patch) -> Result<(), PersistError> { Ok(()) }
}

struct Peer {
    node: Node,
    bus: Arc<Bus>,
    /// Live sessions this node owns: writer and the assistant message.
    owned: HashMap<String, (Arc<SessionWriter>, DomNodeId)>,
    views: HashMap<String, RemoteView>,
    prompts: Arc<Mutex<Vec<Json>>>,
    share: PathBuf,
    _dirs: Vec<tempfile::TempDir>,
}

fn transport(kind: Option<TransportKind>) -> Json {
    match kind {
        Some(TransportKind::Quic) => json!("quic"),
        Some(TransportKind::Tcp) => json!("tcp"),
        Some(TransportKind::Relay) => json!("relay"),
        None => Json::Null,
    }
}

fn direction(d: GrantDirection) -> &'static str {
    match d {
        GrantDirection::Given => "given",
        GrantDirection::Received => "received",
    }
}

fn resource(kind: &str, arg: &str) -> Resource {
    match kind {
        "session" => Resource::Session { id: arg.to_owned() },
        "folder" => Resource::Folder { path: arg.to_owned() },
        other => panic!("unknown resource kind {other}"),
    }
}

fn text_of(dom: &Dom, role: &str) -> Option<String> {
    dom.iter().find(|n| n.kind == ElementKind::Message && n.str_attr(attr::ROLE) == Some(role)).map(|n| n.text.clone())
}

impl Peer {
    async fn handle(&mut self, line: &str) -> Result<Json, String> {
        let words: Vec<&str> = line.split(' ').collect();
        let w = |i: usize| words.get(i).copied().ok_or_else(|| format!("missing argument {i}"));
        // The text after the first `n` words, for arguments with spaces.
        let rest = |n: usize| line.splitn(n + 1, ' ').nth(n).unwrap_or("").to_owned();
        let e = |e: loa_p2p::NodeError| e.to_string();
        match words[0] {
            "info" => {
                let status = self.node.status();
                let Endpoint::Listening { udp, tcp } = status.endpoint else { return Err(format!("not listening: {:?}", status.endpoint)) };
                Ok(json!({"key": self.node.key().to_string(), "udp": udp.iter().map(ToString::to_string).collect::<Vec<_>>(), "tcp": tcp.to_string(),
                          "mdns": format!("{:?}", status.mdns), "share": self.share}))
            }
            "add-peer" => self.node.add_peer(w(1)?, words.get(2).copied()).await.map(|()| Json::Null).map_err(e),
            "remove-peer" => self.node.remove_peer(w(1)?).map(|()| Json::Null).map_err(e),
            "refresh" => {
                self.node.refresh_presence().await;
                Ok(Json::Null)
            }
            "peers" => Ok(Json::Array(
                self.node
                    .peers()
                    .into_iter()
                    .map(|p| {
                        json!({"key": p.key.to_string(), "online": p.online, "transport": transport(p.transport), "name": self.node.peer_name(&p.key),
                               "app_version": p.app_version, "protocols": p.protocols, "shared_protocol": p.shared_protocol,
                               "addresses": p.addresses.iter().map(ToString::to_string).collect::<Vec<_>>()})
                    })
                    .collect(),
            )),
            "nearby" => Ok(Json::Array(
                self.node
                    .nearby()
                    .into_iter()
                    .map(|p| json!({"key": p.key.to_string(), "name": p.name, "source": format!("{:?}", p.source), "addresses": p.addresses.iter().map(ToString::to_string).collect::<Vec<_>>()}))
                    .collect(),
            )),
            "grant" => {
                let scope = Scope::new(resource(w(2)?, w(3)?), [w(4)?.parse::<Action>()?]).map_err(|e| e.to_string())?;
                let id = self.node.issue_grant(w(1)?, vec![scope], None, false).await.map_err(e)?;
                Ok(json!(id.as_str()))
            }
            "revoke" => self.node.revoke_grant(&GrantId(w(1)?.to_owned())).await.map(|()| Json::Null).map_err(e),
            "renew-due" => Ok(json!(self.node.renew_due().await.iter().map(|o| format!("{o:?}")).collect::<Vec<_>>())),
            "grants" => Ok(Json::Array(
                self.node
                    .grants()
                    .into_iter()
                    .map(|g| {
                        json!({"id": g.id.as_str(), "peer": g.peer.to_string(), "direction": direction(g.direction), "ended": g.ended,
                               "scopes": g.scopes, "expires_ms": g.expires_ms, "renews": g.renews_at_ms.is_some()})
                    })
                    .collect(),
            )),
            "session" => {
                let id = w(1)?.to_owned();
                let key = loa_bus::NodeKey(*self.node.key().as_bytes());
                let config = WriterConfig { session: SessionId::from(id.as_str()), owner: key, local: key, dom: Dom::new(), persist: Box::new(Discard), authorize: self.node.authorizer() };
                let writer = self.bus.open(config).map_err(|e| e.to_string())?;
                let ts = now_ms();
                let attrs = [
                    (attr::ID, Value::from(id.as_str())),
                    (attr::HARNESS, Value::from("omp")),
                    (attr::NODE, Value::from(self.node.key().to_string().as_str())),
                    (attr::CREATED, Value::Int(ts)),
                    (attr::SCHEMA, Value::Int(1)),
                    (attr::TITLE, Value::from("Fix the parser")),
                    (attr::PROJECT, Value::from("/home/owner/secret-project")),
                ];
                let c = |r: Result<Patch, loa_core::CommitError>| r.map_err(|e| e.to_string());
                let root = c(writer.commit_at(Draft::insert(DomNodeId::DOCUMENT, ElementKind::Session, attrs, ""), ts))?;
                let turn = c(writer.commit_at(Draft::insert(root.node, ElementKind::Turn, std::iter::empty::<(&str, Value)>(), ""), ts))?;
                c(writer.commit_at(Draft::insert(turn.node, ElementKind::Message, [(attr::ROLE, Value::from("user"))], "Why does it fail?"), ts))?;
                let answer = c(writer.commit_at(Draft::insert(turn.node, ElementKind::Message, [(attr::ROLE, Value::from("assistant"))], "Because"), ts))?;
                self.owned.insert(id, (writer, answer.node));
                Ok(Json::Null)
            }
            "session-append" => {
                let (writer, answer) = self.owned.get(w(1)?).ok_or("no such session")?;
                writer.commit_at(Draft::append(*answer, rest(2)), now_ms()).map_err(|e| e.to_string())?;
                Ok(json!(writer.seq()))
            }
            "session-xml" => {
                let (writer, _) = self.owned.get(w(1)?).ok_or("no such session")?;
                Ok(json!(writer.with_dom(xml::to_string)))
            }
            "list-remote" => {
                let listed = self.node.list_remote(w(1)?).await.map_err(e)?;
                Ok(Json::Array(
                    listed
                        .into_iter()
                        .map(|s| json!({"id": s.id, "title": s.title, "harness": s.harness, "actions": s.actions, "partial": s.partial, "last_seq": s.last_seq}))
                        .collect(),
                ))
            }
            "open" => {
                let view = self.node.open_remote(w(1)?, w(2)?).await.map_err(e)?;
                let seq = view.source_seq();
                self.views.insert(w(2)?.to_owned(), view);
                Ok(json!(seq))
            }
            "view" => {
                let view = self.views.get(w(1)?).ok_or("no such view")?;
                Ok(json!({"source_seq": view.source_seq(), "xml": view.writer().with_dom(xml::to_string), "ended": view.ended(),
                          "assistant": view.writer().with_dom(|d| text_of(d, "assistant")), "actions": view.actions()}))
            }
            "drive" => {
                let view = self.views.get(w(1)?).ok_or("no such view")?;
                let visible = view.writer().with_dom(|d| d.iter().find(|n| n.str_attr(attr::ROLE) == Some("assistant")).map(|n| n.id)).ok_or("no answer")?;
                let base = match w(2)? {
                    "-" => view.source_seq(),
                    seq => seq.parse().map_err(|_| "bad seq")?,
                };
                match view.drive_at(base, Draft::append(visible, rest(3))).await.map_err(e)? {
                    DriveOutcome::Applied { source_seq } => Ok(json!({"applied": source_seq})),
                    DriveOutcome::Conflict { current } => Ok(json!({"conflict": current})),
                }
            }
            "prompt" => {
                let view = self.views.get(w(1)?).ok_or("no such view")?;
                view.prompt(&rest(2)).await.map(|()| Json::Null).map_err(e)
            }
            "prompts" => Ok(Json::Array(self.prompts.lock().unwrap().clone())),
            "fork" => {
                let id = self.node.fork_remote(w(1)?, w(2)?).await.map_err(e)?;
                let store = self.node.config().sessions.clone().ok_or("no store")?;
                let dom = store.read(&id).map_err(|e| e.to_string())?;
                Ok(json!({"id": id, "xml": xml::to_string(&dom)}))
            }
            "list-folder" => {
                let entries = self.node.list_folder(w(1)?, w(2)?, words.get(3).copied().unwrap_or("")).await.map_err(e)?;
                Ok(Json::Array(entries.into_iter().map(|f| json!([f.name, f.dir, f.size])).collect()))
            }
            "read-folder" => Ok(json!(hex_encode(&self.node.read_folder_file(w(1)?, w(2)?, w(3)?).await.map_err(e)?))),
            "write-folder" => {
                let bytes = hex_decode(words.get(4).copied().unwrap_or(""));
                self.node.write_folder_file(w(1)?, w(2)?, w(3)?, &bytes).await.map(|()| Json::Null).map_err(e)
            }
            "shared-folders" => Ok(Json::Array(self.node.shared_folders().into_iter().map(|f| json!([f.peer.to_string(), f.path, f.can_write])).collect())),
            "stop" => {
                self.node.stop().await;
                Ok(Json::Null)
            }
            "start" => self.node.start().await.map(|()| Json::Null).map_err(e),
            other => Err(format!("unknown command {other}")),
        }
    }
}

#[tokio::main(flavor = "multi_thread", worker_threads = 4)]
pub async fn run(args: &[String]) {
    let mut dir: Option<PathBuf> = None;
    let mut seed_hex: Option<String> = None;
    let (mut name, mut bind, mut mdns) = ("rust".to_owned(), "127.0.0.1:0".to_owned(), false);
    let mut it = args.iter();
    while let Some(flag) = it.next() {
        match flag.as_str() {
            "--dir" => dir = it.next().map(PathBuf::from),
            "--seed" => seed_hex = it.next().cloned(),
            "--name" => name = it.next().unwrap().clone(),
            "--bind" => bind = it.next().unwrap().clone(),
            "--mdns" => mdns = true,
            other => panic!("unknown flag {other}"),
        }
    }
    let mut dirs = Vec::new();
    let dir = dir.unwrap_or_else(|| {
        let temp = tempfile::tempdir().unwrap();
        let path = temp.path().to_owned();
        dirs.push(temp);
        path
    });
    let store = Store::new(dir.join("sessions"), JournalOptions::default()).unwrap();
    let mut config = NodeConfig::new(dir.join("node"), name, "0.4.2");
    config.bind = bind.parse::<SocketAddr>().unwrap();
    config.mdns = mdns;
    config.tailscale = None;
    config.presence_interval = Duration::from_secs(3600);
    config.sessions = Some(store);
    let identity = match seed_hex {
        Some(hex) => NodeIdentity::from_secret_bytes(&seed(&hex)),
        None => NodeIdentity::generate().unwrap(),
    };
    let bus = Arc::new(Bus::new());
    let node = Node::open(config, &identity, KeySource::Keychain, Arc::new(BusSessions::new(Arc::clone(&bus)))).unwrap();
    node.start().await.unwrap();

    // A shared folder: notes.txt and docs/big.bin (more than one 512 KiB frame).
    let files = tempfile::tempdir().unwrap();
    let share = loa_util::fs::canonicalize(files.path()).unwrap().join("share");
    std::fs::create_dir_all(share.join("docs")).unwrap();
    std::fs::write(share.join("notes.txt"), "hello from rust").unwrap();
    std::fs::write(share.join("docs/big.bin"), big()).unwrap();
    dirs.push(files);

    let prompts = Arc::new(Mutex::new(Vec::new()));
    let mut events = node.events();
    let sink = Arc::clone(&prompts);
    tokio::spawn(async move {
        loop {
            match events.recv().await {
                Ok(NodeEvent::PromptRequested { peer, session, text }) => sink.lock().unwrap().push(json!([peer.to_string(), session, text])),
                Ok(_) | Err(tokio::sync::broadcast::error::RecvError::Lagged(_)) => {}
                Err(_) => break,
            }
        }
    });
    let mut peer = Peer { node, bus, owned: HashMap::new(), views: HashMap::new(), prompts, share, _dirs: dirs };
    let mut lines = BufReader::new(tokio::io::stdin()).lines();
    let mut stdout = tokio::io::stdout();
    while let Ok(Some(line)) = lines.next_line().await {
        let line = line.trim_end();
        if line == "quit" {
            break;
        }
        let reply = match peer.handle(line).await {
            Ok(value) => format!("OK {value}\n"),
            Err(error) => format!("ERR {}\n", error.replace('\n', " ")),
        };
        stdout.write_all(reply.as_bytes()).await.unwrap();
        stdout.flush().await.unwrap();
    }
    peer.views.clear();
    peer.node.stop().await;
}

/// 1 300 000 bytes `i % 251`, the folder payload of `two_nodes.rs`.
pub fn big() -> Vec<u8> { (0..1_300_000u32).map(|i| (i % 251) as u8).collect() }
