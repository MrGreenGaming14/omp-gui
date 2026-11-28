//! Writes the format golden fixtures the C++ `*format*`/`*golden*` tests read back byte for byte.
//! Usage: `cargo run -- <golden dir>` (normally `cpp/tests/golden`), from a checkout with `crates/`.

use async_trait::async_trait;
use loa_contracts::surface::{SurfaceInfo, SurfaceMode, SurfaceUri};
use loa_contracts::tools::{CallCtx, DynTool, OutputBlock, ToolAnnotations, ToolOutput, ToolSet};
use loa_contracts::harness::HostToolSpec;
use loa_core::{Dom, Draft, ElementKind as K, MemorySink, NodeId, PatchSink, Value, attr};
use loa_harness::kit::NativeCodec;
use loa_settings::models::rpc;
use loa_settings::projects::{DigestContent, FileNote};
use loa_settings::updates;
use loa_trust::{Action, GrantSpec, GrantStore, Narrowing, NodeIdentity, Resource, Scope};
use prost::Message;
use serde::Serialize;
use serde_json::{Value as Json, json};
use std::path::{Path, PathBuf};
use std::sync::Arc;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};

/// The surface resource code of `crates/loa-surfaces/src/hub/mcp.rs` (a private module there).
#[allow(dead_code)]
#[path = "../../../../crates/loa-surfaces/src/hub/mcp.rs"]
mod surface_mcp;

/// The decision form code of `crates/loa-ui-session/src/decisions/form.rs` (its crate pulls in iced).
#[allow(dead_code)]
#[path = "../../../../crates/loa-ui-session/src/decisions/form.rs"]
mod form;

fn write(out: &Path, name: &str, bytes: impl AsRef<[u8]>) {
    let path = out.join(name);
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    std::fs::write(path, bytes).unwrap();
}

fn pretty(value: &Json) -> String {
    serde_json::to_string_pretty(value).unwrap() + "\n"
}

fn jsonl<T: Serialize>(values: &[T]) -> String {
    values.iter().map(|v| serde_json::to_string(v).unwrap() + "\n").collect()
}

// ---- P2P-3: mDNS announcements ----

fn mdns(out: &Path) {
    use loa_p2p::discovery::Announce;
    let node = iroh::SecretKey::from_bytes(&[5; 32]).public();
    let mut cases = Vec::new();
    for (udp, tcp, name) in [(31415u16, 31416u16, "laptop ✓"), (31415, 31415, ""), (40000, 31415, "a \"quoted\"=name")] {
        let announce = Announce { node, udp_port: udp, tcp_port: tcp, name: name.into() };
        let info = announce.info().unwrap();
        let txt: Vec<Json> = info.get_properties().iter().map(|p| json!([p.key(), p.val_str()])).collect();
        let record = json!({
            "ty_domain": info.get_type(),
            "fullname": info.get_fullname(),
            "hostname": info.get_hostname(),
            "port": info.get_port(),
            "txt": txt,
        });
        cases.push(json!({
            "announce": { "node": node.to_string(), "udp_port": udp, "tcp_port": tcp, "name": name },
            "record": record,
        }));
    }
    write(out, "p2p/mdns.json", pretty(&json!(cases)));
}

// ---- TRUST-2: the keychain entry ----

fn keychain(out: &Path) {
    use loa_trust::KeyStore;
    // Make the platform store resolve first, then swap in the mock store so nothing touches the OS.
    let _ = keyring::Entry::store_status();
    keyring_core::set_default_store(keyring_core::mock::Store::new().unwrap());
    loa_trust::OsKeychain.store(&[7; 32]).unwrap();
    let entries = keyring_core::Entry::search(&std::collections::HashMap::new()).unwrap();
    assert_eq!(entries.len(), 1);
    let (service, user) = entries[0].get_specifiers().unwrap();
    assert_eq!(entries[0].get_secret().unwrap(), vec![7; 32]);
    write(out, "trust/keychain.txt", format!("service {service}\nuser {user}\n"));
}

// ---- TRUST-3: tokens minted by Rust ----

const NOW: i64 = 1_800_000_000_000;

