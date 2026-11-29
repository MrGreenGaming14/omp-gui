//! MCP subcommands: the Rust `loa_mcp` client (`Manager`) and server (`ToolSetMcp`, on stdio and behind
//! rmcp's streamable HTTP service), a scripted server that only knows one protocol version, and
//! `mcp-capture`, which records the wire traffic of all of them as goldens.
//!
//!   mcp-serve-stdio [dir]          ToolSetMcp on stdin/stdout; with `dir`, the lines each side sent go to
//!                                  `dir/client.jsonl` and `dir/server.jsonl`
//!   mcp-serve-http <log>           ToolSetMcp over streamable HTTP; prints the URL, serves until stdin closes;
//!                                  POST and DELETE exchanges go to `<log>` (JSON lines)
//!   mcp-log-server <log> <version> scripted stdio server answering `initialize` with `<version>`; logs each line read
//!   mcp-client <spec json>         Manager against a server; prints the tools and an `echo` call as one JSON line
//!   mcp-capture <dir>              writes the handshake goldens

use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use async_trait::async_trait;
use axum::body::Body;
use axum::extract::{Request, State};
use axum::middleware::Next;
use axum::response::Response;
use loa_contracts::harness::HostToolSpec;
use loa_contracts::tools::{CallCtx, DynTool, ToolAnnotations, ToolOutput, ToolSet};
use loa_mcp::{AllowAll, Manager, Options, ServerSpec, Status, ToolSetMcp};
use rmcp::transport::streamable_http_server::session::local::LocalSessionManager;
use rmcp::transport::streamable_http_server::{StreamableHttpServerConfig, StreamableHttpService};
use serde_json::{Value as Json, json};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};

/// The one tool every Rust server here serves.
struct Echo;

#[async_trait]
impl DynTool for Echo {
    fn spec(&self) -> HostToolSpec {
        HostToolSpec {
            name: "echo".into(),
            description: "Says the text back".into(),
            input_schema: r#"{"type":"object","properties":{"text":{"type":"string"}},"required":["text"]}"#.into(),
        }
    }
    fn annotations(&self) -> ToolAnnotations { ToolAnnotations { title: Some("Echo".into()), read_only: true, destructive: false } }
    async fn call(&self, _: &CallCtx, args: Json) -> Result<ToolOutput, String> {
        Ok(ToolOutput::text(args["text"].as_str().unwrap_or_default()))
    }
}

fn server() -> ToolSetMcp {
    let mut tools = ToolSet::new();
    tools.add(Arc::new(Echo));
    ToolSetMcp::new(tools, "interop").with_instructions("Say things back.")
}

pub fn run(command: &str, args: &[String]) {
    let a = |i: usize| args.get(i).map(String::as_str).unwrap_or_else(|| panic!("{command}: missing argument {i}"));
    let rt = tokio::runtime::Runtime::new().unwrap();
    match command {
        "mcp-serve-stdio" => rt.block_on(serve_stdio(args.first().map(PathBuf::from))),
        "mcp-serve-http" => rt.block_on(serve_http(PathBuf::from(a(0)))),
        "mcp-log-server" => rt.block_on(log_server(Path::new(a(0)), a(1))),
        "mcp-client" => println!("{}", rt.block_on(client(serde_json::from_str(a(0)).unwrap()))),
        "mcp-capture" => rt.block_on(capture(Path::new(a(0)))),
        _ => panic!("unknown command {command}"),
    }
}

fn append(path: &Path, line: &str) {
    use std::io::Write;
    let mut file = std::fs::OpenOptions::new().create(true).append(true).open(path).unwrap();
    file.write_all(format!("{line}\n").as_bytes()).unwrap();
}

/// Copies lines from `from` to `to`, logging each to `log`.
async fn tee(from: impl tokio::io::AsyncRead + Unpin, mut to: impl tokio::io::AsyncWrite + Unpin, log: Option<PathBuf>) {
    let mut lines = BufReader::new(from).lines();
    while let Ok(Some(line)) = lines.next_line().await {
        if let Some(log) = &log {
            append(log, &line);
        }
        if to.write_all(format!("{line}\n").as_bytes()).await.is_err() || to.flush().await.is_err() {
            break;
        }
    }
}

