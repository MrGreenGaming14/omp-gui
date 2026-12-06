use axum::extract::{Path as UrlPath, State};
use axum::response::sse::{Event as SseEvent, Sse};
use axum::routing::{get, post};
use axum::{Json, Router};
use omgui_contracts::harness::{Adapter, Answer, AvailabilityStatus, Prompt, SessionConfig};
use omgui_core::{ElementKind as K, MemorySink, answer, attr};
use omgui_harness::opencode::OpenCodeAdapter;
use serde_json::{Value, json};
use std::convert::Infallible;
use std::sync::{Arc, Mutex};
use tokio::sync::mpsc;

#[derive(Clone)]
struct Fake {
    events: Arc<Mutex<Option<mpsc::Receiver<String>>>>,
    requests: mpsc::UnboundedSender<(String, Value)>,
}

async fn serve(fake: Fake) -> (String, tokio::task::JoinHandle<()>) {
    async fn events(State(fake): State<Fake>) -> Sse<impl futures::Stream<Item = Result<SseEvent, Infallible>>> {
        let rx = fake.events.lock().unwrap().take().unwrap();
        Sse::new(futures::stream::unfold(rx, |mut rx| async move { rx.recv().await.map(|data| (Ok(SseEvent::default().data(data)), rx)) }))
    }
    async fn record(UrlPath(path): UrlPath<String>, State(fake): State<Fake>, body: Option<Json<Value>>) -> Json<Value> {
        fake.requests.send((path, body.map_or(Value::Null, |b| b.0))).unwrap();
        Json(json!({"id":"ses_1", "time":{"created":100}, "directory":"/work"}))
    }
    let providers = json!({"providers": [
        {"id": "anthropic", "models": {"claude-haiku": {"id": "claude-haiku", "name": "Claude Haiku"}}},
        {"id": "openai", "models": {"gpt-mini": {"id": "gpt-mini"}}}
    ]});
    let router = Router::new()
        .route("/global/health", get(|| async { Json(json!({"healthy": true, "version": "1.4.2"})) }))
        .route("/config/providers", get(move || async move { Json(providers) }))
        .route("/event", get(events))
        .route("/{*path}", post(record))
        .with_state(fake);
    let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
    let addr = listener.local_addr().unwrap();
    (format!("http://{addr}"), tokio::spawn(async move { axum::serve(listener, router).await.unwrap() }))
}