fn trust(out: &Path) {
    let key = |b: u8| NodeIdentity::from_secret_bytes(&[b; 32]);
    let (root, holder, next) = (key(21), key(22), key(23));
    let scopes = vec![
        Scope::new(Resource::Session { id: "x".into() }, [Action::View, Action::Drive]).unwrap(),
        Scope::new(Resource::Folder { path: "/srv/share".into() }, [Action::Read]).unwrap(),
        Scope::new(Resource::Prompt { session: "two".into(), turn: NodeId(3) }, [Action::View]).unwrap(),
    ];
    let issuer = GrantStore::with_connection(rusqlite::Connection::open_in_memory().unwrap()).unwrap();
    let spec = GrantSpec { scopes, ttl_ms: 1_000_000_000_000, reshare: true, until_ms: None };
    let issued = issuer.issue(&root, holder.public_key(), spec.clone(), NOW).unwrap();
    let held = GrantStore::with_connection(rusqlite::Connection::open_in_memory().unwrap()).unwrap();
    held.receive(&holder.public_key(), &root.public_key(), &issued.token).unwrap();
    let narrowing = Narrowing {
        scopes: Some(vec![Scope::new(Resource::Session { id: "x".into() }, [Action::View]).unwrap()]),
        ttl_ms: 60_000,
        reshare: false,
    };
    let reshared = held.reshare(&holder, &issued.id, next.public_key(), narrowing.clone(), NOW).unwrap();
    write(out, "trust/rust_root_token.bin", &issued.token);
    write(out, "trust/rust_reshared_token.bin", &reshared.token);
    let facts = json!({
        "now_ms": NOW,
        "root_seed": 21,
        "holder_seed": 22,
        "reshare_holder_seed": 23,
        "root": root.public_key().to_string(),
        "holder": holder.public_key().to_string(),
        "reshare_holder": next.public_key().to_string(),
        "root_grant": { "id": issued.id.as_str(), "expires_ms": issued.expires_ms, "definition": serde_json::to_value(&spec).unwrap() },
        "reshare_grant": { "id": reshared.id.as_str(), "expires_ms": reshared.expires_ms, "definition": serde_json::to_value(&narrowing).unwrap() },
    });
    write(out, "trust/rust_tokens.json", pretty(&facts));
}

// ---- PROJECTS-1: the drafts `write_drafts` commits ----

fn projects(out: &Path) {
    use loa_projects::digest::write_drafts;
    let sink = Arc::new(MemorySink::new());
    let attrs = [(attr::ID, Value::from("d")), (attr::HARNESS, "omp".into()), (attr::NODE, "node-a".into()), (attr::CREATED, 50i64.into()), (attr::PROJECT, "loa".into())];
    let root = sink.commit_at(Draft::insert(NodeId::DOCUMENT, K::Session, attrs, ""), 50).unwrap().node;
    let turn = |user: &str, assistant: &str, ended: i64| {
        let t = sink.commit(Draft::insert(root, K::Turn, [(attr::STATUS, Value::from("done")), (attr::ENDED, ended.into())], "")).unwrap().node;
        sink.commit(Draft::insert(t, K::Message, [(attr::ROLE, Value::from("user"))], user)).unwrap();
        sink.commit(Draft::insert(t, K::Message, [(attr::ROLE, Value::from("assistant"))], assistant)).unwrap();
        t
    };
    let t1 = turn("Write the relay docs", "Wrote docs/relay.md with a \"quoted\" note.", 60);
    turn("héllo wörld ✓", "multi\nline\n  reply", 70);
    let dom = sink.dom();
    let first = DigestContent { summary: "first".into(), ..Default::default() };
    for draft in write_drafts(&dom, &first, dom.seq(), None, 0) {
        sink.commit(draft).unwrap();
    }
    let full = DigestContent {
        summary: "Documented the relay.\nTwo lines.".into(),
        decisions: vec!["Use a self hosted relay".into(), "Keep port 31415".into()],
        files: vec![FileNote { path: "docs/relay.md".into(), note: "written".into() }, FileNote { path: "README.md".into(), note: String::new() }],
        open_items: vec!["link from the README".into()],
        pointers: vec![t1],
    };
    let mut dom: Dom = sink.dom();
    let drafts = write_drafts(&dom.clone(), &full, dom.seq(), Some("smol"), 1_700_000_000_123);
    let mut bytes = Vec::new();
    for draft in drafts {
        let patch = dom.commit(draft, 1_700_000_000_456).unwrap();
        loa_bus::proto::Patch::from(&patch).encode_length_delimited(&mut bytes).unwrap();
    }
    write(out, "projects/digest-write.pb", bytes);
}

