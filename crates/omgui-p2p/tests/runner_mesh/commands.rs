use std::net::UdpSocket;
use std::path::PathBuf;
use std::time::Duration;

use omgui_p2p::{AgentReply, AgentRequest, AgentSubmission, Endpoint, Handoff, HistoryHash, HistoryRun, Node, RunnerProfile, TaskSpec};
use omgui_trust::{Action, GrantId, Resource, Scope};
use omgui_util::error::Result;
use omgui_util::time::now_ms;
use prost::Message;
use serde_json::{Value, json};
use tokio::net::TcpStream;
use tokio::time::{sleep, timeout};

use super::conversation::Conversation;
use super::process::endpoint;
use super::work::Job;

pub const ADAPTER: &str = "artifact-v1";
pub const MODEL: &str = "local";
const MEMORY: u64 = 4096;
const DISK: u64 = 4096;

pub fn text(v: &Value) -> &str { v.as_str().unwrap() }
pub fn wire<T: Message + Default>(v: Value) -> T { T::decode(serde_json::from_value::<Vec<u8>>(v).unwrap().as_slice()).unwrap() }

fn task_spec(tools: &Value, effects: &Value) -> TaskSpec {
    TaskSpec {
        adapter: ADAPTER.into(), model: MODEL.into(),
        tools: serde_json::from_value(tools.clone()).unwrap(), memory_bytes: MEMORY, disk_bytes: DISK,
        inputs: vec![], effects: serde_json::from_value(effects.clone()).unwrap(),
    }
}

pub struct Commands {
    node: Node,
    dir: PathBuf,
    job: Option<Job>,
    conversation: Conversation,
}

impl Commands {
    pub fn new(node: Node, dir: PathBuf) -> Self { Self { node, dir, job: None, conversation: Conversation::default() } }