async fn serve_stdio(dir: Option<PathBuf>) {
    let (ours, theirs) = tokio::io::duplex(1 << 20);
    let (server_read, server_write) = tokio::io::split(theirs);
    let (our_read, our_write) = tokio::io::split(ours);
    let serving = tokio::spawn(server().serve(server_read, server_write));
    let inbound = tokio::spawn(tee(tokio::io::stdin(), our_write, dir.as_ref().map(|d| d.join("client.jsonl"))));
    tee(our_read, tokio::io::stdout(), dir.as_ref().map(|d| d.join("server.jsonl"))).await;
    inbound.abort();
    let _ = serving.await;
}

type Log = Arc<Mutex<PathBuf>>;

fn headers_json(headers: &http::HeaderMap, skip: &[&str]) -> Json {
    let mut out: Vec<(String, String)> = headers
        .iter()
        .filter(|(name, _)| !skip.contains(&name.as_str()))
        .map(|(name, value)| {
            let value = if name == "mcp-session-id" { "<session>".to_owned() } else { value.to_str().unwrap_or("?").to_owned() };
            (name.as_str().to_owned(), value)
        })
        .collect();
    out.sort();
    Json::Array(out.into_iter().map(|(name, value)| json!([name, value])).collect())
}

/// Records each POST and DELETE exchange; the GET event stream passes through unrecorded.
async fn record(State(log): State<Log>, request: Request, next: Next) -> Response {
    let (parts, body) = request.into_parts();
    let bytes = axum::body::to_bytes(body, usize::MAX).await.unwrap();
    let method = parts.method.clone();
    let mut entry = json!({
        "method": method.as_str(),
        "headers": headers_json(&parts.headers, &["host", "content-length"]),
        "body": String::from_utf8_lossy(&bytes),
    });
    let response = next.run(Request::from_parts(parts, Body::from(bytes))).await;
    if method == http::Method::GET {
        return response;
    }
    let (parts, body) = response.into_parts();
    let bytes = axum::body::to_bytes(body, usize::MAX).await.unwrap();
    entry["status"] = json!(parts.status.as_u16());
    entry["response_headers"] = headers_json(&parts.headers, &["date", "content-length"]);
    entry["response"] = json!(String::from_utf8_lossy(&bytes));
    append(&log.lock().unwrap(), &entry.to_string());
    Response::from_parts(parts, Body::from(bytes))
}

/// Serves until `stop` resolves; returns the URL through `ready`.
async fn http_server(log: PathBuf, ready: tokio::sync::oneshot::Sender<String>, stop: impl Future<Output = ()> + Send + 'static) {
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let url = format!("http://{}/mcp", listener.local_addr().unwrap());
    let mcp = StreamableHttpService::new(|| Ok(server()), Arc::new(LocalSessionManager::default()), StreamableHttpServerConfig::default());
    let app = axum::Router::new().nest_service("/mcp", mcp).layer(axum::middleware::from_fn_with_state(Arc::new(Mutex::new(log)), record));
    ready.send(url).unwrap();
    axum::serve(listener, app).with_graceful_shutdown(stop).await.unwrap();
}

async fn serve_http(log: PathBuf) {
    let (ready, url) = tokio::sync::oneshot::channel();
    let stop = async {
        let mut sink = Vec::new();
        let _ = tokio::io::AsyncReadExt::read_to_end(&mut tokio::io::stdin(), &mut sink).await;
    };
    let serving = tokio::spawn(http_server(log, ready, stop));
    println!("{}", url.await.unwrap());
    let _ = serving.await;
}

/// A server from before 2025-11-25: answers `initialize` with `version`, whatever was asked.
async fn log_server(log: &Path, version: &str) {
    let mut lines = BufReader::new(tokio::io::stdin()).lines();
    let mut out = tokio::io::stdout();
    while let Ok(Some(line)) = lines.next_line().await {
        append(log, &line);
        let Ok(message) = serde_json::from_str::<Json>(&line) else { continue };
        let (Some(id), Some(method)) = (message.get("id"), message["method"].as_str()) else { continue };
        let answer = match method {
            "initialize" => json!({"result": {
                "protocolVersion": version,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "old", "version": "1"},
            }}),
            "ping" => json!({"result": {}}),
            "tools/list" => json!({"result": {"tools": [{
                "name": "echo",
                "description": "Says the text back",
                "inputSchema": {"type": "object", "properties": {"text": {"type": "string"}}},
            }]}}),
            "tools/call" => json!({"result": {
                "content": [{"type": "text", "text": message["params"]["arguments"]["text"].as_str().unwrap_or_default()}],
                "isError": false,
            }}),
            _ => json!({"error": {"code": -32601, "message": "Method not found"}}),
        };
        let mut reply = json!({"jsonrpc": "2.0", "id": id});
        reply.as_object_mut().unwrap().extend(answer.as_object().unwrap().clone());
        out.write_all(format!("{reply}\n").as_bytes()).await.unwrap();
        out.flush().await.unwrap();
    }
}