// ---- REMOTE-2: known_hosts lines `add` appends ----

fn remote(out: &Path) {
    use loa_remote::known_hosts::KnownHosts;
    use russh::keys::ssh_key::private::Ed25519Keypair;
    use russh::keys::{PrivateKey, PublicKey};
    let key = |b: u8| PrivateKey::from(Ed25519Keypair::from_seed(&[b; 32]));
    let (a, b) = (key(9), key(10));
    let line = |k: &PrivateKey| PublicKey::new(k.public_key().key_data().clone(), "").to_openssh().unwrap() + "\n";
    write(out, "remote/known_hosts.a.pub", line(&a));
    write(out, "remote/known_hosts.b.pub", line(&b));
    let dir = tempfile::tempdir().unwrap();
    let file = dir.path().join("kh");
    let before = "|1|MDEyMzQ1Njc4OWFiY2RlZmdoaWo=|z4cKjvYv1gU3fDIW2iJ0x1J3fRw= ssh-ed25519 AAAA\n# no newline";
    std::fs::write(&file, before).unwrap();
    let kh = KnownHosts::new(vec![file.clone()], file.clone());
    kh.add("10.0.0.5", 2200, a.public_key().key_data()).unwrap();
    kh.add("h", 22, b.public_key().key_data()).unwrap();
    kh.add("::1", 2222, a.public_key().key_data()).unwrap();
    kh.add("Web.Example", 22, b.public_key().key_data()).unwrap();
    write(out, "remote/known_hosts.before", before);
    write(out, "remote/known_hosts.after", std::fs::read(&file).unwrap());
}

// ---- SETTINGS-2/3: omp RPC frames and the updates JSON forms ----