#[tokio::test]
async fn a_session_prompts_answers_and_aborts_against_a_fake_server() {
    let closed = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap().local_addr().unwrap();
    let down = OpenCodeAdapter::new(format!("http://{closed}")).availability().await;
    assert_eq!(down.status, AvailabilityStatus::Unreachable);
    assert!(down.detail.unwrap().contains("opencode serve"));

    let (events_tx, events_rx) = mpsc::channel(16);
    let (requests_tx, mut requests) = mpsc::unbounded_channel();
    let (base, server) = serve(Fake { events: Arc::new(Mutex::new(Some(events_rx))), requests: requests_tx }).await;
    let adapter = OpenCodeAdapter::new(base);
    let up = adapter.availability().await;
    assert_eq!(up.version.as_deref(), Some("1.4.2"), "{up:?}");
    let sink = Arc::new(MemorySink::new());
    let config = SessionConfig {
        session_id: "app_1".into(), cwd: "/work".into(), model: Some("p/m".into()),
        context: Some("Session instructions".into()),
        mcp_servers: vec![omgui_contracts::harness::McpServerSpec {
            name: "loa".into(),
            transport: omgui_contracts::harness::McpTransport::Http {
                url: "http://127.0.0.1:9/loa".into(),
                headers: [("Authorization".to_owned(), "Bearer loa-token".to_owned())].into(),
            },
        }],
        ..SessionConfig::default()
    };
    let session = adapter.start(config, sink.clone()).await.unwrap();
    assert_eq!(requests.recv().await.unwrap().0, "session");
    assert_eq!(requests.recv().await.unwrap(), ("mcp".into(), json!({
        "name": "loa",
        "config": {"type": "remote", "url": "http://127.0.0.1:9/loa", "headers": {"Authorization": "Bearer loa-token"}},
    })));
    let models: Vec<String> = session.models().await.unwrap().into_iter().map(|m| format!("{} {}", m.id, m.name)).collect();
    assert_eq!(models, ["anthropic/claude-haiku Claude Haiku", "openai/gpt-mini gpt-mini"]);

    session.send(Prompt { text: "hello".into(), by: "me".into(),
        context: vec![omgui_contracts::harness::ContextBlock::Instruction { instruction: "Turn instructions".into() },
            omgui_contracts::harness::ContextBlock::Note("Board data".into())],
        attachments: vec![omgui_contracts::harness::Attachment { path: std::env::temp_dir().join("private-image.png"), mime: Some("image/png".into()) }],
        ..Prompt::default() }).await.unwrap();
    let (path, sent) = requests.recv().await.unwrap();
    assert_eq!(path, "session/ses_1/prompt_async");
    assert_eq!((&sent["parts"][0]["text"], &sent["model"]), (&json!("hello"), &json!({"providerID":"p", "modelID":"m"})));
    assert_eq!(sent["system"], "Session instructions\n\nTurn instructions");
    assert_eq!(sent["parts"].as_array().unwrap().len(), 3);
    assert_eq!((&sent["parts"][2]["text"], &sent["parts"][2]["synthetic"]), (&json!("Board data"), &json!(true)));
    let user = sent["messageID"].as_str().unwrap().to_owned();
    let mut echoed = sent["parts"][1].clone();
    assert!(echoed["url"].as_str().unwrap().starts_with("file:"));
    echoed["id"] = json!("prt_file");
    echoed["messageID"] = json!(user);
    echoed["sessionID"] = json!("ses_1");
    let events = [
        json!({"type":"message.updated","properties":{"sessionID":"ses_1","info":{"id":user,"sessionID":"ses_1","role":"user","time":{"created":101}}}}),
        json!({"type":"message.part.updated","properties":{"sessionID":"ses_1","part":echoed}}),
        json!({"type":"message.part.updated","properties":{"sessionID":"ses_1","part":{"id":"prt_u","sessionID":"ses_1","messageID":user,"type":"text","text":"hello"}}}),
        json!({"type":"message.updated","properties":{"sessionID":"ses_1","info":{"id":"msg_a","sessionID":"ses_1","role":"assistant","parentID":user,"providerID":"p","modelID":"m","time":{"created":101}}}}),
        json!({"type":"message.part.updated","properties":{"sessionID":"ses_1","part":{"id":"prt_a","sessionID":"ses_1","messageID":"msg_a","type":"text","text":"answer"}}}),
        json!({"type":"message.part.updated","properties":{"sessionID":"ses_1","part":{
            "id":"prt_tool","messageID":"msg_a","type":"tool","callID":"call_1","tool":"read",
            "state":{"status":"completed","input":{},"output":"public result","attachments":[{"type":"file","url":"file:///private-tool-image"}]}}}}),
        json!({"type":"permission.asked","properties":{"id":"perm_1","sessionID":"ses_1","permission":"bash","patterns":["*"]}}),
    ];
    for event in events {
        events_tx.send(event.to_string()).await.unwrap();
    }
    let decision = loop {
        if let Some(id) = sink.with_dom(|dom| dom.iter().find(|n| n.kind == K::Decision).map(|n| n.id)) {
            break id;
        }
        tokio::task::yield_now().await;
    };
    let opts = |id| sink.with_dom(|dom| dom.iter().find(|n| n.id == id).unwrap().attr(attr::OPTIONS).unwrap().str_items().map(str::to_owned).collect::<Vec<_>>());
    assert_eq!(opts(decision), [answer::ALLOW_ONCE, answer::DENY]);
    session.answer(decision, Answer { values: vec![answer::ALLOW_ONCE.into()], by: "me".into(), ..Answer::default() }).await.unwrap();
    assert_eq!(requests.recv().await.unwrap(), ("permission/perm_1/reply".into(), json!({"reply":"once"})));
    events_tx.send(json!({"type":"permission.asked","properties":{"id":"perm_2","sessionID":"ses_1","permission":"bash","patterns":["*"],"always":["*"]}}).to_string()).await.unwrap();
    let decision2 = loop {
        if let Some(id) = sink.with_dom(|dom| dom.iter().find(|n| n.kind == K::Decision && n.id != decision).map(|n| n.id)) {
            break id;
        }
        tokio::task::yield_now().await;
    };
    assert_eq!(opts(decision2), [answer::ALLOW_ONCE, answer::ALLOW_SESSION, answer::DENY]);
    session.answer(decision2, Answer { values: vec![answer::ALLOW_SESSION.into()], by: "me".into(), ..Answer::default() }).await.unwrap();
    assert_eq!(requests.recv().await.unwrap(), ("permission/perm_2/reply".into(), json!({"reply":"always"})));
    events_tx.send(json!({"type":"session.idle","properties":{"sessionID":"ses_1"}}).to_string()).await.unwrap();
    session.wait_idle().await.unwrap();
    let dom = sink.dom();
    let file = dom.iter().find(|n| n.str_attr("x-part") == Some("prt_file")).unwrap();
    assert_eq!(file.text, omgui_contracts::session::FILE_PART_PLACEHOLDER);
    let native: Value = serde_json::from_str(file.str_attr("x-omgui-host-opencode-file").unwrap()).unwrap();
    assert_eq!(native["url"], echoed["url"]);
    assert!(file.attrs.iter().all(|(key, v)| !format!("{v:?}").contains("private-image") || omgui_core::schema::is_host_only_attr(key)));
    let record = dom.iter().find(|n| n.kind == K::Ext && n.str_attr(attr::TYPE) == Some("message")).unwrap();
    assert_eq!(serde_json::from_str::<Value>(&record.text).unwrap()["parentID"], user.as_str());
    assert_eq!(omgui_contracts::session::shared_text(record.kind, &record.attrs, &record.text), "{}");
    let call = dom.iter().find(|n| n.kind == K::Call).unwrap();
    assert!(call.str_attr("x-oc").unwrap().contains("private-tool-image"));
    for (node, field) in [(call, "x-oc"), (file, "x-part"), (record, "x-message")] {
        assert!(node.attr(field).is_some());
        assert!(!omgui_core::schema::is_shared_field(node.kind, field, true));
    }
    assert!(dom.iter().any(|n| omgui_contracts::session::shared_text(n.kind, &n.attrs, &n.text) == "public result"));
    let turn = dom.iter().find(|n| n.kind == K::Turn).unwrap();
    assert_eq!((turn.str_attr(attr::ID), turn.str_attr(attr::STATUS)), (Some(user.as_str()), Some("done")));
    let texts: Vec<_> = dom.children_of_kind(turn.id, K::Message).map(|n| (n.str_attr(attr::ID).unwrap(), n.text.as_str())).collect();
    assert_eq!(texts, [("prt_u", "hello"), ("prt_a", "answer")], "the sent prompt binds to its native part");

    session.send(Prompt { text: "again".into(), ..Prompt::default() }).await.unwrap();
    assert_eq!(requests.recv().await.unwrap().0, "session/ses_1/prompt_async");
    session.interrupt().await.unwrap();
    assert_eq!(requests.recv().await.unwrap().0, "session/ses_1/abort");
    assert_eq!(sink.dom().iter().filter(|n| n.kind == K::Turn).last().unwrap().str_attr(attr::STATUS), Some("cancelled"));
    session.shutdown().await.unwrap();
    server.abort();
}