/// The Rust app's client against `spec`: start, list, call `echo`, shut down.
async fn client(spec: ServerSpec) -> Json {
    let manager = Manager::new(Options { connect_timeout: Duration::from_secs(20), ..Options::default() }).unwrap();
    let name = spec.name.clone();
    manager.add(spec).unwrap();
    manager.start(&name).unwrap();
    let mut watch = manager.watch(&name).unwrap();
    let status = tokio::time::timeout(Duration::from_secs(20), watch.wait_for(|s| !matches!(s, Status::Starting | Status::Stopped)))
        .await
        .expect("no status in time")
        .unwrap()
        .clone();
    if status != Status::Running {
        manager.shutdown().await;
        return json!({"status": format!("{status:?}")});
    }
    let tools: Vec<String> = manager.tools(&name, &AllowAll).unwrap().iter().map(|t| t.name.to_string()).collect();
    let arguments = json!({"text": "hi"}).as_object().cloned();
    let call = manager.call_tool(&name, "echo", arguments, &AllowAll).await.map(|r| serde_json::to_value(r).unwrap());
    manager.shutdown().await;
    json!({"tools": tools, "call": call.unwrap_or_else(|e| json!(e.to_string()))})
}

/// What a fresh `ToolSetMcp` on stdio answers to `session`, one message at a time; every request gets one line.
async fn negotiate(session: &[Json]) -> Vec<String> {
    let (client, server_end) = tokio::io::duplex(1 << 20);
    let (server_read, server_write) = tokio::io::split(server_end);
    let serving = tokio::spawn(server().serve(server_read, server_write));
    let (client_read, mut client_write) = tokio::io::split(client);
    let mut lines = BufReader::new(client_read).lines();
    let mut answers = Vec::new();
    for message in session {
        client_write.write_all(format!("{message}\n").as_bytes()).await.unwrap();
        if message.get("id").is_some() {
            let answer = tokio::time::timeout(Duration::from_secs(5), lines.next_line()).await.expect("no answer");
            answers.push(answer.unwrap().unwrap());
        }
    }
    drop(client_write);
    drop(lines);
    serving.abort();
    answers
}