fn settings(out: &Path) {
    let v = |s: &str| semver::Version::parse(s).unwrap();
    write(out, "settings/rpc/login_provider.jsonl", jsonl(&[
        rpc::LoginProvider { id: "anthropic".into(), name: "Anthropic".into(), available: true, authenticated: false },
        rpc::LoginProvider { id: "gw".into(), name: "Gate \"way\" ✓".into(), available: false, authenticated: true },
    ]));
    let costs = [
        rpc::ModelCost { input: 3.0, output: 15.0, cache_read: 0.3, cache_write: 3.75 },
        rpc::ModelCost { input: 0.075, output: 1e-7, cache_read: 0.0, cache_write: 1234567.5 },
    ];
    write(out, "settings/rpc/model_cost.jsonl", jsonl(&costs));
    let thinking = [
        rpc::ThinkingConfig { mode: "effort".into(), efforts: vec!["low".into(), "high".into()], default_level: Some("high".into()) },
        rpc::ThinkingConfig { mode: "none".into(), efforts: vec![], default_level: None },
    ];
    write(out, "settings/rpc/thinking_config.jsonl", jsonl(&thinking));
    let mut extra = serde_json::Map::new();
    extra.insert("baseUrl".into(), json!("http://x"));
    extra.insert("priority".into(), json!(3));
    extra.insert("headers".into(), json!({ "x-a": "1", "b": [1, 2.5, null, true] }));
    write(out, "settings/rpc/model_info.jsonl", jsonl(&[
        rpc::ModelInfo {
            id: "m1".into(),
            name: "M One".into(),
            provider: "gw".into(),
            api: "openai-completions".into(),
            reasoning: true,
            input: vec!["text".into(), "image".into()],
            cost: costs[0],
            context_window: Some(200_000),
            max_tokens: Some(4096),
            thinking: Some(thinking[0].clone()),
            extra,
        },
        rpc::ModelInfo {
            id: "m2".into(),
            name: "M Two".into(),
            provider: "local".into(),
            api: String::new(),
            reasoning: false,
            input: vec![],
            cost: rpc::ModelCost::default(),
            context_window: None,
            max_tokens: None,
            thinking: None,
            extra: serde_json::Map::new(),
        },
    ]));
    write(out, "settings/rpc/login_ui_request.jsonl", jsonl(&[
        rpc::LoginUiRequest::OpenUrl { id: "7".into(), url: "https://auth.example/authorize?x=1&y=2".into(), launch_url: Some("http://127.0.0.1:5555/l".into()), instructions: Some("Sign in".into()) },
        rpc::LoginUiRequest::OpenUrl { id: "7b".into(), url: "https://a".into(), launch_url: None, instructions: None },
        rpc::LoginUiRequest::Notify { id: "9".into(), message: "Waiting for browser…".into(), notify_type: Some("info".into()) },
        rpc::LoginUiRequest::Notify { id: "9b".into(), message: "x".into(), notify_type: None },
        rpc::LoginUiRequest::Input { id: "8".into(), title: "Paste the callback URL".into(), placeholder: Some("http://".into()), timeout: Some(600_000) },
        rpc::LoginUiRequest::Input { id: "8b".into(), title: "t".into(), placeholder: None, timeout: None },
        rpc::LoginUiRequest::Cancel { id: "10".into(), target_id: "8".into() },
    ]));
    write(out, "settings/rpc/ui_response.jsonl", jsonl(&[
        rpc::UiResponse::Value { id: "8".into(), value: "http://cb?code=a\"b".into() },
        rpc::UiResponse::Cancelled { id: "8".into(), cancelled: true },
    ]));
    write(out, "settings/rpc/logout_account.jsonl", jsonl(&[
        rpc::LogoutAccount { credential_id: 4, provider: "anthropic".into(), label: "me@example.com".into(), detail: "Pro".into(), kind: "oauth".into(), active: true },
        rpc::LogoutAccount { credential_id: -1, provider: "gw".into(), label: "key ✓".into(), detail: String::new(), kind: "api_key".into(), active: false },
    ]));

    use updates::*;
    write(out, "settings/updates/product_kind.jsonl", jsonl(&[ProductKind::App, ProductKind::Omp, ProductKind::Harness("claude".into())]));
    let sha = Checksum::Sha256("ab".repeat(32));
    write(out, "settings/updates/checksum.jsonl", jsonl(&[sha.clone(), Checksum::Sha512("cd".into())]));
    write(out, "settings/updates/archive_format.jsonl", jsonl(&[ArchiveFormat::TarGz, ArchiveFormat::Zip, ArchiveFormat::NpmTarball, ArchiveFormat::Raw]));
    let artifact = Artifact { name: "loa.tar.gz".into(), url: "https://dl/loa.tar.gz".into(), size: Some(12_345_678), checksum: Some(sha), format: ArchiveFormat::TarGz, signature_url: Some("https://dl/loa.sig".into()) };
    let bare = Artifact { name: "omp.tgz".into(), url: "https://x".into(), size: None, checksum: None, format: ArchiveFormat::NpmTarball, signature_url: None };
    write(out, "settings/updates/artifact.jsonl", jsonl(&[artifact.clone(), bare]));
    write(out, "settings/updates/release.jsonl", jsonl(&[
        Release { product: "loa".into(), version: v("1.2.3-beta.1+build.5"), notes: "Fixes:\n- \"quoted\" ✓".into(), published_at: Some("2026-01-02T03:04:05Z".into()), artifact: Some(artifact) },
        Release { product: "omp".into(), version: v("19.0.0"), notes: String::new(), published_at: None, artifact: None },
    ]));
    write(out, "settings/updates/rate_limit.jsonl", jsonl(&[RateLimit { remaining: 0, reset_unix: 1_800_000_000 }]));
    let checks = [GateCheck::ToolSchemas, GateCheck::SessionFormat, GateCheck::ConfigSchema, GateCheck::RpcProtocol, GateCheck::ContractTests, GateCheck::Changelog];
    write(out, "settings/updates/gate_check.jsonl", jsonl(&checks));
    write(out, "settings/updates/verdict.jsonl", jsonl(&[Verdict::Pass, Verdict::Harmful]));
    let results = vec![
        CheckResult::pass(GateCheck::ToolSchemas, vec![]),
        CheckResult::flag(GateCheck::Changelog, vec!["removed `foo`".into(), "renamed bar → baz".into()]),
        CheckResult::failed_to_run(GateCheck::RpcProtocol, "timeout"),
    ];
    write(out, "settings/updates/check_result.jsonl", jsonl(&results));
    let report = GateReport { product: "omp".into(), from: v("1.0.0"), to: v("1.1.0"), checks: results };
    write(out, "settings/updates/gate_report.jsonl", jsonl(std::slice::from_ref(&report)));
    write(out, "settings/updates/held_update.jsonl", jsonl(&[HeldUpdate { version: v("1.1.0"), report, held_at_unix: 1_750_000_000 }]));
    write(out, "settings/updates/active.jsonl", jsonl(&[Active { current: v("1.2.3"), previous: Some(v("1.2.2")) }, Active { current: v("0.1.0"), previous: None }]));
    write(out, "settings/updates/peer_info.jsonl", jsonl(&[
        PeerInfo { node: "ab".repeat(32), name: Some("desk".into()), app_version: Some(v("0.3.0")), alpns: vec!["omp/control/1".into(), "omp/session/1".into()] },
        PeerInfo { node: "cd".into(), name: None, app_version: None, alpns: vec![] },
    ]));
    let standings = [Standing::Current, Standing::Behind { majors: 0, minors: 2, patches: 0 }, Standing::Ahead, Standing::Unknown];
    write(out, "settings/updates/standing.jsonl", jsonl(&standings));
    let protocols = vec![
        ProtocolStatus { family: "omp/control".into(), shared: Some(1), local: Some(1), peer: Some(2) },
        ProtocolStatus { family: "omp/folder".into(), shared: None, local: None, peer: Some(1) },
    ];
    write(out, "settings/updates/protocol_status.jsonl", jsonl(&protocols));
    write(out, "settings/updates/peer_standing.jsonl", jsonl(&[
        PeerStanding { node: "ab".into(), name: Some("desk".into()), app_version: Some(v("0.3.0")), standing: standings[1].clone(), protocols, can_talk: true },
        PeerStanding { node: "cd".into(), name: None, app_version: None, standing: Standing::Unknown, protocols: vec![], can_talk: false },
    ]));
}

