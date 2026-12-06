use iced::Size;
use iced_test::Simulator;
use omgui_bus::SessionWriter;
use omgui_contracts::{harness::{AccessLevel, Adapter, Answer, Capabilities, HarnessSession, Prompt, SessionConfig}, tools::{CallCtx, ToolOutput}};
use omgui_core::{CallStatus, DecisionKind, DecisionStatus, Dom, Draft, ElementKind, NodeId, Patch, PatchSink, TurnStatus, Value, answer, attr};
use omgui_harness::testing::ScriptedAdapter;
use omgui_mcp::{HttpHost, Manager, ServerSpec, allow_all, to_output};
use omgui_ui_core::app::{App, Message};
use omgui_ui_session::sessions::{self, StateAccess as _};
use omgui_ui_tools::tools::StateAccess as _;
use omgui_util::error::{Errc, Result, fail};
use serde_json::{Value as Json, json};
use std::sync::Arc;

use crate::app::tests::TestApp;

const USER: &str = "user";

fn omp_app() -> TestApp {
    let mut test = TestApp::test("omp");
    let adapter = test.harness.clone().capabilities(Capabilities::builder().host_tools().build());
    add_omp(&mut test, adapter);
    test
}

fn host_call(test: &mut TestApp, session: &str, name: &str, args: Json) -> ToolOutput {
    let interop = &test.app.tools().interop;
    let config = test.app.services.config.clone();
    let tools = if test.app.sessions().get(session).unwrap().is_delegated() { interop.delegated_tools(config) } else { interop.tools(config) };
    // ScriptedAdapter records tool metadata but strips the runnable closures.
    let tool = tools.into_iter().find(|tool| tool.name == name).unwrap();
    let ctx = CallCtx { session_id: session.to_owned(), harness: Some("omp".into()), ..Default::default() };
    let call = test.runtime.spawn((tool.run)(ctx, args));
    test.until(name, |_| call.is_finished());
    test.runtime.block_on(call).unwrap().unwrap()
}

fn ok(result: ToolOutput) -> String {
    let text = result.joined_text();
    assert!(!result.is_error, "{text}");
    text
}

fn board_call(test: &mut TestApp, session: &str, name: &str, args: Json, unread: usize) -> String {
    let text = ok(host_call(test, session, name, args));
    assert!(text.ends_with(&format!("\n\n{unread} unread")), "{name}: {text}");
    text
}

fn posted(text: &str) -> &str { text.strip_prefix("Posted ").unwrap().split_whitespace().next().unwrap() }

fn writer(app: &App, session: &str) -> Arc<SessionWriter> {
    app.sessions().get(session).unwrap().writer.clone().unwrap()
}

fn start_turn(writer: &SessionWriter) -> NodeId {
    let root = writer.with_dom(|dom| dom.root().unwrap().id);
    writer.commit(Draft::insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "")).unwrap().node
}

fn delegate(test: &mut TestApp, root: &str) -> (String, ScriptedAdapter) {
    let child = ScriptedAdapter::new("omp").capabilities(Capabilities::builder().host_tools().queue_mid_turn().build())
        .with_delegation_access(&[AccessLevel::ReadOnly]);
    add_omp(test, child.clone());
    let args = json!({"harness":"omp", "role":"reviewer", "title":"Design review", "task":"Review the proposal", "request_id":"review"});
    let result = delegate_call(test, root, args);
    assert_eq!(result["status"], "done");
    (result["id"].as_str().unwrap().to_owned(), child)
}

fn add_omp(test: &mut TestApp, adapter: impl Adapter + 'static) {
    let missing = test.app.services.dirs.data.join("no-omp");
    test.app.services.harnesses.add_adapter(Arc::new(adapter), "omp", true, None, Some(missing));
}