/// The sessions whose answers `negotiate.responses.jsonl` holds: `initialize` naming each known version and an
/// unknown newer and older one, `server/discover`, requests that open the 2026-07-28 inline lifecycle or are refused
/// before any lifecycle, and requests inside an `initialize` session and an inline one.
pub fn negotiation_sessions() -> Vec<Vec<Json>> {
    let init = |id: i64, version: &str| {
        json!({"jsonrpc":"2.0","id":id,"method":"initialize","params":{"protocolVersion":version,"capabilities":{},"clientInfo":{"name":"golden","version":"0"}}})
    };
    let meta = |version: &str| {
        json!({"io.modelcontextprotocol/protocolVersion":version,"io.modelcontextprotocol/clientInfo":{"name":"golden","version":"0"},"io.modelcontextprotocol/clientCapabilities":{}})
    };
    let request = |id: i64, method: &str, params: Json| json!({"jsonrpc":"2.0","id":id,"method":method,"params":params});
    let call = |id: i64, meta: Json| request(id, "tools/call", json!({"_meta":meta,"name":"echo","arguments":{"text":"hi"}}));
    let mut sessions: Vec<Vec<Json>> =
        ["2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25", "2026-07-28", "2099-01-01", "2020-01-01"].iter().map(|v| vec![init(0, v)]).collect();
    sessions.push(vec![request(0, "server/discover", json!({"_meta":meta("2026-07-28")})), request(1, "tools/list", json!({"_meta":meta("2026-07-28")}))]);
    sessions.push(vec![call(0, meta("2026-07-28"))]);
    sessions.push(vec![
        request(0, "tools/list", json!({"_meta":meta("2099-01-01")})),
        request(1, "tools/list", json!({})),
        request(2, "tools/list", json!({"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}})),
        request(3, "tools/list", json!({"_meta":{"io.modelcontextprotocol/protocolVersion":20260728,"io.modelcontextprotocol/clientCapabilities":"all"}})),
        json!({"jsonrpc":"2.0","id":4,"method":"ping"}),
        init(5, "2025-06-18"),
    ]);
    sessions.push(vec![
        init(0, "2025-06-18"),
        json!({"jsonrpc":"2.0","method":"notifications/initialized"}),
        json!({"jsonrpc":"2.0","id":1,"method":"ping"}),
        request(2, "tools/list", json!({})),
        request(3, "tools/list", json!({"_meta":meta("2026-07-28")})),
        request(4, "tools/list", json!({"_meta":meta("2099-01-01")})),
        request(5, "tools/list", json!({"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}})),
        request(6, "foo/bar", json!({})),
        call(7, json!({"progressToken":0})),
        call(8, meta("2026-07-28")),
        init(9, "2026-07-28"),
    ]);
    sessions.push(vec![
        request(0, "tools/list", json!({"_meta":meta("2026-07-28")})),
        request(1, "ping", json!({"_meta":meta("2026-07-28")})),
        json!({"jsonrpc":"2.0","id":2,"method":"ping"}),
        call(3, meta("2025-06-18")),
        request(4, "tools/list", json!({})),
        request(5, "foo/bar", json!({"_meta":meta("2026-07-28")})),
    ]);
    sessions
}

fn self_exe() -> String { std::env::current_exe().unwrap().to_string_lossy().into_owned() }

fn stdio_spec(args: &[&str]) -> ServerSpec {
    serde_json::from_value(json!({"name": "golden", "type": "stdio", "command": self_exe(), "args": args})).unwrap()
}

async fn capture(out: &Path) {
    std::fs::create_dir_all(out).unwrap();
    let scratch = tempfile::tempdir().unwrap();
    let dir = scratch.path();

    // The Rust client against the Rust server on stdio.
    let rust = dir.join("rust");
    std::fs::create_dir_all(&rust).unwrap();
    let result = client(stdio_spec(&["mcp-serve-stdio", rust.to_str().unwrap()])).await;
    assert!(result.get("call").is_some(), "{result}");
    std::fs::copy(rust.join("client.jsonl"), out.join("stdio.client.jsonl")).unwrap();
    std::fs::copy(rust.join("server.jsonl"), out.join("stdio.server.jsonl")).unwrap();

    // The Rust client against servers that answer `initialize` with one fixed version.
    for version in ["2025-06-18", "2025-11-25", "2026-07-28"] {
        let log = dir.join(format!("{version}.jsonl"));
        let result = client(stdio_spec(&["mcp-log-server", log.to_str().unwrap(), version])).await;
        assert!(result.get("call").is_some(), "{result}");
        std::fs::copy(&log, out.join(format!("client-{version}.jsonl"))).unwrap();
    }

    // The Rust client against the Rust server over streamable HTTP.
    let log = dir.join("http.jsonl");
    let (ready, url) = tokio::sync::oneshot::channel();
    let (stop, stopped) = tokio::sync::oneshot::channel::<()>();
    let serving = tokio::spawn(http_server(log.clone(), ready, async move {
        let _ = stopped.await;
    }));
    let url = url.await.unwrap();
    let spec: ServerSpec = serde_json::from_value(json!({"name": "golden", "type": "http", "url": url})).unwrap();
    let result = client(spec).await;
    assert!(result.get("call").is_some(), "{result}");
    let _ = stop.send(());
    let _ = serving.await;
    std::fs::copy(&log, out.join("http.jsonl")).unwrap();

    // How the Rust server answers each session; an empty line ends a session in both files.
    let (mut sent, mut answers) = (String::new(), String::new());
    for session in negotiation_sessions() {
        for answer in negotiate(&session).await {
            answers += &(answer + "\n");
        }
        for message in session {
            sent += &(message.to_string() + "\n");
        }
        sent += "\n";
        answers += "\n";
    }
    std::fs::write(out.join("negotiate.requests.jsonl"), sent).unwrap();
    std::fs::write(out.join("negotiate.responses.jsonl"), answers).unwrap();
}