// ---- MCP-1: tools/list and tools/call results on the wire ----

struct Fixed {
    name: &'static str,
    schema: &'static str,
    hints: ToolAnnotations,
    answer: Result<ToolOutput, String>,
}

#[async_trait]
impl DynTool for Fixed {
    fn spec(&self) -> HostToolSpec {
        HostToolSpec { name: self.name.into(), description: format!("The {} tool", self.name), input_schema: self.schema.into() }
    }
    fn annotations(&self) -> ToolAnnotations { self.hints.clone() }
    async fn call(&self, _: &CallCtx, _: Json) -> Result<ToolOutput, String> { self.answer.clone() }
}

async fn mcp(out: &Path) {
    let mut tools = ToolSet::new();
    let png = OutputBlock::Image { mime: "image/png".into(), data: b"\x89PNG\r\n\x1a\nhi".to_vec().into() };
    tools
        .add(Arc::new(Fixed {
            name: "echo",
            schema: r#"{"type":"object","properties":{"text":{"type":"string","description":"what to say ✓"}},"required":["text"]}"#,
            hints: ToolAnnotations { title: Some("Echo".into()), read_only: true, destructive: false },
            answer: Ok(ToolOutput::text("hi \"there\"\nline ✓")),
        }))
        .add(Arc::new(Fixed {
            name: "shot",
            schema: r#"{"type":"object"}"#,
            hints: ToolAnnotations { title: None, read_only: false, destructive: true },
            answer: Ok(ToolOutput { blocks: vec![OutputBlock::Text("stale tag".into()), png], is_error: true }),
        }))
        .add(Arc::new(Fixed { name: "fail", schema: "{}", hints: ToolAnnotations::default(), answer: Err("boom: no such file".into()) }))
        .add(Arc::new(Fixed {
            name: "titled",
            schema: r#"{"type":"object","properties":{}}"#,
            hints: ToolAnnotations { title: Some("Only a title".into()), read_only: false, destructive: false },
            answer: Ok(ToolOutput { blocks: vec![], is_error: false }),
        }));
    let (client, server) = tokio::io::duplex(1 << 20);
    let (server_read, server_write) = tokio::io::split(server);
    let serving = tokio::spawn(loa_mcp::ToolSetMcp::new(tools, "golden").serve(server_read, server_write));
    let (client_read, mut client_write) = tokio::io::split(client);
    let mut lines = BufReader::new(client_read).lines();
    let init = json!({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"golden","version":"0"}}});
    client_write.write_all(format!("{init}\n").as_bytes()).await.unwrap();
    lines.next_line().await.unwrap().unwrap();
    client_write.write_all(b"{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n").await.unwrap();
    let requests = [
        json!({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}}),
        json!({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hi"}}}),
        json!({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"shot","arguments":{}}}),
        json!({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"fail"}}),
        json!({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"titled","arguments":{}}}),
        json!({"jsonrpc":"2.0","id":"six","method":"tools/call","params":{"name":"nope","arguments":{}}}),
    ];
    let (mut sent, mut answers) = (String::new(), String::new());
    for request in requests {
        let line = request.to_string();
        client_write.write_all(format!("{line}\n").as_bytes()).await.unwrap();
        sent += &(line + "\n");
        answers += &(lines.next_line().await.unwrap().unwrap() + "\n");
    }
    drop(client_write);
    drop(lines);
    let _ = serving.await;
    write(out, "mcp/wire/requests.jsonl", sent);
    write(out, "mcp/wire/responses.jsonl", answers);
    // `to_result` alone, as `ToolOutput`s convert for any rmcp transport.
    let outputs = [
        ToolOutput::text("ok"),
        ToolOutput::error("bad ✓"),
        ToolOutput { blocks: vec![OutputBlock::Image { mime: "image/jpeg".into(), data: vec![0, 1, 2, 255].into() }, OutputBlock::Text(String::new())], is_error: false },
        ToolOutput::default(),
    ];
    let results: Vec<Json> = outputs.into_iter().map(|o| serde_json::to_value(loa_mcp::toolkit::to_result(o)).unwrap()).collect();
    write(out, "mcp/wire/call-results.jsonl", jsonl(&results));
}

