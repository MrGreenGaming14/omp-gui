use super::*;
use omgui_trust::{GrantId, PublicKey, Scope};
use crate::runtime::test_host::{install_local, response, with_workspace};
use serde_json::json;

#[tokio::test]
async fn tool_edits_are_atomic_and_visible_in_the_next_snapshot() {
    with_workspace(async |dir| {
        let tool = json!({"server": "", "tool": omgui_sandbox::TOOL});
        let enabled = async || {
            let view = response(tools_snapshot(dir.into(), String::new(), None).await);
            let app = view["groups"].as_array().unwrap().iter().find(|group| group["key"] == "app").unwrap();
            let row = app["tools"].as_array().unwrap().iter().find(|row| row["name"] == omgui_sandbox::TOOL).unwrap();
            row["enabled"].as_bool().unwrap()
        };
        let batch = json!([tool, {"server": "", "tool": ""}]);
        let error = tools_set_enabled(dir.into(), String::new(), batch.to_string(), false).await.unwrap_err();
        assert_eq!(error.status, NapiStatus::InvalidArg);
        assert!(enabled().await, "the valid prefix of a rejected batch must not be applied");

        for expected in [false, true] {
            tools_set_enabled(dir.into(), String::new(), json!([tool]).to_string(), expected).await.unwrap();
            assert_eq!(enabled().await, expected);
        }
    }).await;
}

#[tokio::test]
async fn previewing_an_mcp_server_neither_registers_it_nor_reserves_its_name() {
    with_workspace(async |dir| {
        let form = json!({"name": "docs", "http": true, "url": "https://docs.invalid/mcp", "command": ""});
        for _ in 0..2 {
            let preview = response(tools_add_server(dir.into(), form.to_string(), false).await);
            assert_eq!(preview, json!({}));
        }
        let view = response(tools_snapshot(dir.into(), String::new(), None).await);
        assert!(view["serversError"].is_null());
        assert!(!view["servers"].as_array().unwrap().iter().any(|server| server["name"] == "docs"));
    }).await;
}

#[tokio::test]
async fn stale_server_actions_and_imports_cannot_register_servers() {
    with_workspace(async |dir| {
        install_local(dir, &omgui_trust::NodeIdentity::generate().unwrap()).await;
        let error = tools_server_action(dir.into(), "docs".into(), "stop".into()).await.unwrap_err();
        assert!(error.reason.starts_with("docs:"));
        let error = tools_import_scan(dir.into(), "removed".into()).await.unwrap_err();
        assert_eq!(error.reason, "Project not found");
        let error = tools_import_submit(dir.into(), 1, vec![0]).await.unwrap_err();
        assert_eq!(error.reason, "Scan for servers again");
        let view = response(tools_snapshot(dir.into(), String::new(), None).await);
        assert!(!view["servers"].as_array().unwrap().iter().any(|server| server["name"] == "docs"));
    }).await;
}

#[tokio::test]
async fn rejected_host_edits_leave_no_host_or_trust_question() {
    with_workspace(async |dir| {
        install_local(dir, &omgui_trust::NodeIdentity::generate().unwrap()).await;
        let form = json!({"alias":"build", "hostname":"build.invalid", "user":"", "port":"65536"});
        let rejected = response(tools_add_host(dir.into(), form.to_string()).await);
        assert_eq!(rejected["errors"]["port"], BAD_PORT);
        let limits = json!({"readOnly":false, "commands":true, "autoApprove":false, "allowedPaths":["/srv", "/srv"]});
        let error = tools_save_limits(dir.into(), "build".into(), limits.to_string()).await.unwrap_err();
        assert_eq!(error.reason, "path is already allowed");
        let error = tools_remove_host(dir.into(), "build".into()).await.unwrap_err();
        assert_eq!(error.reason, "build isn't a Remote host");
        assert_eq!(response(tools_audit(dir.into(), "build".into()).await), json!([]));
        assert_eq!(response(tools_host_prompts(dir.into()).await), json!([]));
        let error = tools_answer_host_prompt(dir.into(), "1".into(), "Trust".into()).await.unwrap_err();
        assert_eq!(error.reason, "This host question is no longer waiting");

        crate::shutdown(dir.into()).await.unwrap();
        let error = tools_import_ssh_hosts(dir.into()).await.unwrap_err();
        assert_eq!(error.reason, "The desktop workspace has shut down");
    }).await;
}

