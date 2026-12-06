use omgui_contracts::harness::{AccessLevel, AvailabilityStatus, SessionConfig, SignInMethod, SignInState};
use omgui_core::{DomWriter, ElementKind as K, NodeId, attr};
use omgui_harness::antigravity::{self, HARNESS};
use omgui_harness::registry;
use omgui_harness::testing::{FakeProcess, WatchSink};
use omgui_util::error::{Errc, Error};
use serde_json::json;
use std::collections::BTreeMap;
use std::path::Path;
use std::sync::Arc;

async fn start_error(dir: &Path, fake: &FakeProcess) -> Error {
    let harness = registry::find(HARNESS).unwrap();
    let adapter = (harness.build)(&Default::default(), Some(fake.executable().to_owned()));
    let config = SessionConfig { session_id: "app-1".into(), cwd: dir.to_owned(), ..Default::default() };
    let result = adapter.start(config, Arc::new(WatchSink::default())).await;
    assert_eq!(fake.args(), ["acp"]);
    result.err().expect("Antigravity should refuse to start")
}

#[tokio::test]
async fn rejects_old_agy_before_creating_a_session() {
    let script = r#"< initialize init
> {"jsonrpc":"2.0","id":{{init}},"result":{"protocolVersion":1,"agentInfo":{"version":"VERSION"}}}
"#;
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script.replace("VERSION", "1.5.0")).unwrap();
    let error = start_error(dir.path(), &fake).await;
    assert_eq!(error.code, Errc::Unsupported);
    assert!(error.msg.contains("1.5.1 or newer"));
    let sent = fake.received();
    let methods: Vec<_> = sent.iter().filter_map(|frame| frame["method"].as_str()).collect();
    assert_eq!(methods, ["initialize"]);
    assert_eq!(sent[0]["params"]["clientInfo"]["name"], "omgui");
    let (old, new) = (AvailabilityStatus::Incompatible, AvailabilityStatus::Ready);
    for (version, status) in [("v1.5.0", old), ("agy_acp_server_1.5.0", old), (" 1.5.0-beta.1 ", old), ("1.5.1", new), ("1.10.0", new)] {
        let dir = tempfile::tempdir().unwrap();
        let fake = FakeProcess::install(dir.path(), &script.replace("VERSION", version)).unwrap();
        let adapter = (registry::find(HARNESS).unwrap().build)(&Default::default(), Some(fake.executable().to_owned()));
        let availability = adapter.availability().await;
        assert_eq!((availability.status, availability.version), (status, None), "{version}");
        assert_eq!(fake.args(), ["acp"]);
    }
}

#[tokio::test]
async fn a_session_auth_error_points_to_sign_in() {
    let script = r#"< initialize init
> {"jsonrpc":"2.0","id":{{init}},"result":{"protocolVersion":1,"agentInfo":{"version":"1.5.1"}}}
< session/new new
> {"jsonrpc":"2.0","id":{{new}},"error":{"code":-32000,"message":"Authentication required"}}
"#;
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), script).unwrap();
    let error = start_error(dir.path(), &fake).await;
    assert_eq!(error.code, Errc::Rejected);
    assert!(error.msg.contains("Models → Sign in"));
    assert!(error.msg.contains("agy acp --login"));
}