fn delegate_call(test: &mut TestApp, root: &str, args: Json) -> Json {
    let writer = writer(&test.app, root);
    let turn = writer.with_dom(|dom| sessions::turns(dom).last().unwrap().id);
    let call = writer.commit(Draft::insert(turn, ElementKind::Call,
        [(attr::TOOL, Value::from("mcp__loa__delegate")), (attr::STATUS, CallStatus::Running.into())], "")).unwrap().node;
    writer.commit(Draft::insert(call, ElementKind::Input, [(attr::FORMAT, "json")], args.to_string())).unwrap();
    let result: Json = serde_json::from_str(&ok(host_call(test, root, "delegate", args))).unwrap();
    writer.commit(Draft::set(call, attr::STATUS, CallStatus::Done)).unwrap();
    result
}

struct RejectedLaunch;

#[async_trait::async_trait]
impl Adapter for RejectedLaunch {
    fn harness(&self) -> &'static str { "omp" }
    fn capabilities(&self) -> Capabilities { Capabilities::builder().host_tools().build() }
    fn delegation_access(&self) -> &'static [AccessLevel] { &[AccessLevel::ReadOnly] }
    async fn start(&self, _: SessionConfig, _: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        fail(Errc::Unsupported, "Test harness declined to launch")
    }
    async fn resume(&self, _: SessionConfig, _: &Dom, _: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        panic!("This test only starts a new delegated session")
    }
}

#[test]
fn a_delegate_that_fails_to_launch_does_not_join_the_board() {
    let mut test = omp_app();
    let root = test.session("jammin");
    add_omp(&mut test, RejectedLaunch);
    let result = delegate_call(&mut test, &root, json!({"harness":"omp", "role":"reviewer", "task":"Review the proposal"}));
    assert_eq!(result["status"], "failed", "{result}");
    assert_eq!(result["text"], "Test harness declined to launch");
    let failed = result["id"].as_str().unwrap();
    let board = test.app.services.boards.load(&root).unwrap();
    assert!(board.member(failed).is_none());
}

fn tile(app: &App) -> Simulator<'_, Message> {
    Simulator::with_size(iced::Settings::default(), Size::new(1000.0, 720.0), crate::shell::tiles::view_kind(app, "jam"))
}

fn tile_click(test: &mut TestApp, label: &str) {
    let messages = {
        let mut ui = tile(&test.app);
        ui.click(label).unwrap();
        ui.into_messages()
    };
    for message in messages { test.send(message); }
}

#[test]
fn jammin_attaches_the_board_and_second_send_keeps_it() {
    let mut test = omp_app();
    let root = test.session("jammin");
    test.until("the Jam chip is visible", |app| {
        let mut ui = Simulator::with_size(iced::Settings::default(), Size::new(1280.0, 800.0), crate::shell::view(app));
        ui.find("Jam").is_ok() && ui.find("no jam").is_err()
    });
    let first = test.harness.seen();
    assert!(first.prompts[0].contains("board_titles"));
    let dom = test.app.services.library.load(&root).unwrap();
    let user = dom.iter().find(|node| node.is_user_message()).unwrap();
    assert_eq!(user.text, "jammin");
    let context = omgui_contracts::harness::message_context(user).unwrap();
    assert!(context.iter().any(|block| block.text().contains("You are the jam lead")));
    let toggle = |test: &mut TestApp, label| {
        let messages = {
            let mut ui = Simulator::with_size(iced::Settings::default(), Size::new(1280.0, 800.0), crate::shell::view(&test.app));
            ui.click(label).unwrap();
            ui.into_messages()
        };
        for message in messages { test.send(message); }
    };
    toggle(&mut test, "Context");
    toggle(&mut test, "Hide context");
    let boards = test.app.services.boards.clone();
    assert_eq!(boards.roots().unwrap(), [root.as_str()]);
    let post = boards.post(&root, USER, None, "Review brief", "This stays on the board.").unwrap();
    test.prompt("jammin");
    let harness = test.harness.clone();
    test.until("the next prompt reached the same session", |_| harness.seen().prompts.len() >= 2);
    let seen = test.harness.seen();
    assert!(seen.prompts[1].contains("Jam board: 1 unread"));
    assert!(seen.prompts[1].contains("Review brief"));
    assert!(!seen.prompts[1].contains("Skim with board_titles"));
    assert_eq!(boards.roots().unwrap(), [root.as_str()]);
    assert_eq!(boards.load(&root).unwrap().post(&post).unwrap().content, "This stays on the board.");
}