    pub async fn handle(&mut self, cmd: Value) -> Result<Value> {
        let node = &self.node;
        let arg = |i: usize| text(&cmd[i]);
        let run = || -> Result<HistoryRun> { Ok(HistoryRun { agent: Node::parse_key(arg(1))?, run_id: arg(2).into() }) };
        let value = match arg(0) {
            "meet" => { node.add_peer(arg(1), Some(arg(2))).await?; Value::Null }
            "grant" => {
                let actions = cmd[2].as_array().unwrap().iter().map(|v| match text(v) {
                    "read" => Action::Read,
                    "submit" => Action::Submit,
                    "run" => Action::Run,
                    "approve" => Action::Approve,
                    "handoff" => Action::Handoff,
                    action => panic!("unknown fixture action: {action}"),
                });
                json!(node.issue_grant(arg(1), vec![Scope::new(Resource::PersonalAgent, actions)?], None, false).await?.0)
            }
            "revoke" => { node.revoke_grant(&GrantId(arg(1).into())).await?; Value::Null }
            "grant-history" => {
                node.issue_grant(arg(3), vec![Scope::new(run()?.resource(), [Action::Read])?], None, false).await?;
                Value::Null
            }
            "tree-create" => json!(node.create_file_tree()?.run_id),
            "tree-writer" => json!(node.issue_grant(arg(3), vec![Scope::new(run()?.resource(), [Action::Write])?], None, false).await?.0),
            "tree-head" => json!(node.read_file_tree(&run()?)?.head),
            "tree-edit" => {
                let pin = serde_json::from_value(cmd[3].clone()).unwrap();
                json!(node.edit_file_tree(&run()?, pin, arg(4), cmd[5].as_str().map(str::as_bytes))?.head)
            }
            "tree-sync" => {
                let view = node.sync_file_tree(Node::parse_key(arg(3))?, &run()?).await?;
                json!({"head": view.head, "files": view.files.into_iter().map(|f| (f.path, f.versions)).collect::<Vec<_>>()})
            }
            "configure" => {
                node.configure_runner(Node::parse_key(arg(1))?, Some(RunnerProfile {
                    adapters: vec![ADAPTER.into()], models: vec![arg(2).into()],
                    tools: serde_json::from_value(cmd[4].clone()).unwrap(), memory_bytes: 8 * MEMORY,
                    disk_bytes: cmd[5].as_u64().unwrap_or(8 * DISK),
                    slots: 4, awake_until_ms: now_ms() + cmd[3].as_i64().unwrap(),
                }))?;
                Value::Null
            }
            "submit" => {
                let reply = node.agent_call(Node::parse_key(arg(1))?, AgentSubmission::new(arg(2)).into()).await?;
                let AgentReply::Receipt(receipt) = reply else { panic!("expected receipt, got {reply:?}"); };
                json!(receipt.run_id)
            }
            "schedule" => json!(node.schedule_run(arg(1), task_spec(&cmd[2], &cmd[3])).await?.encode_to_vec()),
            "default-spec" => {
                let spec = (!cmd[1].is_null()).then(|| task_spec(&cmd[1], &json!([])));
                node.set_default_runner_spec(spec.as_ref())?;
                Value::Null
            }
            "status" => json!(node.agent_run_state(Node::parse_key(arg(1))?, arg(2)).await?.encode_to_vec()),
            "handoff" => json!(node.handoff_run(Node::parse_key(arg(1))?, wire::<Handoff>(cmd[2].clone())).await?.encode_to_vec()),
            "poll" => {
                let request = AgentRequest::Poll { after: cmd[2].as_u64().unwrap() };
                match node.agent_call(Node::parse_key(arg(1))?, request).await? {
                    AgentReply::Delivery(d) => json!(d.encode_to_vec()),
                    AgentReply::Empty => Value::Null,
                    other => panic!("unexpected poll response {other:?}"),
                }
            }
            "replicate" => {
                let hash: HistoryHash = serde_json::from_value(cmd[4].clone()).unwrap();
                let run = run()?;
                let sync = node.replicate_history(Node::parse_key(arg(3))?, &run, Some(hash)).await?;
                assert_eq!(sync.commit, hash);
                let restored = node.restore_history(&run, hash)?;
                json!(restored.attempt_id)
            }
            "restore-result" => {
                let hash: HistoryHash = serde_json::from_value(cmd[3].clone()).unwrap();
                let restored = node.restore_history(&run()?, hash)?;
                let entry = restored.entries.iter().find(|entry| entry.kind == omgui_p2p::EntryKind::Result).unwrap();
                json!(entry.data)
            }
            "start" => {
                assert!(self.job.is_none(), "fixture already has an active callback");
                let resume = serde_json::from_value(cmd[4].clone()).unwrap();
                let (job, pin) = Job::start(node.clone(), &self.dir, run()?, arg(3).into(), resume).await?;
                self.job = Some(job);
                json!(pin)
            }
            "try-start" => json!(node.run_assigned(&run()?, arg(3), |_| async { panic!("unexpected worker callback invocation") }).await?),
            "finish" => {
                let job = self.job.take().expect("fixture has no active callback");
                job.finish(node, cmd[1].as_bool().unwrap()).await?
            }
            "sync" => { node.sync_runner_attempt(&run()?, arg(3)).await?; Value::Null }
            "cut" => {
                let (udp, tcp) = endpoint(node);
                node.stop().await;
                assert_eq!(node.status().endpoint, Endpoint::Stopped);
                // Wait for both real listener sockets to be gone, not merely a changed presence flag.
                timeout(Duration::from_secs(2), async {
                    loop {
                        if UdpSocket::bind(udp).is_ok() && TcpStream::connect(tcp).await.is_err() { break; }
                        sleep(Duration::from_millis(10)).await;
                    }
                }).await.expect("transport sockets still open after cut");
                Value::Null
            }
            "reconnect" => { node.start().await?; json!(endpoint(node).0.to_string()) }
            "starts" => json!(super::work::starts(&self.dir)),
            op if op.starts_with("client-") || op.starts_with("runner-") => self.conversation.handle(node, cmd).await?,
            other => panic!("unknown fixture command {other}"),
        };
        Ok(value)
    }
}