// ---- SURFACES-2: surface resources ----

fn surfaces(out: &Path) {
    let infos = [
        SurfaceInfo { uri: SurfaceUri::new("browser", "tab1").unwrap(), name: "Example".into(), width: 1280, height: 720, mode: SurfaceMode::Pixel, mime: None },
        SurfaceInfo { uri: SurfaceUri::new("files", "report").unwrap(), name: "report \"Q3\" ✓.pdf".into(), width: 0, height: 0, mode: SurfaceMode::Document, mime: Some("application/pdf".into()) },
        SurfaceInfo { uri: SurfaceUri::new("vm", "desk-1").unwrap(), name: "Desk".into(), width: 4294967295, height: 1, mode: SurfaceMode::Pixel, mime: None },
    ];
    let resources: Vec<Json> = infos.iter().map(surface_mcp::resource).collect();
    for (resource, info) in resources.iter().zip(&infos) {
        assert_eq!(surface_mcp::parse_resource(resource).unwrap().as_ref(), Some(info));
    }
    write(out, "surface/hub/resources.jsonl", jsonl(&resources));
}

// ---- UI-SESSION-2: decision forms and their answers ----

fn forms(out: &Path) {
    use form::{FieldValue, Form};
    let text = |s: &str| FieldValue::Text(s.into());
    let cases: Vec<(&str, &str, Vec<(usize, FieldValue)>, Vec<(usize, usize)>)> = vec![
        (
            "typed",
            r#"{"properties":{"b":{"type":"string","default":"main"},"r":{"type":"integer"},"x":{"type":"number"},"f":{"type":"boolean"},"t":{"type":"array","items":{"enum":["a","b"]},"default":["b"]},"n":{"type":["string","null"]}},"required":["b","x","t"]}"#,
            vec![(0, text("dev")), (1, text("5")), (2, text("0.5"))],
            vec![(4, 0)],
        ),
        (
            "defaults",
            r#"{"properties":{"name":{"type":"string","title":"Name","description":"Who","default":"héllo \"w\""},"count":{"type":"integer","default":42},"ratio":{"type":"number","default":2.5},"on":{"type":"boolean","default":true},"pick":{"type":"string","enum":["x","y","z"],"default":"y"},"tags":{"type":"array","items":{"type":"string","enum":["p","q"]}}}}"#,
            vec![],
            vec![],
        ),
        (
            "edited",
            r#"{"properties":{"pick":{"enum":["x","y","z"]},"big":{"type":"integer"},"neg":{"type":"number"},"exp":{"type":"number"},"opt":{"type":"string"},"on":{"type":"boolean"}},"required":["pick"]}"#,
            vec![(0, FieldValue::Choice(Some(2))), (1, text(" 9007199254740993 ")), (2, text("-0.25")), (3, text("1e3")), (4, text("")), (5, FieldValue::Bool(true))],
            vec![],
        ),
    ];
    for (name, schema, sets, toggles) in cases {
        let mut form = Form::parse(schema).unwrap();
        for (i, value) in sets {
            form.set(i, value);
        }
        for (i, option) in toggles {
            form.toggle(i, option);
        }
        let answer = form.submit().unwrap();
        write(out, &format!("ui/session/form-{name}.schema.json"), format!("{schema}\n"));
        write(out, &format!("ui/session/form-{name}.answer.json"), format!("{answer}\n"));
    }
}