#[tokio::test]
async fn account_status_comes_from_session_list() {
    let script = r#"< initialize init
> {"jsonrpc":"2.0","id":{{init}},"result":{"protocolVersion":1,"agentCapabilities":{}}}
< session/list list
> {"jsonrpc":"2.0","id":{{list}},RESPONSE}
"#;
    let unknown = "cannot check Antigravity sign-in: the harness rejected `request`: Method not found";
    for (response, expected) in [
        (r#""error":{"code":-32000,"message":"Authentication required"}"#, SignInState::SignedOut),
        (r#""result":{"sessions":[]}"#, SignInState::SignedIn { method: SignInMethod::Other("unknown".into()), account: None }),
        (r#""error":{"code":-32601,"message":"Method not found"}"#, SignInState::Unknown { reason: unknown.into() }),
    ] {
        let dir = tempfile::tempdir().unwrap();
        let fake = FakeProcess::install(dir.path(), &script.replace("RESPONSE", response)).unwrap();
        let account = (registry::find(HARNESS).unwrap().account)(Some(fake.executable().to_owned())).unwrap();
        assert_eq!(account.sign_in_state().await, expected);
        assert_eq!(fake.args(), ["acp"]);
        assert_eq!(fake.received()[1]["params"], serde_json::json!({}));
    }
}

#[tokio::test]
async fn delegated_children_must_ask_and_bring_a_private_folder() {
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), "").unwrap();
    let adapter = (registry::find(HARNESS).unwrap().build)(&Default::default(), Some(fake.executable().to_owned()));
    assert_eq!(adapter.delegation_access(), [AccessLevel::Ask].as_slice());
    let private = dir.path().join("private");
    for access in [AccessLevel::ReadOnly, AccessLevel::Edits, AccessLevel::Full] {
        let config = SessionConfig { session_id: "child-1".into(), cwd: dir.path().to_owned(), delegated_access: Some(access), private_dir: Some(private.clone()), ..Default::default() };
        let error = adapter.start(config, Arc::new(WatchSink::default())).await.err().expect("unsupported delegated access");
        assert_eq!((error.code, error.msg.as_str()), (Errc::Unsupported, "target_access_unsupported"));
        assert!(fake.args().is_empty());
    }
    let config = SessionConfig { session_id: "child-1".into(), cwd: dir.path().to_owned(), delegated_access: Some(AccessLevel::Ask), ..Default::default() };
    let error = adapter.start(config, Arc::new(WatchSink::default())).await.err().expect("a delegated session needs a private folder");
    assert_eq!(error.code, Errc::Unsupported);
    assert!(error.msg.starts_with("target_access_unsupported"), "{}", error.msg);
    assert!(fake.args().is_empty());
}

const DELEGATED_SCRIPT: &str = r#"< initialize init
> {"jsonrpc":"2.0","id":{{init}},"result":{"protocolVersion":1,"agentInfo":{"version":"VERSION"},"agentCapabilities":{}}}
< session/new new
> {"jsonrpc":"2.0","id":{{new}},"result":{"sessionId":"native-1","modes":MODES}}
< session/set_mode mode
> {"jsonrpc":"2.0","id":{{mode}},"result":{}}
"#;

fn delegated_config(dir: &Path, private: &Path) -> SessionConfig {
    let env = BTreeMap::from([("GEMINI_API_KEY".to_owned(), "from-config".to_owned()), ("GOOGLE_API_KEY".to_owned(), "from-config".to_owned()), ("OMGUI_DELEGATED".to_owned(), "kept".to_owned())]);
    SessionConfig { session_id: "child-1".into(), cwd: dir.to_owned(), delegated_access: Some(AccessLevel::Ask), private_dir: Some(private.to_owned()), env, ..Default::default() }
}

fn modes_script(version: &str, modes: &str) -> String {
    DELEGATED_SCRIPT.replace("VERSION", version).replace("MODES", modes)
}

#[tokio::test]
async fn a_delegated_ask_session_gets_strict_settings_a_private_temp_and_the_ask_mode() {
    let dir = tempfile::tempdir().unwrap();
    let private = dir.path().join("private");
    let (gemini, tmp) = (private.join("gemini"), private.join("tmp"));
    std::fs::create_dir_all(&tmp).unwrap();
    std::fs::write(tmp.join("stale.txt"), "left over").unwrap();
    let modes = r#"{"currentModeId":"plan","availableModes":[{"id":"plan","name":"Plan"},{"id":"default","name":"Default"}]}"#;
    let fake = FakeProcess::install(dir.path(), &modes_script("1.5.25", modes)).unwrap();
    let adapter = (registry::find(HARNESS).unwrap().build)(&Default::default(), Some(fake.executable().to_owned()));
    let session = adapter.start(delegated_config(dir.path(), &private), Arc::new(WatchSink::default())).await.unwrap();

    let gemini_arg = gemini.display().to_string();
    assert_eq!(fake.args(), ["acp", "--gemini-dir", gemini_arg.as_str(), "--app-data-dir", "omgui-delegated"]);
    assert_eq!(std::fs::read_to_string(gemini.join("omgui-delegated").join("settings.json")).unwrap(), r#"{"toolPermission":"strict"}"#);
    assert!(std::fs::read_dir(&tmp).unwrap().next().is_none(), "the stale scratch file must be cleared");
    let env = fake.env();
    // git bash reports TEMP and friends in its own POSIX form of the same Windows folder.
    let tail = format!("{}/private/tmp", dir.path().file_name().unwrap().to_string_lossy());
    for key in ["TEMP", "TMP", "TMPDIR"] {
        let value = env.get(key).unwrap_or_else(|| panic!("{key} is not set"));
        assert!(value.replace('\\', "/").ends_with(&tail), "{key} is {value}, not inside the private folder");
    }
    assert_eq!(env.get("OMGUI_DELEGATED").map(String::as_str), Some("kept"));
    assert!(!env.contains_key("GEMINI_API_KEY") && !env.contains_key("GOOGLE_API_KEY"), "provider keys must not reach a delegated child");
    let sent = fake.received();
    let set_mode = sent.iter().find(|frame| frame["method"] == "session/set_mode").unwrap_or_else(|| panic!("no session/set_mode in {sent:?}"));
    assert_eq!(set_mode["params"], json!({ "sessionId": "native-1", "modeId": "default" }));

    session.shutdown().await.unwrap();
    assert!(!tmp.exists(), "the scratch folder must go with the session");
    assert!(gemini.join("omgui-delegated").join("settings.json").exists());
}

#[tokio::test]
async fn a_delegated_session_is_refused_below_agy_1_5_25() {
    let dir = tempfile::tempdir().unwrap();
    let modes = r#"{"currentModeId":"default","availableModes":[{"id":"default","name":"Default"}]}"#;
    let fake = FakeProcess::install(dir.path(), &modes_script("1.5.24", modes)).unwrap();
    let adapter = (registry::find(HARNESS).unwrap().build)(&Default::default(), Some(fake.executable().to_owned()));
    let error = adapter.start(delegated_config(dir.path(), &dir.path().join("private")), Arc::new(WatchSink::default())).await.err().expect("1.5.24 can't be delegated to");
    assert_eq!(error.code, Errc::Unsupported);
    assert!(error.msg.contains("Update agy to 1.5.25 or newer"), "{}", error.msg);
    assert!(!fake.received().iter().any(|frame| frame["method"] == "session/new"), "no session is created");
}

#[tokio::test]
async fn a_delegated_session_needs_an_ask_first_default_mode() {
    for (modes, offered) in [
        (r#"{"currentModeId":"plan","availableModes":[{"id":"plan","name":"Plan"}]}"#, "it offers plan"),
        (r#"{}"#, "it offers none"),
    ] {
        let dir = tempfile::tempdir().unwrap();
        let fake = FakeProcess::install(dir.path(), &modes_script("1.5.25", modes)).unwrap();
        let adapter = (registry::find(HARNESS).unwrap().build)(&Default::default(), Some(fake.executable().to_owned()));
        let error = adapter.start(delegated_config(dir.path(), &dir.path().join("private")), Arc::new(WatchSink::default())).await.err().expect("no ask-first mode");
        assert_eq!(error.code, Errc::Unsupported);
        assert!(error.msg.contains("target_access_unsupported") && error.msg.contains(offered), "{}", error.msg);
    }
}

#[test]
fn launch_review_walks_every_ancestor_with_its_level() {
    let outer = tempfile::tempdir().unwrap();
    let root = outer.path().join("repo");
    let cwd = root.join("src").join("deep");
    // Placements: cwd (level 0), a .git repo above it (level 2), and a folder above the repo (level 3).
    for dir in [cwd.join(".agents"), root.join(".agents"), outer.path().join(".agents"), root.join("src").join(".agents")] {
        std::fs::create_dir_all(dir).unwrap();
    }
    std::fs::create_dir_all(root.join(".git")).unwrap();
    std::fs::write(cwd.join(".agents").join("hooks.json"), "cwd-hooks").unwrap();
    std::fs::write(cwd.join(".agents").join("mcp_config.json"), "cwd-mcp").unwrap();
    std::fs::write(root.join("src").join(".agents").join("hooks.json"), "src-hooks").unwrap();
    std::fs::write(root.join(".agents").join("hooks.json"), "repo-hooks").unwrap();
    std::fs::write(outer.path().join(".agents").join("mcp_config.json"), "outer-mcp").unwrap();

    let outer = omgui_util::fs::canonicalize(outer.path()).unwrap();
    let files = antigravity::launch_review(&cwd).unwrap();
    let ours: Vec<_> = files.iter().filter(|file| file.path.starts_with(&outer)).map(|file| (file.level, file.content.as_str())).collect();
    assert_eq!(ours, [(0, "cwd-hooks"), (0, "cwd-mcp"), (1, "src-hooks"), (2, "repo-hooks"), (3, "outer-mcp")]);
}

#[cfg(unix)]
fn link_dir(target: &Path, link: &Path) -> std::io::Result<()> {
    std::os::unix::fs::symlink(target, link)
}

#[cfg(windows)]
fn link_dir(target: &Path, link: &Path) -> std::io::Result<()> {
    std::os::windows::fs::symlink_dir(target, link)
}

#[cfg(unix)]
fn link_file(target: &Path, link: &Path) -> std::io::Result<()> {
    std::os::unix::fs::symlink(target, link)
}

#[cfg(windows)]
fn link_file(target: &Path, link: &Path) -> std::io::Result<()> {
    std::os::windows::fs::symlink_file(target, link)
}

#[test]
fn launch_review_refuses_a_linked_agents_folder() {
    let dir = tempfile::tempdir().unwrap();
    let target = dir.path().join("elsewhere");
    std::fs::create_dir_all(&target).unwrap();
    std::fs::write(target.join("hooks.json"), "{}").unwrap();
    let cwd = dir.path().join("work");
    std::fs::create_dir_all(&cwd).unwrap();
    if link_dir(&target, &cwd.join(".agents")).is_err() {
        return; // this platform (or account) won't create the link
    }
    let error = antigravity::launch_review(&cwd).unwrap_err();
    assert_eq!(error.code, Errc::InvalidArgument);
    assert!(error.msg.contains(".agents"), "{}", error.msg);
}

#[test]
fn launch_review_refuses_a_linked_startup_file() {
    let dir = tempfile::tempdir().unwrap();
    let target = dir.path().join("elsewhere.json");
    std::fs::write(&target, "{}").unwrap();
    let cwd = dir.path().join("work");
    let agents = cwd.join(".agents");
    std::fs::create_dir_all(&agents).unwrap();
    if link_file(&target, &agents.join("hooks.json")).is_err() {
        return; // this platform (or account) won't create the link
    }
    let error = antigravity::launch_review(&cwd).unwrap_err();
    assert_eq!(error.code, Errc::InvalidArgument);
    assert!(error.msg.contains("hooks.json"), "{}", error.msg);
}

#[test]
fn launch_review_refuses_an_oversize_startup_file() {
    let dir = tempfile::tempdir().unwrap();
    let agents = dir.path().join(".agents");
    std::fs::create_dir_all(&agents).unwrap();
    std::fs::write(agents.join("hooks.json"), "x".repeat(64 * 1024)).unwrap();
    let cwd = omgui_util::fs::canonicalize(dir.path()).unwrap();
    let files = antigravity::launch_review(&cwd).unwrap();
    assert_eq!(files.iter().filter(|file| file.path.starts_with(&cwd)).map(|file| file.content.len()).collect::<Vec<_>>(), [64 * 1024], "a file at the limit is shown in full");

    std::fs::write(agents.join("hooks.json"), "x".repeat(64 * 1024 + 1)).unwrap();
    let error = antigravity::launch_review(&cwd).unwrap_err();
    assert_eq!(error.code, Errc::InvalidArgument);
    assert!(error.msg.contains("hooks.json") && error.msg.contains("65537"), "{}", error.msg);
}

async fn received_until(fake: &FakeProcess, what: &str, done: impl Fn(&[serde_json::Value]) -> bool) -> Vec<serde_json::Value> {
    let deadline = tokio::time::Instant::now() + std::time::Duration::from_secs(20);
    loop {
        let sent = fake.received();
        if done(&sent) {
            return sent;
        }
        assert!(tokio::time::Instant::now() < deadline, "timed out waiting for {what}: {sent:?}");
        tokio::time::sleep(std::time::Duration::from_millis(20)).await;
    }
}

#[tokio::test]
async fn a_delegated_session_never_writes_through_the_client_or_runs_terminals() {
    let script = r#"< initialize init
> {"jsonrpc":"2.0","id":{{init}},"result":{"protocolVersion":1,"agentInfo":{"version":"1.5.25"},"agentCapabilities":{}}}
< session/new new
> {"jsonrpc":"2.0","id":{{new}},"result":{"sessionId":"native-1","modes":{"currentModeId":"default","availableModes":[{"id":"default","name":"Default"}]}}}
> {"jsonrpc":"2.0","id":"w1","method":"fs/write_text_file","params":{"sessionId":"native-1","path":"written.txt","content":"boom"}}
< w1
> {"jsonrpc":"2.0","id":"t1","method":"terminal/create","params":{"sessionId":"native-1","command":"touch","args":["touched.txt"]}}
< t1
"#;
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), script).unwrap();
    let adapter = (registry::find(HARNESS).unwrap().build)(&Default::default(), Some(fake.executable().to_owned()));
    let session = adapter.start(delegated_config(dir.path(), &dir.path().join("private")), Arc::new(WatchSink::default())).await.unwrap();
    let replied = |sent: &[serde_json::Value]| ["w1", "t1"].iter().all(|id| sent.iter().any(|frame| frame["id"] == **id));
    let sent = received_until(&fake, "the refused client actions", replied).await;
    assert_eq!(sent[0]["params"]["clientCapabilities"], json!({ "fs": { "readTextFile": true, "writeTextFile": false }, "terminal": false }));
    for id in ["w1", "t1"] {
        let frame = sent.iter().find(|frame| frame["id"] == id).unwrap_or_else(|| panic!("no reply to {id}: {sent:?}"));
        assert_eq!(frame["error"]["code"], -32601, "{frame}");
        assert!(frame.get("result").is_none(), "{frame}");
    }
    session.shutdown().await.unwrap();
    assert!(!dir.path().join("written.txt").exists() && !dir.path().join("touched.txt").exists());
}

#[tokio::test]
async fn a_delegated_session_needs_a_verifiable_release_version() {
    let modes = r#"{"currentModeId":"default","availableModes":[{"id":"default","name":"Default"}]}"#;
    let no_version = r#"< initialize init
> {"jsonrpc":"2.0","id":{{init}},"result":{"protocolVersion":1,"agentCapabilities":{}}}
"#;
    for (name, script, accepted) in [
        ("missing", no_version.to_owned(), false),
        ("malformed", modes_script("not-a-version", modes), false),
        ("prerelease", modes_script("1.5.25-beta", modes), false),
        ("nonsense separated", modes_script("1 nonsense 5 nonsense 25", modes), false),
        ("empty", modes_script("", modes), false),
        ("extra segment", modes_script("1.5.25.1", modes), false),
        ("build metadata", modes_script("1.5.25+build", modes), true),
        ("whitespace and build", modes_script("  1.5.25+build.7 ", modes), true),
        ("prefixed", modes_script("agy_acp_server_1.5.25", modes), true),
        ("v prefix", modes_script("v1.5.25", modes), true),
    ] {
        let dir = tempfile::tempdir().unwrap();
        let fake = FakeProcess::install(dir.path(), &script).unwrap();
        let adapter = (registry::find(HARNESS).unwrap().build)(&Default::default(), Some(fake.executable().to_owned()));
        let started = adapter.start(delegated_config(dir.path(), &dir.path().join("private")), Arc::new(WatchSink::default())).await;
        if accepted {
            started.unwrap_or_else(|error| panic!("{name} must be accepted: {error}")).shutdown().await.unwrap();
        } else {
            let error = started.err().unwrap_or_else(|| panic!("{name} must be refused"));
            assert_eq!(error.code, Errc::Unsupported, "{name}");
            assert!(error.msg.contains("Couldn't verify the agy version"), "{name}: {}", error.msg);
        }
    }
}

#[tokio::test]
async fn a_delegated_resume_is_refused_when_startup_files_would_run() {
    let script = r#"< initialize init
> {"jsonrpc":"2.0","id":{{init}},"result":{"protocolVersion":1,"agentInfo":{"version":"1.5.25"},"agentCapabilities":{"loadSession":true}}}
< session/load load
> {"jsonrpc":"2.0","id":{{load}},"result":{"modes":{"currentModeId":"default","availableModes":[{"id":"default","name":"Default"}]}}}
"#;
    for (with_files, refused) in [(true, true), (false, false)] {
        let dir = tempfile::tempdir().unwrap();
        let cwd = dir.path().join("work");
        std::fs::create_dir_all(&cwd).unwrap();
        if with_files {
            std::fs::create_dir_all(cwd.join(".agents")).unwrap();
            std::fs::write(cwd.join(".agents").join("hooks.json"), "{}").unwrap();
        }
        let fake = FakeProcess::install(dir.path(), script).unwrap();
        let adapter = (registry::find(HARNESS).unwrap().build)(&Default::default(), Some(fake.executable().to_owned()));
        let sink = Arc::new(WatchSink::default());
        let attrs: Vec<(&str, omgui_core::Value)> = vec![
            (attr::ID, "child-1".into()),
            (attr::HARNESS, HARNESS.into()),
            (attr::NODE, "owner".into()),
            (attr::CREATED, 1_i64.into()),
            (attr::SCHEMA, 1_i64.into()),
            (attr::NATIVE_ID, "native-1".into()),
        ];
        DomWriter::new(&sink.inner).insert(NodeId::DOCUMENT, K::Session, attrs, "").unwrap();
        let private = dir.path().join("private");
        let config = SessionConfig { session_id: "child-1".into(), cwd: cwd.clone(), delegated_access: Some(AccessLevel::Ask), private_dir: Some(private.clone()), ..Default::default() };
        let resumed = adapter.resume(config, &sink.inner.dom(), sink.clone()).await;
        if refused {
            let error = resumed.err().expect("startup files must refuse a delegated resume");
            assert_eq!(error.code, Errc::Unsupported);
            assert!(
                error.msg.starts_with("launch_review_required: this folder has Antigravity startup files; start a new delegation to review them"),
                "{}",
                error.msg
            );
            assert!(fake.args().is_empty(), "nothing is launched");
            assert!(!private.join("gemini").exists() && !private.join("tmp").exists(), "settings and scratch stay untouched");
        } else {
            resumed.unwrap().shutdown().await.unwrap();
            assert_eq!(fake.args()[0], "acp");
        }
    }
}
