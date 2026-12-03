use std::net::SocketAddr;
use std::path::Path;
use std::process::Stdio;
use std::sync::{Arc, OnceLock};
use std::time::Duration;

use omgui_bus::{JournalOptions, Store};
use omgui_core::{Dom, Draft};
use omgui_p2p::{Endpoint, Node, NodeConfig, NodeId, RelayConfig};
use omgui_session::library::Library;
use omgui_trust::{GrantStore, KeySource, NodeIdentity};
use omgui_util::error::Result;
use serde_json::{Value, json};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader, Lines};
use tokio::process::{Child, ChildStdin, ChildStdout, Command};
use tokio::time::timeout;

use super::commands::{Commands, text};

const REPLY: &str = "runner-mesh-reply: ";

#[derive(Default)]
struct Authorizer(OnceLock<Arc<dyn omgui_bus::Authorize>>);

impl omgui_bus::Authorize for Authorizer {
    fn authorize(&self, session: &omgui_bus::SessionId, requester: &omgui_bus::NodeKey, draft: &Draft, dom: &Dom) -> Result<()> {
        self.0.get().unwrap().authorize(session, requester, draft, dom)
    }
}
const DEADLINE: Duration = Duration::from_secs(12);

#[derive(Clone, Copy, Debug)]
pub enum Role {
    Agent = 1,
    A,
    B,
    Client,
    Approver,
}

impl Role {
    fn name(self) -> String { format!("{self:?}").to_lowercase() }
}

pub struct Process {
    child: Child,
    input: ChildStdin,
    output: Lines<BufReader<ChildStdout>>,
    pub key: NodeId,
    pub addr: SocketAddr,
    role: Role,
}

impl Process {
    pub async fn launch(root: &Path, role: Role, address: Option<SocketAddr>) -> Self {
        let mut child = Command::new(std::env::current_exe().unwrap())
            .args(["--exact", "runner_mesh_child", "--ignored", "--nocapture", "--quiet"])
            .env("RUNNER_MESH_ROLE", (role as u8).to_string())
            .env("RUNNER_MESH_DIR", root.join(role.name()))
            .env("RUNNER_MESH_BIND", address.unwrap_or_else(|| SocketAddr::from(([127, 0, 0, 1], 0))).to_string())
            .stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::inherit())
            .kill_on_drop(true).spawn().unwrap();
        let input = child.stdin.take().unwrap();
        let mut output = BufReader::new(child.stdout.take().unwrap()).lines();
        let ready = timeout(DEADLINE, response(&mut output)).await.unwrap_or_else(|_| panic!("{role:?} launch timed out"));
        let key = Node::parse_key(text(&ready["key"])).unwrap();
        let addr = text(&ready["udp"]).parse().unwrap();
        eprintln!("mesh {role:?} pid={} key={key} udp={addr}", child.id().unwrap());
        if let Some(expected) = address { assert_eq!(addr, expected, "restart changed the listening address"); }
        Self { child, input, output, key, addr, role }
    }

    pub async fn request(&mut self, command: Value) -> Reply {
        let value = timeout(DEADLINE, async {
            self.input.write_all(format!("{command}\n").as_bytes()).await.unwrap();
            response(&mut self.output).await
        }).await.unwrap_or_else(|_| panic!("{:?} timed out on {command}", self.role));
        Reply { value, command, role: self.role }
    }

    pub async fn kill(mut self) {
        timeout(DEADLINE, self.child.kill()).await.expect("process kill timed out").unwrap();
        assert!(!self.child.try_wait().unwrap().unwrap().success(), "expected a physical kill");
        eprintln!("mesh {:?} key={} offline: process killed and reaped", self.role, self.key);
    }
}

pub struct Reply {
    value: Value,
    command: Value,
    role: Role,
}

impl Reply {
    #[track_caller]
    pub fn ok(self) -> Value {
        assert!(self.value.get("ok").is_some(), "{:?} {}: {}", self.role, self.command, self.value);
        self.value["ok"].clone()
    }

    #[track_caller]
    pub fn error(self, codes: &[&str]) {
        assert!(self.value["error"].as_str().is_some_and(|code| codes.contains(&code)),
            "{:?} {}: expected error {codes:?}, got {}", self.role, self.command, self.value);
        eprintln!("mesh {:?} {}: {}", self.role, self.command[0], self.value);
    }
}

async fn response(lines: &mut Lines<BufReader<ChildStdout>>) -> Value {
    while let Some(line) = lines.next_line().await.unwrap() {
        if let Some((_, reply)) = line.split_once(REPLY) { return serde_json::from_str(reply).unwrap(); }
        eprintln!("child: {line}");
    }
    panic!("mesh child exited without replying");
}

pub fn endpoint(node: &Node) -> (SocketAddr, SocketAddr) {
    let Endpoint::Listening { udp, tcp } = node.status().endpoint else { panic!("mesh node not listening"); };
    (udp[0], tcp)
}

pub async fn serve() {
    let role: u8 = std::env::var("RUNNER_MESH_ROLE").unwrap().parse().unwrap();
    let dir = std::path::PathBuf::from(std::env::var_os("RUNNER_MESH_DIR").unwrap());
    std::fs::create_dir_all(&dir).unwrap();
    let mut config = NodeConfig::new(dir.join("node"), format!("mesh-{role}"), "integration-test");
    config.bind = std::env::var("RUNNER_MESH_BIND").unwrap().parse().unwrap();
    config.relay = RelayConfig::Off;
    config.mdns = false;
    config.tailscale = None;
    config.presence_interval = if role == Role::Agent as u8 { Duration::from_millis(400) } else { Duration::from_secs(3600) };
    let identity = NodeIdentity::from_secret_bytes(&[role; 32]);
    let grants = Arc::new(GrantStore::open(&dir.join("grants.sqlite")).unwrap());
    let store = Store::new(dir.join("sessions"), JournalOptions::default()).unwrap();
    let authorizer = Arc::new(Authorizer::default());
    let library = Arc::new(Library::new(store, identity.public_key().into(), authorizer.clone()));
    let node = Node::open(config, &identity, KeySource::Memory { reason: "mesh integration fixture".into() }, library, grants).unwrap();
    assert!(authorizer.0.set(node.authorizer()).is_ok());
    node.start().await.unwrap();
    let (udp, _) = endpoint(&node);
    println!("{REPLY}{}", json!({"key": node.key().to_string(), "udp": udp.to_string()}));
    let mut control = Commands::new(node.clone(), dir);
    let mut commands = BufReader::new(tokio::io::stdin()).lines();
    while let Some(line) = commands.next_line().await.unwrap() {
        let command = serde_json::from_str(&line).unwrap();
        let answer = match control.handle(command).await {
            Ok(data) => json!({"ok": data}),
            Err(e) => json!({"error": format!("{:?}", e.code), "detail": e.msg}),
        };
        println!("{REPLY}{answer}");
    }
    node.stop().await;
}