#[tokio::test]
async fn cancelled_marketplace_plans_cannot_be_run() {
    with_workspace(async |dir| {
        install_local(dir, &omgui_trust::NodeIdentity::generate().unwrap()).await;
        let error = tools_plugins(dir.into(), OMP.into(), "removed".into(), true).await.unwrap_err();
        assert_eq!(error.reason, "Project not found");
        let error = tools_plugin_details(dir.into(), OMP.into(), String::new(), "review@team".into(), None).await.unwrap_err();
        assert_eq!(error.reason, "Refresh the plugins and try again");

        let action = json!({"harness":OMP, "kind":"addMarketplace", "target":"owner/catalog"});
        let plan = response(tools_plugin_preview(dir.into(), String::new(), action.to_string()).await);
        assert!(plan["command"].as_str().unwrap().contains("plugin marketplace add"));
        let id = u32::try_from(plan["id"].as_u64().unwrap()).unwrap();
        tools_plugin_cancel(dir.into(), id).await.unwrap();
        // Fail before reaching the external runner if cancellation regresses.
        let runtime = Lease::acquire(dir.into()).await.unwrap().tools();
        assert!(!runtime.preview.locked().contains_key(&u64::from(id)));
        let error = tools_plugin_run(dir.into(), id).await.unwrap_err();
        assert_eq!(error.reason, "Plan the plugin action again");
    }).await;
}

#[test]
fn transports_hide_arguments_and_credentials() {
    let stdio = McpTransport::Stdio { command: "/usr/bin/npx".into(), args: vec!["--token".into(), "secret".into()], env: BTreeMap::from([("KEY".into(), "secret".into())]) };
    assert_eq!(transport_label(&stdio), "npx");
    let http = McpTransport::Http { url: "https://user:pass@mcp.example.com/v1/mcp?token=secret#x".into(), headers: BTreeMap::new() };
    assert_eq!(transport_label(&http), "https://mcp.example.com/v1/mcp");
    let bare = McpTransport::Http { url: "http://localhost:8080".into(), headers: BTreeMap::new() };
    assert_eq!(transport_label(&bare), "http://localhost:8080");
}

fn host_form(alias: &str, hostname: &str, user: &str, port: &str) -> HostForm {
    HostForm { alias: alias.into(), hostname: hostname.into(), user: user.into(), port: port.into() }
}

#[test]
fn new_hosts_start_read_only_and_reject_bad_fields() {
    let (alias, host) = host_entry(&host_form(" build ", "build.internal", "", "2222"), &BTreeMap::new()).unwrap();
    assert_eq!(alias, "build");
    assert_eq!((host.port, host.read_only, host.commands, host.auto_approve), (Some(2222), true, false, false));
    let existing = BTreeMap::from([("build".to_owned(), host)]);
    let errors = host_entry(&host_form("build", "", "a b", "0"), &existing).unwrap_err();
    assert_eq!(errors["alias"], "a host with this alias already exists");
    assert_eq!(errors["hostname"], EMPTY);
    assert_eq!(errors["user"], WHITESPACE);
    assert_eq!(errors["port"], BAD_PORT);
    assert!(host_entry(&host_form("x", "-oProxyCommand=evil", "", ""), &BTreeMap::new()).unwrap_err().contains_key("hostname"));
}

#[test]
fn remote_host_edits_only_persist_absolute_paths_without_parent_segments() {
    let dir = tempfile::tempdir().unwrap();
    let (alias, mut host) = host_entry(&host_form("build", "build.internal", "", ""), &BTreeMap::new()).unwrap();
    host.allowed_paths = vec!["/srv".into()];
    check_paths(&host.allowed_paths).unwrap();
    crate::preferences::edit_app_config(dir.path(), |config| {
        config.remote_hosts.insert(alias.clone(), host);
    }).unwrap();
    for path in ["srv", "~/work", "/srv/../foo"] {
        let paths = vec![path.to_owned()];
        check_paths(&paths).unwrap();
        let error = crate::preferences::edit_app_config(dir.path(), |config| {
            config.remote_hosts.get_mut(&alias).unwrap().allowed_paths = paths;
        }).unwrap_err();
        assert!(error.reason.contains("remote_hosts.build.allowed_paths"), "{error}");
        assert_eq!(load_config(dir.path()).unwrap().remote_hosts[&alias].allowed_paths, ["/srv"]);
    }
}

#[test]
fn allowed_path_requests_are_bounded_clean_and_unique() {
    let paths: Vec<_> = (0..=MAX_PATHS).map(|i| format!("/srv/{i}")).collect();
    assert!(check_paths(&paths[..MAX_PATHS]).is_ok());
    assert!(check_paths(&paths).is_err());
    assert!(check_paths(&["/".repeat(1025)]).is_err());
    for path in ["", " /srv", "/srv ", "/srv\nwork"] {
        assert!(check_paths(&[path.into()]).is_err());
    }
    assert_eq!(check_paths(&["/srv".into(), "/srv".into()]), Err("path is already allowed"));
}