#[test]
fn omp_board_tools_respect_private_channels_and_persist_threads_and_unread() {
    let mut test = omp_app();
    let outsider = test.session("No jam for this session");
    let refused = host_call(&mut test, &outsider, "board_titles", json!({}));
    assert!(refused.is_error);
    assert!(refused.joined_text().contains("sending jammin"));
    let root = test.session("jammin");
    let public = board_call(&mut test, &root, "board_post", json!({"title":"Release preview", "content":"Public body marker"}), 0);
    let unseen = board_call(&mut test, &root, "board_post", json!({"title":"Later discussion", "content":"Another public note"}), 0);
    let (child, adapter) = delegate(&mut test, &root);
    let opening = &adapter.seen().prompts[0];
    for fragment in ["Review the proposal", "board_titles", "board_status", "Release preview", "Later discussion"] {
        assert!(opening.contains(fragment), "missing {fragment:?} in {opening:?}");
    }
    assert!(!opening.contains("Public body marker"));
    let board = test.app.services.boards.load(&root).unwrap();
    assert_eq!(board.member(&child).unwrap().label, "reviewer");

    board_call(&mut test, &root, "board_channel", json!({"name":"#planning", "members":[]}), 0);
    let private = board_call(&mut test, &root, "board_post", json!({"title":"Embargoed announcement", "content":"Original embargoed text", "channel":"#planning"}), 0);
    let private = posted(&private);
    let reply = board_call(&mut test, &root, "board_reply", json!({"post_id":private, "content":"Confidential reply marker"}), 0);
    let reply = posted(&reply);
    board_call(&mut test, &root, "board_edit", json!({"id":private, "content":"Revised announcement marker"}), 0);
    board_call(&mut test, &child, "board_status", json!({"text":"Reviewing the release"}), 2);
    let lead_titles = board_call(&mut test, &root, "board_titles", json!({}), 0);
    for fragment in ["@reviewer", "Reviewing the release", "Embargoed announcement", "replies: 1"] {
        assert!(lead_titles.contains(fragment), "{lead_titles}");
    }
    let reviewer_titles = board_call(&mut test, &child, "board_titles", json!({}), 2);
    assert!(reviewer_titles.contains("Release preview"));
    for text in [&lead_titles, &reviewer_titles] {
        for content in ["Public body marker", "Revised announcement marker", "Confidential reply marker"] {
            assert!(!text.contains(content), "titles leaked {content}");
        }
    }
    assert!(!reviewer_titles.contains("Embargoed announcement"));
    assert!(!reviewer_titles.contains("#planning"));
    let filtered = board_call(&mut test, &child, "board_titles", json!({"channel":"#planning"}), 2);
    assert!(!filtered.contains("Embargoed announcement"));
    let public_read = board_call(&mut test, &child, "board_read", json!({"ids":[private, reply, posted(&public)]}), 1);
    assert!(public_read.contains("Public body marker"));
    for hidden in ["#planning", "Embargoed announcement", "Revised announcement marker", "Confidential reply marker"] {
        assert!(!public_read.contains(hidden), "read leaked {hidden}");
    }
    let private_read = board_call(&mut test, &root, "board_read", json!({"ids":[reply]}), 0);
    assert!(private_read.contains("Revised announcement marker"));
    assert!(!private_read.contains("Original embargoed text"));
    assert!(private_read.contains("Confidential reply marker"));

    test.command("jam.open");
    tile_click(&mut test, "planning");
    assert!(tile(&test.app).find("Reply").is_err());
    tile_click(&mut test, "Embargoed announcement");
    assert!(tile(&test.app).find("Reply").is_ok());

    let test = test.reopen();
    let board = test.app.services.boards.load(&root).unwrap();
    let thread = board.post(private).unwrap();
    assert_eq!(thread.content, "Revised announcement marker");
    assert_eq!(thread.replies[0].content, "Confidential reply marker");
    assert_eq!(board.unread(&child).iter().map(|item| item.post.as_str()).collect::<Vec<_>>(), [posted(&unseen)]);
    assert_eq!(board.unread(USER).iter().map(|item| item.post.as_str()).collect::<Vec<_>>(), [posted(&public), posted(&unseen)]);
}