// ---- HARNESS: the opencode export ----

fn harness(out: &Path, fixtures: &Path) {
    let sink = MemorySink::new();
    loa_harness::opencode::OpenCodeNative::import(&fixtures.join("opencode/native.json"), &sink).unwrap();
    let dir = tempfile::tempdir().unwrap();
    let file = dir.path().join("out.json");
    loa_harness::opencode::OpenCodeNative::export(&sink.dom(), &file).unwrap();
    write(out, "harness/opencode/native.export.json", std::fs::read(&file).unwrap());
}

/// `verify-token <file>`: verifies a token minted elsewhere (`loa_trust_tests` with `LOA_TRUST_WRITE_TOKEN`: root seed
/// 21 to holder seed 22, session `x` view) with the Rust verifier, and prints `RUST VERIFY OK`.
fn verify_token(path: &Path) {
    use loa_trust::{Challenge, Presented, Request, SessionFacts, Verifier, prove};
    let token = std::fs::read(path).unwrap();
    let (root, holder) = (NodeIdentity::from_secret_bytes(&[21; 32]), NodeIdentity::from_secret_bytes(&[22; 32]));
    let store = GrantStore::with_connection(rusqlite::Connection::open_in_memory().unwrap()).unwrap();
    let challenge = Challenge([7; 32]);
    let proof = prove(&holder, &challenge, &token);
    let grant = Verifier::new(root.public_key(), &store)
        .verify(Presented { token: &token, proof: &proof }, &holder.public_key(), &challenge, NOW)
        .unwrap();
    let x = SessionFacts { id: "x".into(), created_ms: 0, project: None };
    grant.authorize(&Request::session(Action::View, &x), NOW).unwrap();
    assert!(grant.authorize(&Request::session(Action::Drive, &x), NOW).is_err());
    println!("RUST VERIFY OK {}", grant.chain()[0].grant.as_str());
}

#[tokio::main]
async fn main() {
    let mut args = std::env::args().skip(1);
    let first = args.next().expect("output directory, or verify-token <file>");
    if first == "verify-token" {
        return verify_token(Path::new(&args.next().expect("token file")));
    }
    let out = PathBuf::from(first);
    let fixtures = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../crates/loa-harness/fixtures");
    mdns(&out);
    keychain(&out);
    trust(&out);
    projects(&out);
    remote(&out);
    settings(&out);
    mcp(&out).await;
    surfaces(&out);
    forms(&out);
    harness(&out, &fixtures);
}