#[test]
fn reserved_and_duplicate_server_names_are_refused() {
    let form = |name: &str| ServerForm { name: name.into(), http: false, command: "npx server".into(), url: String::new() };
    let existing = [ServerSpec { name: "git".into(), enabled: true, transport: omgui_mcp::parse_command("git-mcp").unwrap() }];
    for name in ["git", "remote", "omp"] {
        assert_eq!(server_spec(&form(name), &existing).unwrap_err()["name"], "a server with this name already exists");
    }
    let spec = server_spec(&form("files"), &existing).unwrap();
    assert!(matches!(spec.transport, McpTransport::Stdio { ref command, .. } if command == "npx"));
    let http = ServerForm { name: "web".into(), http: true, command: String::new(), url: "ftp://host".into() };
    assert!(server_spec(&http, &existing).unwrap_err().contains_key("url"));
}

#[test]
fn toggles_record_disabled_tools_per_project() {
    let mut config = Config::default();
    let ids = |pairs: &[(&str, &str)]| pairs.iter().map(|(server, tool)| ToolId { server: (*server).into(), tool: (*tool).into() }).collect();
    set_tools(&mut config, "web".into(), ids(&[("", "bash"), ("git", "push")]), false);
    let settings = config.project_tools("web");
    assert!(settings.disabled_tools.contains("bash"));
    assert!(!settings.mcp_tool_enabled("git", "push"));
    set_tools(&mut config, "web".into(), ids(&[("git", "push")]), true);
    assert!(config.project_tools("web").disabled_mcp_tools.is_empty());
    assert!(config.project_tools("").disabled_tools.is_empty());
}

fn record(holder: u8, scopes: Vec<Scope>, until_ms: Option<i64>, revoked_ms: Option<i64>) -> IssuedRecord {
    IssuedRecord {
        id: GrantId(format!("g{holder}")), holder: PublicKey([holder; 32]), scopes: Some(scopes), ttl_ms: 0, reshare: false,
        until_ms, parent: None, created_ms: 0, revoked_ms,
    }
}

fn server(name: &str, tools: &[&str]) -> ServerRow {
    ServerRow {
        name: name.into(), transport: String::new(), status: "running", error: None, hosted: false, surface: false, note: None,
        tools: tools.iter().map(|tool| ToolRow { name: (*tool).into(), description: String::new(), enabled: true, details: Vec::new() }).collect(),
    }
}

#[test]
fn host_cards_show_only_host_key_questions_and_offer_only_trust_or_reject() {
    use omgui_remote::{Action, ApprovalRequest, HostKeyChange, HostKeyPrompt};

    let host = PromptView {
        id: 7,
        prompt: Prompt::HostKey(HostKeyPrompt {
            host: "build".into(), hostname: "build.internal".into(), port: 2222,
            key_type: "ssh-ed25519".into(), fingerprint: "SHA256:\u{202e}abc".into(), change: HostKeyChange::New,
        }),
    };
    let approval = PromptView {
        id: 8,
        prompt: Prompt::Approval(ApprovalRequest {
            session_id: "s".into(), host: "build".into(), action: Action::Command, target: "ls".into(), detail: String::new(),
        }),
    };
    let cards = host_prompt_cards(vec![host, approval]);
    assert_eq!(cards.len(), 1, "a tool approval must stay in its session's decision card");
    let card = &cards[0];
    assert_eq!(card.id, 7);
    assert_eq!(card.title, "Trust the host key of build?");
    assert_eq!(card.options, ["Trust", "Reject"]);
    assert!(card.body.contains("[build.internal]:2222"));
    assert!(card.body.contains("SHA256:abc"));
    assert!(!card.body.contains('\u{202e}'), "a bidi override must not reach the card");
    assert!(card.body.contains("No key is on file"));
}

#[test]
fn peers_see_only_tools_their_live_grants_cover() {
    let drive = Scope::new(Resource::Session { id: "s".into() }, [Right::Drive]).unwrap();
    let read_build = Scope::new(Resource::Ssh { host: "build".into() }, [Right::Read]).unwrap();
    let issued = [
        record(1, vec![drive.clone(), read_build], None, None),
        record(2, vec![drive.clone()], Some(5), None),
        record(3, vec![drive], None, Some(1)),
    ];
    let servers = [server(omgui_remote::SERVER_NAME, &[omgui_remote::REMOTE_BASH, omgui_remote::REMOTE_FILE]), server("git", &["status"])];
    let hosts = BTreeMap::from([("build".to_owned(), RemoteHost {
        host: "build".into(), user: None, port: None, proxy_jump: None, allowed_paths: Vec::new(), read_only: true, commands: false, auto_approve: false,
    })]);
    let peers = peers(&issued, &servers, &hosts, 10);
    assert_eq!(peers.len(), 1, "expired and revoked grants don't count");
    assert!(peers[0].builtin);
    assert_eq!(peers[0].name, PublicKey([1; 32]).fmt_short());
    assert_eq!(peers[0].tools, [
        (omgui_remote::SERVER_NAME.to_owned(), omgui_remote::REMOTE_FILE.to_owned()),
        ("git".to_owned(), "status".to_owned()),
    ]);
}