fn status_is(app: &App, root: &str, state: &str) -> bool {
    app.services.boards.load(root).unwrap().member(root).unwrap().state.is_some_and(|actual| actual.as_str() == state)
}

#[test]
fn idle_replies_wake_the_author_and_busy_mentions_wait_for_one_notice() {
    let mut test = omp_app();
    let root = test.session("jammin");
    let first = board_call(&mut test, &root, "board_post", json!({"title":"Initial proposal", "content":"Proposal"}), 0);
    let (child, adapter) = delegate(&mut test, &root);
    let reply = board_call(&mut test, &child, "board_reply", json!({"post_id":posted(&first), "content":"Looks good"}), 1);
    let harness = test.harness.clone();
    test.until("the idle author receives the reply notice", |app| harness.seen().prompts.len() >= 2 && status_is(app, &root, "idle"));
    let seen = test.harness.seen();
    assert_eq!(seen.prompts.len(), 2);
    let reply_notice = &seen.prompts[1];
    assert!(reply_notice.contains(&format!("#main {}/{} @reviewer replied: Initial proposal", posted(&first), posted(&reply))));
    assert!(reply_notice.contains("Jam board: 1 unread"));

    // Drive the harness's actual journal feed, leaving a running turn open between patches.
    let writer = writer(&test.app, &root);
    let turn = start_turn(&writer);
    test.until("the member is working", |app| status_is(app, &root, "working"));

    let boards = test.app.services.boards.clone();
    let one = boards.post(&root, USER, None, "Build finished", "See this, @lead.").unwrap();
    let two = boards.post(&root, USER, None, "Tests passed", "See this too, @lead.").unwrap();
    // A later ping on the same board event stream proves both earlier pings were processed.
    boards.post(&root, USER, None, "Review can start", "@reviewer").unwrap();
    test.until("the idle reviewer receives the later ping", |_| adapter.seen().prompts.iter().any(|text| text.contains("mentioned you: Review can start")));
    assert_eq!(test.harness.seen().prompts.len(), 2);
    assert_eq!(test.harness.seen().interrupts, 0);
    let decision = writer.commit(Draft::insert(turn, ElementKind::Decision,
        [(attr::KIND, Value::from(DecisionKind::Question)), (attr::STATUS, DecisionStatus::Waiting.into()), (attr::TITLE, "Confirm the release".into())], "Proceed?")).unwrap().node;
    writer.commit(Draft::set(turn, attr::STATUS, TurnStatus::Waiting)).unwrap();
    test.until("the member is waiting on input", |app| status_is(app, &root, "waiting on input"));

    writer.commit(Draft::set(decision, attr::STATUS, DecisionStatus::Cancelled)).unwrap();
    writer.commit(Draft::set(turn, attr::STATUS, TurnStatus::Done)).unwrap();
    test.until("the author receives its combined notice and goes idle", |app| harness.seen().prompts.len() >= 3 && status_is(app, &root, "idle"));
    let seen = test.harness.seen();
    assert_eq!(seen.prompts.len(), 3);
    assert!(seen.prompts[2].contains(&format!("#main {one} @user mentioned you: Build finished")));
    assert!(seen.prompts[2].contains(&format!("#main {two} @user mentioned you: Tests passed")));
    assert!(seen.prompts[2].contains("Jam board: 4 unread"));
    assert_eq!(seen.interrupts, 0);
    let close = sessions::close(&mut test.app, &root, false);
    test.run(close);
    test.until("the closed member is done", |app| status_is(app, &root, "done"));
}

fn scoped_graph_member(test: &mut TestApp, root: &str) -> (String, ScriptedAdapter, NodeId) {
    let worker = ScriptedAdapter::new("omp").capabilities(Capabilities::builder().host_tools().build())
        .with_delegation_access(&[AccessLevel::ReadOnly]).with_question();
    let missing = test.app.services.dirs.data.join("no-omp");
    test.app.services.harnesses.add_adapter(Arc::new(worker.clone()), "omp", true, None, Some(missing));
    let dir = &test.app.services.dirs.jams;
    std::fs::create_dir_all(dir).unwrap();
    std::fs::write(dir.join("checks.toml"), r#"
[interface]
outcomes = ['ready']
[[node]]
id = 'worker'
channel = '#notes'
prompt = 'Review the interface.'
outcomes = ['ready']
"#).unwrap();
    std::fs::write(dir.join("scoped.toml"), r#"
[[node]]
id = 'review'
graph = 'checks'
channel = '#contract'
"#).unwrap();
    let waiting = |app: &App| {
        let board = app.services.boards.load(root).ok()?;
        let member = board.by_label("review/worker")?;
        let session = app.sessions().get(&member.id)?;
        let turn = sessions::turns(&session.dom).last()?;
        if turn.str_attr(attr::STATUS) != Some(TurnStatus::Waiting.as_str()) { return None; }
        let decision = session.dom.children_of_kind(turn.id, ElementKind::Decision).next()?;
        Some((member.id.clone(), decision.id))
    };
    test.prompt("jammin scoped");
    test.until("the scoped graph worker is waiting", |app| waiting(app).is_some());
    let (id, decision) = waiting(&test.app).unwrap();
    (id, worker, decision)
}

#[test]
fn unfiltered_titles_include_every_visible_channel_for_scoped_workers() {
    let mut test = omp_app();
    let root = test.session("jammin");
    let (child, _, _) = scoped_graph_member(&mut test, &root);
    let boards = test.app.services.boards.clone();
    boards.post(&root, USER, None, "Whole-jam update", "Shared information").unwrap();
    boards.post(&root, USER, Some("#review/notes"), "Worker notes", "Scoped information").unwrap();
    let contract = board_call(&mut test, &child, "board_post", json!({"title":"Interface contract", "content":"Contract details"}), 2);
    assert!(contract.contains("in #contract."));

    let all = board_call(&mut test, &child, "board_titles", json!({}), 2);
    for title in ["Whole-jam update", "Worker notes", "Interface contract"] { assert!(all.contains(title), "{all}"); }
    let main = board_call(&mut test, &child, "board_titles", json!({"channel":"#main"}), 2);
    assert!(main.contains("Interface contract"), "{main}");
    assert!(!main.contains("Whole-jam update") && !main.contains("Worker notes"), "{main}");
}

#[test]
fn pings_do_not_restart_a_finished_scoped_graph_node() {
    let mut test = omp_app();
    let root = test.session("jammin");
    let (child, worker, decision) = scoped_graph_member(&mut test, &root);
    let boards = test.app.services.boards.clone();
    let lead = test.harness.clone();
    boards.post(&root, USER, None, "Queued during the node turn", "@review/worker @lead").unwrap();
    test.until("the queued ping was processed", |_| lead.seen().prompts.iter().any(|p| p.contains("mentioned you: Queued during the node turn")));
    assert_eq!(worker.seen().prompts.len(), 1);

    ok(host_call(&mut test, &child, "jam_done", json!({"outcome":"ready", "summary":"Interface ready"})));
    let harness = test.app.sessions().get(&child).unwrap().harness.clone().unwrap();
    test.runtime.block_on(harness.answer(decision, Answer { values: vec!["Red".into()], by: "user".into(), reason: None })).unwrap();
    test.until("the run and root notice finish", |app| {
        lead.seen().prompts.iter().any(|p| p.contains("Run scoped finished: ready")) && status_is(app, &root, "idle")
    });

    boards.post(&root, USER, None, "Arrived after completion", "@review/worker @lead").unwrap();
    test.until("the late ping was processed", |_| lead.seen().prompts.iter().any(|p| p.contains("mentioned you: Arrived after completion")));
    let prompts = worker.seen().prompts;
    assert_eq!(prompts.len(), 1, "{prompts:?}");
}

fn mcp_call(test: &mut TestApp, manager: &Manager, name: &'static str, args: Json) -> String {
    let manager = manager.clone();
    let call = test.runtime.spawn(async move { manager.call_tool("loa", name, args.as_object().cloned(), &allow_all).await });
    test.until(name, |_| call.is_finished());
    ok(to_output(test.runtime.block_on(call).unwrap().unwrap()))
}

#[test]
fn claude_uses_its_authenticated_loa_board_tools() {
    let mut test = TestApp::test("claude");
    let server = test.app.tools().interop.server(test.app.services.config.clone());
    let host = test.runtime.block_on(HttpHost::start(vec![("loa".into(), server)])).unwrap();
    test.app.tools_mut().interop.host = Some(Arc::new(host));
    let root = test.session("jammin");
    let configs = test.harness.seen().configs;
    let loa = configs.last().unwrap().mcp_servers.iter().find(|server| server.name == "loa").unwrap();
    let manager = Manager::new(Default::default()).unwrap();
    {
        let _entered = test.runtime.enter();
        manager.add(ServerSpec::new("loa", loa.transport.clone()).unwrap()).unwrap();
    }
    test.until("Claude's loa connection is established", |_| manager.tools("loa", &allow_all).is_ok_and(|tools| !tools.is_empty()));
    test.app.services.boards.post(&root, USER, None, "User handoff", "Read this first.").unwrap();
    let post = mcp_call(&mut test, &manager, "board_post", json!({"title":"Claude handoff", "content":"MCP body marker"}));
    assert!(post.ends_with("\n\n1 unread"), "{post}");
    let id = posted(&post);
    let read = mcp_call(&mut test, &manager, "board_read", json!({"ids":[id]}));
    assert!(read.contains("@lead: Claude handoff"));
    assert!(read.contains("MCP body marker"));
    assert_eq!(test.app.services.boards.load(&root).unwrap().post(id).unwrap().author, root);
}

struct ApprovalTool(ScriptedAdapter, &'static str);
struct ApprovalCall(Arc<dyn PatchSink>, &'static str);

impl PatchSink for ApprovalCall {
    fn commit_at(&self, mut draft: Draft, ts: i64) -> Result<Patch> {
        // ScriptedAdapter's "ask" emits a standalone approval; attach it to a tool call.
        if let Draft::Insert { parent, kind: ElementKind::Decision, .. } = &mut draft {
            *parent = self.0.commit_at(Draft::insert(*parent, ElementKind::Call, [(attr::TOOL, self.1)], ""), ts)?.node;
        }
        self.0.commit_at(draft, ts)
    }
}

#[async_trait::async_trait]
impl Adapter for ApprovalTool {
    fn harness(&self) -> &'static str { self.0.harness() }
    fn capabilities(&self) -> Capabilities { Adapter::capabilities(&self.0) }
    async fn start(&self, config: SessionConfig, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        self.0.start(config, Arc::new(ApprovalCall(sink, self.1))).await
    }
    async fn resume(&self, config: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        self.0.resume(config, dom, Arc::new(ApprovalCall(sink, self.1))).await
    }
}

fn approval_jam(tool: &'static str) -> (TestApp, String) {
    let mut test = omp_app();
    let adapter = test.harness.clone().capabilities(Capabilities::builder().host_tools().build());
    add_omp(&mut test, ApprovalTool(adapter, tool));
    let root = test.session("jammin");
    (test, root)
}

fn raise_approval(test: &TestApp, root: &str) {
    let harness = test.app.sessions().get(root).unwrap().harness.as_ref().unwrap();
    test.runtime.block_on(harness.send(Prompt { text: "ask".into(), ..Default::default() })).unwrap();
}

fn jam_mode(test: &mut TestApp, root: &str, mode: &str) {
    let task = {
        let _entered = test.runtime.enter();
        omgui_ui_session::hooks::jam_permissions(&mut test.app, root, mode)
    };
    test.run(task);
}

fn approval_status(dom: &Dom) -> Option<DecisionStatus> {
    let decision = dom.iter().find(|node| node.kind == ElementKind::Decision)?;
    DecisionStatus::parse(decision.str_attr(attr::STATUS)?)
}

fn expect_waiting(test: &mut TestApp, root: &str) {
    test.until("the approval reaches the UI", |app| approval_status(&app.sessions().get(root).unwrap().dom).is_some());
    assert_eq!(writer(&test.app, root).with_dom(approval_status), Some(DecisionStatus::Waiting));
}

fn expect_allowed_once(test: &mut TestApp, root: &str) {
    test.until("the approval is answered", |app| {
        approval_status(&app.sessions().get(root).unwrap().dom) == Some(DecisionStatus::Answered)
    });
    let session = test.app.sessions().get(root).unwrap();
    let decision = session.dom.iter().find(|node| node.kind == ElementKind::Decision).unwrap();
    assert_eq!(decision.attr(attr::ANSWER), Some(&Value::List(vec![answer::ALLOW_ONCE.into()])));
}

#[test]
fn raising_jam_permissions_sweeps_a_waiting_delegate_approval() {
    let (mut test, root) = approval_jam("delegate");
    raise_approval(&test, &root);
    expect_waiting(&mut test, &root);
    jam_mode(&mut test, &root, "tools");
    expect_allowed_once(&mut test, &root);
}

#[test]
fn agent_modes_auto_answer_new_app_tool_approvals() {
    for (mode, tool) in [("tools", "delegate"), ("full", "mcp__loa__delegate")] {
        let (mut test, root) = approval_jam(tool);
        jam_mode(&mut test, &root, mode);
        raise_approval(&test, &root);
        expect_allowed_once(&mut test, &root);
    }
}

#[test]
fn jam_permissions_never_answer_a_harness_tool_approval() {
    for mode in ["ask", "tools", "full"] {
        let (mut test, root) = approval_jam("bash");
        jam_mode(&mut test, &root, mode);
        raise_approval(&test, &root);
        expect_waiting(&mut test, &root);
        jam_mode(&mut test, &root, "full");
        assert_eq!(writer(&test.app, &root).with_dom(approval_status), Some(DecisionStatus::Waiting));
    }
}

#[test]
fn jam_permissions_persist_and_seed_new_boards_without_changing_old_ones() {
    let mut test = omp_app();
    let first = test.session("jammin");
    let second = test.session("jammin");
    jam_mode(&mut test, &first, "tools");
    let mut test = test.reopen();
    let third = test.session("jammin");
    let boards = &test.app.services.boards;
    assert_eq!(boards.load(&first).unwrap().permissions.as_deref(), Some("tools"));
    assert_eq!(boards.load(&second).unwrap().permissions.as_deref(), Some("ask"));
    assert_eq!(boards.load(&third).unwrap().permissions.as_deref(), Some("tools"));
}
