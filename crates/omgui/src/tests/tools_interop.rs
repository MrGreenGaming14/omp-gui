//! Full-app tests of the tools feature's interop (`omgui_ui_tools::tools::interop`).

use omgui_ui_session::sessions::StateAccess as _;
use omgui_ui_tools::tools::StateAccess as _;
use omgui_ui_session::sessions::delegation::{DelegatedSend, Delivery};
use std::collections::VecDeque;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use omgui_bus::{SessionId, SessionWriter};
use omgui_contracts::harness::AccessLevel;
use omgui_core::{CallStatus, Dom, Draft, ElementKind, JobStatus, NodeId, PatchSink, Role, TurnStatus, Value, attr};
use serde_json::{Value as Json, json};
use omgui_contracts::harness::{Prompt, SessionConfig};
use omgui_contracts::tools::CallCtx;
use omgui_util::LockExt;
use tokio::sync::{mpsc, oneshot, watch};

use omgui_ui_core::app::{App, Message};
use omgui_ui_session::sessions::{self, Change};
use omgui_ui_tools::tools::interop::*;
use omgui_contracts::harness::{Adapter, Answer, Capabilities, HarnessSession, LaunchReviewFile, McpTransport};
use omgui_harness::testing::ScriptedAdapter;

fn call(writer: &SessionWriter, args: &Json) -> NodeId {
    let root = writer.with_dom(|dom| dom.root().unwrap().id);
    let turn = writer.commit(Draft::insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "")).unwrap().node;
    let call = writer.commit(Draft::insert(turn, ElementKind::Call, [(attr::TOOL, Value::from("mcp__loa__delegate")), (attr::STATUS, CallStatus::Running.into())], "")).unwrap().node;
    writer.commit(Draft::insert(call, ElementKind::Input, [(attr::FORMAT, "json")], args.to_string())).unwrap();
    call
}

fn request(session: &str, operation: Operation) -> (Message, oneshot::Receiver<Reply>) {
    let (reply, recv) = oneshot::channel();
    let request = Request { session: session.to_owned(), operation, reply: Arc::new(Mutex::new(Some(reply))), retries: 0 };
    (Message::from(omgui_ui_tools::tools::Msg::Interop(request)), recv)
}

/// Registers a scripted omp adapter pinned to a missing executable, so tool discovery never launches
/// the real `omp` on PATH (CI installs one; a slow start outlasts `TestApp::run`'s 10 s wait).
fn add_omp(app: &mut App, adapter: ScriptedAdapter) {
    let missing = app.services.dirs.data.join("no-omp");
    app.services.harnesses.add_adapter(Arc::new(adapter), "omp", true, None, Some(missing));
}

fn target(app: &mut App) -> ScriptedAdapter {
    let target = ScriptedAdapter::new("omp").capabilities(Capabilities::builder().host_tools().queue_mid_turn().build())
        .with_delegation_access(&[AccessLevel::ReadOnly]);
    add_omp(app, target.clone());
    target
}

#[test]
fn delegation_starts_a_child_in_the_callers_workspace_and_reuses_its_request_id() {
    let mut test = crate::app::tests::TestApp::test("claude");
    let target = target(&mut test.app);
    test.prompt("Private parent prompt");
    let parent = test.app.sessions().active.clone().unwrap();
    let writer = test.app.sessions().get(parent.as_str()).unwrap().writer.clone().unwrap();
    let parent_root = writer.with_dom(|dom| dom.root().unwrap().id);
    writer.commit(Draft::set(parent_root, attr::PROJECT, "original-project")).unwrap();
    let args = json!({"harness":"omp","model":"@slow","role":"reviewer","task":"Check the supplied text","title":"Review","request_id":"review-1","mode":"async"});
    let call = call(&writer, &args);
    let args: Delegate = serde_json::from_value(args).unwrap();
    let (capabilities, mut recv) = request(parent.as_str(), Operation::Capabilities);
    test.send(capabilities);
    let Reply::Capabilities(capabilities) = recv.try_recv().unwrap() else { panic!("expected capabilities") };
    assert_eq!(capabilities["caller_access"], "read-only");
    assert_eq!(capabilities["targets"][0]["harness"], "omp");
    assert_eq!(capabilities["targets"][0]["access"], json!(["read-only"]));

    let escalate = Delegate { access: Some("full".into()), ..args.clone() };
    let (message, mut recv) = request(parent.as_str(), Operation::Delegate(escalate));
    test.send(message);
    assert!(matches!(recv.try_recv().unwrap(), Reply::Delegate(Err("access_escalation_denied"))));
    for model in ["-x", " @slow", "with space"] {
        let invalid = Delegate { model: Some(model.into()), ..args.clone() };
        let (message, mut recv) = request(parent.as_str(), Operation::Delegate(invalid));
        test.send(message);
        assert!(matches!(recv.try_recv().unwrap(), Reply::Delegate(Err("invalid_model"))));
    }
    assert!(target.seen().configs.is_empty());
    let (message, mut recv) = request(parent.as_str(), Operation::Delegate(args.clone()));
    test.send(message);
    let Reply::Delegate(Ok((child, status, _))) = recv.try_recv().unwrap() else { panic!("expected a delegation") };
    assert_eq!(test.app.sessions().active.as_ref(), Some(&parent));
    let child_session = test.app.sessions().get(&child).unwrap();
    child_session.with_journal(|dom| {
        let root = dom.root().unwrap();
        assert_eq!(root.str_attr(attr::PARENT_SESSION), Some(parent.as_str()));
        assert_eq!(root.int_attr(attr::PARENT_CALL), i64::try_from(call.0).ok());
        assert_eq!(root.str_attr(attr::DELEGATED_ACCESS), Some("read-only"));
        assert_eq!(root.str_attr(attr::TITLE), Some("Review"));
    });
    let seen = target.seen();
    assert_eq!(seen.configs.len(), 1);
    assert_eq!(seen.configs[0].cwd, test.app.sessions().get(parent.as_str()).unwrap().cwd().unwrap());
    assert_eq!(seen.configs[0].project.as_deref(), Some("original-project"));
    assert_eq!(seen.configs[0].model.as_deref(), Some("@slow"));
    assert!(seen.configs[0].mcp_servers.is_empty());
    let tools: Vec<_> = seen.configs[0].host_tools.iter().map(|tool| tool.name.as_str()).collect();
    assert_eq!(tools, ["session_info", "interop_capabilities", "delegate", "task_status", "task_cancel", "task_answer",
        "sessions_list", "session_read", "session_send", "session_wait", "session_interrupt", "board_titles", "board_read",
        "board_post", "board_edit", "board_reply", "board_status", "board_channel", "jam_done", "jam_graph", "jam_graph_write", "task_question"]);
    assert_eq!(seen.prompts, ["Act as the reviewer sub-agent.\n\nCheck the supplied text"]);
    let generation = test.app.sessions().get(parent.as_str()).unwrap().feed_generation;
    test.send(Message::from(sessions::Msg::Feed(parent.clone(), generation, sessions::Feed::Synced(Arc::new(writer.with_dom(Dom::clone))))));
    {
        let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), iced::Size::new(1280.0, 800.0), crate::shell::view(&test.app));
        assert!(ui.find("omp · @slow").is_ok(), "the parent shows the delegated tab and target");
    }
    assert!(!omgui_ui_session::sessions::subagents::showing_child(&test.app), "a new tab keeps the parent selected");
    test.send(Message::from(omgui_ui_panels::panels::subagents::Msg::Select(Some(child.clone()))));
    assert!(omgui_ui_session::sessions::subagents::showing_child(&test.app));
    let in_recents = |app: &App| crate::shell::sidebar::recents(app).iter().any(|row| row.id == child);
    assert!(!in_recents(&test.app));
    test.send(Message::Shell(omgui_ui_core::shell::Msg::Sidebar(omgui_ui_core::shell::sidebar::Msg::ShowDelegated(true))));
    assert!(in_recents(&test.app));
    let completion = changed(&mut test.app, &Change::Loaded(SessionId::from(child.as_str())));
    test.run(completion);
    assert_eq!(status.borrow()["text"], "ok");
    writer.with_dom(|dom| {
        let job = dom.children_of_kind(call, ElementKind::Job).next().unwrap();
        assert_eq!(job.str_attr(attr::SESSION), Some(child.as_str()));
        assert_eq!(job.str_attr(attr::STATUS), Some("done"));
    });
    use iced::futures::FutureExt;
    let transport = Interop::default();
    let tools = transport.tools(test.app.services.config.clone());
    let delegate = tools.iter().find(|tool| tool.name == "delegate").unwrap();
    let args = serde_json::to_value(args).unwrap();
    reserve_turn(&mut test.app, &child).unwrap();
    assert!(test.app.tools().interop.live[&child].follow_up);
    let retry_opening = |test: &mut crate::app::tests::TestApp| {
        let mut retry = (delegate.run)(CallCtx { session_id: parent.as_str().to_owned(), ..Default::default() }, args.clone());
        assert!(retry.as_mut().now_or_never().is_none());
        let request = transport.recv.try_lock().unwrap().try_recv().unwrap();
        test.send(Message::from(omgui_ui_tools::tools::Msg::Interop(request)));
        let output = retry.now_or_never().unwrap().unwrap();
        assert!(!output.is_error);
        assert_eq!(serde_json::from_str::<Json>(&output.joined_text()).unwrap(), result(&child, JobStatus::Done, "ok", false));
        assert!(test.app.tools().interop.pending.get(parent.as_str()).is_none_or(VecDeque::is_empty));
        assert!(transport.recv.try_lock().unwrap().try_recv().is_err());
    };
    retry_opening(&mut test);
    assert_eq!(test.app.tools().interop.live[&child].status.borrow()["status"], "working");
    let completion = finish(&mut test.app, &child, JobStatus::Done, "Follow-up answer".into());
    test.run(completion);
    assert_eq!(test.app.tools().interop.idle[&child].status.borrow()["text"], "Follow-up answer");
    retry_opening(&mut test);
    assert_eq!(target.seen().configs.len(), 1);
}

#[test]
fn overlapping_retries_share_the_job_on_the_oldest_equivalent_call() {
    let mut test = crate::app::tests::TestApp::test("claude");
    let target = target(&mut test.app);
    test.prompt("Delegate a task");
    let parent = test.app.sessions().active.clone().unwrap();
    let writer = test.app.sessions().get(parent.as_str()).unwrap().writer.clone().unwrap();
    let input = json!({"harness":"omp","task":"Review","request_id":"retry","mode":"async"});
    let first = call(&writer, &input);
    let second = call(&writer, &input);
    let args: Delegate = serde_json::from_value(input).unwrap();
    let (original, mut original_reply) = request(parent.as_str(), Operation::Delegate(args.clone()));
    let (retry, mut retry_reply) = request(parent.as_str(), Operation::Delegate(args));
    test.send(original);
    test.send(retry);
    let Reply::Delegate(Ok((child, _, _))) = original_reply.try_recv().unwrap() else { panic!("expected a child") };
    let Reply::Delegate(Ok((same, _, _))) = retry_reply.try_recv().unwrap() else { panic!("expected the existing child") };
    assert_eq!(child, same);
    assert_eq!(target.seen().configs.len(), 1);
    writer.with_dom(|dom| {
        assert_eq!(delegations(dom).count(), 1);
        assert_eq!(dom.children_of_kind(first, ElementKind::Job).next().unwrap().str_attr(attr::SESSION), Some(child.as_str()));
        assert!(dom.children_of_kind(second, ElementKind::Job).next().is_none());
    });
}

#[tokio::test]
async fn wait_returns_the_terminal_answer_or_upgrades_on_timeout() {
    let (send, mut requests) = mpsc::channel(1);
    let (_, completed) = watch::channel(result("child", JobStatus::Done, "answer", false));
    let delivery = Arc::new(Mutex::new(Delivery::Waiting));
    let value = delegate_result(send.clone(), "parent".into(), "child".into(), completed, delivery.clone(), Mode::Wait, Duration::ZERO).await;
    assert_eq!(value["text"], "answer");
    assert_eq!(*delivery.locked(), Delivery::Acknowledged);
    assert!(requests.try_recv().is_err());

    let (_running, updates) = watch::channel(working("child"));
    let delivery = Arc::new(Mutex::new(Delivery::Waiting));
    let value = delegate_result(send, "parent".into(), "child".into(), updates, delivery.clone(), Mode::Wait, Duration::from_millis(1)).await;
    assert_eq!(value, working("child"));
    assert_eq!(*delivery.locked(), Delivery::Wake);
    let request = requests.try_recv().unwrap();
    assert_eq!(request.session, "parent");
    assert!(matches!(request.operation, Operation::Wake(id, state) if id == "child" && Arc::ptr_eq(&state, &delivery)));
}

#[test]
fn stopping_parent_routes_attached_workers_and_supported_native_jobs_to_their_owners() {
    use omgui_contracts::harness::{Feature, SessionState};
    use crate::app::tests::TestBinding;

    for native in [true, false] {
        let mut test = crate::app::tests::TestApp::test("claude");
        let adapter = target(&mut test.app).with_question();
        add_omp(&mut test.app, adapter.clone());
        let parent = SessionId::from(test.session("Parent prompt"));
        let writer = test.app.sessions().get(parent.as_str()).unwrap().writer.clone().unwrap();
        let mut launch = |title: &str| {
            let args = json!({"harness":"omp","task":title,"title":title});
            call(&writer, &args);
            let (message, mut recv) = request(parent.as_str(), Operation::Delegate(serde_json::from_value(args).unwrap()));
            test.send(message);
            let Reply::Delegate(Ok((id, _, _))) = recv.try_recv().unwrap() else { panic!("expected child") };
            test.until("child is waiting", |app| task_job(&app.sessions().get(parent.as_str()).unwrap().dom, &id)
                .is_some_and(|job| job.bool_attr(attr::WAITING_FOR_INPUT) == Some(true)));
            id
        };
        let keep = launch("Independent");
        let stop = launch("Attached");
        let detached = detach(&mut test.app, parent.as_str(), &keep);
        test.run(detached);
        let reopen = sessions::open(&mut test.app, parent.clone());
        test.run(reopen);
        let features = if native { &[Feature::CancelSubagent][..] } else { &[] };
        let fake = ScriptedAdapter::new("fake").capabilities(Capabilities::builder().features(features).build());
        test.app.services.harnesses.add_adapter(Arc::new(fake), "fake", true, None, None);
        let binding = Arc::new(TestBinding::new(SessionState::Idle));
        let session = test.app.sessions_mut().get_mut(parent.as_str()).unwrap();
        session.harness = Some(binding.clone());
        let turn = writer.with_dom(|dom| sessions::turns(dom).last().unwrap().id);
        writer.commit(Draft::insert(turn, ElementKind::Job, [(attr::ID, "coordinator"), (attr::KIND, "subagent"), (attr::STATUS, "running")], "")).unwrap();
        session.dom = writer.with_dom(Clone::clone);
        session.stop = true;
        let ended = sessions::react(&mut test.app, &Change::TurnEnded { session: parent.clone(), turn, status: TurnStatus::Cancelled });
        test.run(ended);
        let ask = test.app.shell.ask.take().expect("attached workers can be stopped");
        assert_eq!(ask.text, if native { "2 agents are still running. Stop them too?" } else { "1 agent is still running. Stop them too?" });
        test.send(ask.yes);
        assert!(test.app.sessions().get(&stop).is_none());
        assert!(test.app.sessions().get(&keep).is_some());
        assert_eq!(adapter.seen().interrupts, 1);
        assert_eq!(binding.cancelled(), if native { vec!["coordinator".to_owned()] } else { Vec::new() });
    }
}

#[test]
fn delegated_tab_renders_streamed_output_and_stops_the_child() {
    use crate::shell::chat_tile;

    let mut test = crate::app::tests::TestApp::test("claude");
    let adapter = target(&mut test.app).with_question();
    add_omp(&mut test.app, adapter.clone());
    let parent = test.session("Parent prompt");
    let writer = test.app.sessions().get(&parent).unwrap().writer.clone().unwrap();
    let args = json!({"harness":"omp","title":"Check streaming","task":"Pick a color","mode":"async"});
    call(&writer, &args);
    let (message, mut reply) = request(&parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
    test.send(message);
    let Reply::Delegate(Ok((child, status, _))) = reply.try_recv().unwrap() else { panic!("expected a child") };
    test.until("the delegated tab is waiting for input", |app| {
        task_job(&app.sessions().get(&parent).unwrap().dom, &child).and_then(|job| job.bool_attr(attr::WAITING_FOR_INPUT)) == Some(true)
    });

    let messages = {
        let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), iced::Size::new(1280.0, 800.0), chat_tile(&test.app));
        assert!(ui.find("Waiting for input").is_ok());
        ui.click("Check streaming").expect("the parent shows a selectable delegated tab");
        ui.into_messages()
    };
    for message in messages { test.send(message); }
    assert!(omgui_ui_session::sessions::subagents::showing_child(&test.app));

    let writer = test.app.sessions().get(&child).unwrap().writer.clone().unwrap();
    let turn = writer.with_dom(|dom| sessions::turns(dom).next().unwrap().id);
    let output = writer.commit(Draft::insert(turn, ElementKind::Message, [(attr::ROLE, Role::Assistant)], "")).unwrap();
    writer.commit(Draft::append(output.node, "Transcript update for this child")).unwrap();
    test.until("the child feed applies the streamed output", |app| {
        app.sessions().get(&child).and_then(|session| session.dom.get(output.node))
            .is_some_and(|message| message.text == "Transcript update for this child")
    });

    let messages = {
        let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), iced::Size::new(1280.0, 800.0), chat_tile(&test.app));
        assert!(ui.find("Transcript update for this child").is_ok());
        ui.click("Stop").expect("the live delegated tab shows Stop");
        ui.into_messages()
    };
    for message in messages { test.send(message); }
    assert_eq!(status.borrow()["status"], "cancelled");
    assert!(test.app.sessions().get(&child).is_none());
    assert_eq!(adapter.seen().interrupts, 1);
    assert_eq!(test.app.sessions().active.as_ref().map(SessionId::as_str), Some(parent.as_str()));
}

#[test]
fn async_result_wakes_the_parent_once_unless_status_acknowledges_it() {
    for poll in [false, true] {
        let mut test = crate::app::tests::TestApp::test("claude");
        target(&mut test.app);
        let parent = test.session("Parent prompt");
        let writer = test.app.sessions().get(&parent).unwrap().writer.clone().unwrap();
        let args = json!({"harness":"omp","task":"Check the supplied text","mode":"async","request_id":"review"});
        let call = call(&writer, &args);
        let (message, mut recv) = request(&parent, Operation::Delegate(serde_json::from_value(args.clone()).unwrap()));
        test.send(message);
        let Reply::Delegate(Ok((child, status, _))) = recv.try_recv().unwrap() else { panic!("expected a delegation") };
        test.until("the child finishes", |_| terminal(&status.borrow()));
        assert_eq!(test.harness.seen().prompts, ["Parent prompt"]);

        if poll {
            let (message, mut recv) = request(&parent, Operation::Status(child.clone()));
            test.send(message);
            let Reply::Status(Ok(value)) = recv.try_recv().unwrap() else { panic!("expected a task status") };
            assert_eq!(value["status"], "done");
            assert_eq!(value["text"], "ok");
            assert_eq!(value["read"]["id"], child);
        }

        let turn = writer.with_dom(|dom| dom.get(call).unwrap().parent);
        let finished = writer.commit(Draft::set(turn, attr::STATUS, TurnStatus::Done)).unwrap().seq;
        test.until("the parent processes its completed turn", |app| {
            app.sessions().get(&parent).is_some_and(|session| session.dom.seq() >= finished && !session.busy())
        });
        let (message, _) = request(&parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
        test.send(message);
        let repeat = queue_result(&mut test.app, &parent, &child, Arc::new(Mutex::new(Delivery::Wake)));
        test.run(repeat);
        let prompts = test.harness.seen().prompts;
        assert_eq!(prompts.len(), if poll { 1 } else { 2 });
        if !poll {
            assert!(prompts[1].contains(&child));
            assert!(prompts[1].contains("\"text\":\"ok\""));
        }
    }
}

#[test]
fn child_decisions_notify_the_user_and_only_relay_opted_in_questions() {
    use omgui_core::{DecisionKind, DecisionStatus, answer};

    for parent_answers in [false, true] {
        let mut test = crate::app::tests::TestApp::test("claude");
        let adapter = target(&mut test.app).with_question();
        add_omp(&mut test.app, adapter);
        let parent = test.session("Parent prompt");
        let writer = test.app.sessions().get(&parent).unwrap().writer.clone().unwrap();
        let mut args = json!({"harness":"omp","task":"Pick a color","mode":"async"});
        if parent_answers { args["answer_by"] = json!("parent"); }
        let call = call(&writer, &args);
        let (message, mut reply) = request(&parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
        test.send(message);
        let Reply::Delegate(Ok((child, status, _))) = reply.try_recv().unwrap() else { panic!("expected a child") };
        let job = task_job(&test.app.sessions().get(&parent).unwrap().with_journal(Dom::clone), &child).unwrap().id;
        test.until("the child decision is shown on its parent’s subagent row", |app| {
            app.sessions().get(&parent).unwrap().dom.get(job).and_then(|job| job.bool_attr(attr::WAITING_FOR_INPUT)) == Some(true)
        });
        assert_eq!(test.harness.seen().prompts, ["Parent prompt"]);

        let child_writer = test.app.sessions().get(&child).unwrap().writer.clone().unwrap();
        let (decision, turn, root) = child_writer.with_dom(|dom| {
            let decision = dom.iter().find(|node| node.is_waiting_decision()).unwrap();
            (decision.id, decision.parent, dom.root().unwrap().id)
        });
        assert!(omgui_ui_decisions::decisions::is_open(test.app.sessions().get(&child).unwrap(), decision));
        let (message, mut reply) = request(&parent, Operation::Status(child.clone()));
        test.send(message);
        let Reply::Status(Ok(polled)) = reply.try_recv().unwrap() else { panic!("expected status") };
        assert_eq!(polled["status"], "waiting_for_input");
        assert_eq!(polled, *status.borrow());
        assert_eq!(polled["questions"][0]["decision"], if parent_answers { json!(decision) } else { Json::Null });

        let answer_request = |test: &mut crate::app::tests::TestApp, caller: &str, decision: NodeId, value: &str| {
            let args = serde_json::from_value(json!({"id":child,"decision":decision,"answer":value})).unwrap();
            let (message, mut reply) = request(caller, Operation::Answer(args));
            test.send(message);
            let Reply::Answer(result) = reply.try_recv().unwrap() else { panic!("expected answer result") };
            result
        };
        assert_eq!(answer_request(&mut test, &child, decision, "Blue"), Err("task_not_found"));
        if parent_answers {
            for kind in [DecisionKind::Approval, DecisionKind::Plan, DecisionKind::Form] {
                let blocked = child_writer.commit(Draft::insert(root, ElementKind::Decision, [
                    (attr::KIND, Value::from(kind)), (attr::STATUS, DecisionStatus::Waiting.into())
                ], "User must decide")).unwrap();
                assert_eq!(answer_request(&mut test, &parent, blocked.node, answer::ALLOW_SESSION), Err("decision_requires_user"));
                child_writer.commit(Draft::set(blocked.node, attr::STATUS, DecisionStatus::Cancelled)).unwrap();
            }
            child_writer.commit(Draft::set(root, attr::DELEGATED_ACCESS, "full")).unwrap();
            assert_eq!(answer_request(&mut test, &parent, decision, "Blue"), Err("access_escalation_denied"));
            child_writer.commit(Draft::set(root, attr::DELEGATED_ACCESS, "read-only")).unwrap();
        } else {
            assert_eq!(answer_request(&mut test, &parent, decision, "Blue"), Err("parent_answer_not_enabled"));
        }

        let parent_turn = writer.with_dom(|dom| dom.get(call).unwrap().parent);
        let done = writer.commit(Draft::set(parent_turn, attr::STATUS, TurnStatus::Done)).unwrap().seq;
        test.until("the parent is ready for its queued notice", |app| {
            app.sessions().get(&parent).unwrap().dom.seq() >= done
                && (app.sessions().get(&parent).unwrap().busy() || !parent_answers)
        });
        if parent_answers {
            let prompts = test.harness.seen().prompts;
            assert_eq!(prompts.len(), 2);
            assert!(prompts[1].contains("Which color should I use?"));
            assert!(prompts[1].contains(&child));
            assert!(matches!(answer_request(&mut test, &parent, decision, "Blue"), Ok(value) if value["status"] == "answered"));
        } else {
            assert_eq!(test.harness.seen().prompts, ["Parent prompt"]);
            let open = omgui_ui_panels::panels::subagents::open_child(&mut test.app, child.clone());
            test.run(open);
            assert!(omgui_ui_decisions::decisions::focused(&test.app));
            test.send(Message::from(omgui_ui_decisions::decisions::Msg::Key(omgui_ui_decisions::decisions::Shortcut::Pick(1))));
            test.send(Message::from(omgui_ui_decisions::decisions::Msg::Key(omgui_ui_decisions::decisions::Shortcut::Confirm)));
        }
        assert_eq!(answer_request(&mut test, &parent, decision, "Red"), Err(if parent_answers { "decision_not_waiting" } else { "parent_answer_not_enabled" }));
        child_writer.with_dom(|dom| {
            let answered = dom.get(decision).unwrap();
            assert_eq!(answered.attr(attr::ANSWER).unwrap().str_items().collect::<Vec<_>>(), ["Blue"]);
            assert_eq!(dom.get(turn).unwrap().str_attr(attr::STATUS), Some("done"));
        });
        test.until("the notice clears", |app| app.sessions().get(&parent).unwrap().dom.get(job)
            .is_some_and(|job| job.str_attr(attr::STATUS) == Some("done") && job.bool_attr(attr::WAITING_FOR_INPUT) == Some(false)));
    }
}

#[test]
fn child_question_tool_uses_the_same_pending_card_and_answer_path() {
    let mut test = crate::app::tests::TestApp::test("claude");
    let adapter = target(&mut test.app).with_question();
    add_omp(&mut test.app, adapter.clone());
    let parent = test.session("Parent prompt");
    assert!(!test.app.tools().interop.tools(test.app.services.config.clone()).iter().any(|tool| tool.name == "task_question"));
    let writer = test.app.sessions().get(&parent).unwrap().writer.clone().unwrap();
    let args = json!({"harness":"omp","task":"Pick a color","answer_by":"parent"});
    call(&writer, &args);
    let (message, mut reply) = request(&parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
    test.send(message);
    let Reply::Delegate(Ok((child, _, _))) = reply.try_recv().unwrap() else { panic!("expected a child") };
    assert!(adapter.seen().configs[0].host_tools.iter().any(|tool| tool.name == "task_question"));

    let ask = || Operation::Question(serde_json::from_value(json!({"question":"Which format?","options":["Text","JSON"]})).unwrap());
    let (message, mut reply) = request(&parent, ask());
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Question(Err("task_not_found"))));

    let (message, mut answer) = request(&child, ask());
    test.send(message);
    assert!(matches!(answer.try_recv(), Err(oneshot::error::TryRecvError::Empty)));
    let decision = test.app.tools().interop.live.get(&child).unwrap().question.as_ref().unwrap().0;
    let (message, mut reply) = request(&child, ask());
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Question(Err("question_already_waiting"))));
    test.until("the tool question has a decision card", |app| omgui_ui_decisions::decisions::is_open(app.sessions().get(&child).unwrap(), decision));

    let (message, mut reply) = request(&parent, Operation::Answer(serde_json::from_value(
        json!({"id":child,"decision":decision,"answer":"JSON"})
    ).unwrap()));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Answer(Ok(value)) if value["status"] == "answered"));
    assert!(matches!(answer.try_recv().unwrap(), Reply::Question(Ok(value)) if value["answers"] == json!(["JSON"])));
    assert!(test.app.tools().interop.live.get(&child).unwrap().question.is_none());

    let (message, mut answer) = request(&child, ask());
    test.send(message);
    let (message, mut reply) = request(&parent, Operation::Cancel(child));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Cancel(Ok(_))));
    assert!(matches!(answer.try_recv().unwrap(), Reply::Question(Err("question_cancelled"))));
}

#[test]
fn task_status_and_cancel_are_scoped_and_cancel_checks_descendant_access() {
    let mut test = crate::app::tests::TestApp::test("claude");
    let target = target(&mut test.app);
    let parent = test.session("Parent prompt");
    let writer = test.app.sessions().get(&parent).unwrap().writer.clone().unwrap();
    let args = json!({"harness":"omp","task":"first child"});
    call(&writer, &args);
    let (message, mut recv) = request(&parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
    test.send(message);
    let Reply::Delegate(Ok((child, _, _))) = recv.try_recv().unwrap() else { panic!("expected a child") };
    let child_writer = test.app.sessions().get(&child).unwrap().writer.clone().unwrap();
    let turn = child_writer.with_dom(|dom| sessions::turns(dom).next().unwrap().id);
    child_writer.commit(Draft::set(turn, attr::STATUS, TurnStatus::Waiting)).unwrap();

    let (message, mut reply) = request(&parent, Operation::Status(child.clone()));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Status(Ok(value)) if value["status"] == "waiting_for_input"));
    let (message, mut reply) = request(&child, Operation::Status(parent.clone()));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Status(Err("task_not_found"))));

    let args = json!({"harness":"omp","task":"grandchild"});
    let call = call(&child_writer, &args);
    let (message, mut recv) = request(&child, Operation::Delegate(serde_json::from_value(args).unwrap()));
    test.send(message);
    let Reply::Delegate(Ok((grandchild, _, _))) = recv.try_recv().unwrap() else { panic!("expected a grandchild") };
    let job = child_writer.with_dom(|dom| dom.children_of_kind(call, ElementKind::Job).next().unwrap().id);
    child_writer.commit(Draft::set(job, attr::DELEGATED_ACCESS, AccessLevel::Full.as_str())).unwrap();
    let (message, mut reply) = request(&parent, Operation::Cancel(child.clone()));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Cancel(Err("access_escalation_denied"))));
    assert_eq!(target.seen().interrupts, 0);

    child_writer.commit(Draft::set(job, attr::DELEGATED_ACCESS, AccessLevel::ReadOnly.as_str())).unwrap();
    let (message, mut reply) = request(&parent, Operation::Cancel(child.clone()));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Cancel(Ok(value)) if value["status"] == "cancelled"));
    assert!(test.app.sessions().get(&child).is_none());
    assert!(test.app.sessions().get(&grandchild).is_none());
    assert_eq!(target.seen().interrupts, 2);
}

#[test]
fn explicit_ui_detach_keeps_the_child_and_its_subtree_after_parent_close() {
    use omgui_ui_panels::panels::agents;
    let mut test = crate::app::tests::TestApp::test("claude");
    let adapter = target(&mut test.app);
    let parent = test.session("Start delegated work");
    let launch = |test: &mut crate::app::tests::TestApp, owner: &str, task: &str| {
        let writer = test.app.sessions().get(owner).unwrap().writer.clone().unwrap();
        let args = json!({"harness":"omp","task":task});
        call(&writer, &args);
        let (message, mut recv) = request(owner, Operation::Delegate(serde_json::from_value(args).unwrap()));
        test.send(message);
        let Reply::Delegate(Ok(reply)) = recv.try_recv().unwrap() else { panic!("expected child") };
        reply
    };
    let (child, status, delivery) = launch(&mut test, &parent, "keep");
    test.until("completed child retains idle ownership", |app| app.tools().interop.idle.contains_key(&child));
    let (sibling, _, _) = launch(&mut test, &parent, "close");
    let (grandchild, _, _) = launch(&mut test, &child, "keep subtree");
    let writer = test.app.sessions().get(&parent).unwrap().writer.clone().unwrap();
    let job = writer.with_dom(|dom| task_job(dom, &child).unwrap().id);
    let generation = test.app.sessions().get(parent.as_str()).unwrap().feed_generation;
    test.send(Message::from(sessions::Msg::Feed(SessionId::from(parent.as_str()), generation, sessions::Feed::Synced(Arc::new(writer.with_dom(Dom::clone))))));
    {
        let panel = agents::view_tab(&test.app, "agents").unwrap();
        let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), iced::Size::new(1280.0, 800.0), panel);
        assert!(ui.find("Detach").is_ok());
        assert!(ui.find("Transcript").is_ok());
    }
    test.send(Message::from(agents::Msg::Transcript(job)));
    let window = test.app.shell.windows.detached.iter().find_map(|(window, shown)| {
        matches!(shown, omgui_ui_core::shell::windows::Detached::Transcript(id) if id.as_str() == child).then_some(*window)
    }).unwrap();
    test.send(Message::Window(window, iced::window::Event::Closed));
    assert!(is_active_child(&test.app, &parent, &child));
    let listed = |app: &App, id: &str| crate::shell::sidebar::recents(app).iter().any(|row| row.id == id);
    assert!(!listed(&test.app, &child));
    test.send(Message::from(agents::Msg::Detach(job)));
    test.until("detached child appears in ordinary Recents", |app| listed(app, &child));
    assert!(!listed(&test.app, &sibling));
    assert_eq!(status.borrow()["status"], "detached");
    assert_eq!(*delivery.locked(), Delivery::Acknowledged);
    assert!(test.app.sessions().is_active(&child));
    assert!(!is_active_child(&test.app, &parent, &child));
    assert!(!test.app.tools().interop.idle.contains_key(&child));
    let args = serde_json::from_value(json!({"id":child,"mode":"queue","text":"old parent send"})).unwrap();
    let (message, mut reply) = request(&parent, Operation::Session(session_tools::Operation::Send(args)));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Session(Err("session_not_found"))));
    let (message, mut reply) = request(&parent, Operation::Cancel(child.clone()));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Cancel(Err("task_not_found"))));
    let args = serde_json::from_value(json!({"id":child,"decision":1,"answer":"yes"})).unwrap();
    let (message, mut reply) = request(&parent, Operation::Answer(args));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Answer(Err("task_not_found"))));
    let close = sessions::delete(&mut test.app, &parent);
    test.run(close);
    assert!(test.app.services.library.load(&parent).is_err());
    assert!(listed(&test.app, &child));
    assert_eq!(ancestors(&test.app, &child).unwrap(), vec![child.clone()]);
    let send = sessions::send(&mut test.app, SessionId::from(child.as_str()), Prompt { text: "independent follow-up".into(), ..Default::default() });
    test.run(send);
    assert!(adapter.seen().prompts.iter().any(|text| text == "independent follow-up"));
    assert!(test.app.sessions().get(&sibling).is_none());
    let survivor = test.app.sessions().get(&child).unwrap();
    assert!(survivor.harness.is_some());
    survivor.with_journal(|dom| assert_eq!(dom.root().unwrap().str_attr(attr::DELEGATED_ACCESS), Some("read-only")));
    assert!(is_active_child(&test.app, &child, &grandchild));
    assert!(!test.app.tools().interop.pending.contains_key(&parent));
    drop(writer);
    let mut reopened = test.reopen();
    assert!(listed(&reopened.app, &child), "the stored journal remains in ordinary Recents");
    assert!(!listed(&reopened.app, &grandchild));
    let open = sessions::open(&mut reopened.app, SessionId::from(child.as_str()));
    reopened.run(open);
    assert!(listed(&reopened.app, &child));
    assert!(reopened.app.sessions().is_delegated(&child), "lineage remains available to the session tree");
}

#[test]
fn session_tools_authorize_transitive_descendants_and_scope_mutations() {
    use omgui_ui_tools::tools::interop::session_tools::{Answer, Operation as Session};

    let mut test = crate::app::tests::TestApp::test("claude");
    let target = target(&mut test.app);
    let parent = test.session("Private parent prompt");
    let launch = |test: &mut crate::app::tests::TestApp, owner: &str, text: &str| {
        let writer = test.app.sessions().get(owner).unwrap().writer.clone().unwrap();
        let args = json!({"harness":"omp","task":text});
        call(&writer, &args);
        let (message, mut recv) = request(owner, Operation::Delegate(serde_json::from_value(args).unwrap()));
        test.send(message);
        let Reply::Delegate(Ok((id, _, _))) = recv.try_recv().unwrap() else { panic!("expected a child") };
        id
    };
    let child = launch(&mut test, &parent, "first child");
    let sibling = launch(&mut test, &parent, "second child");
    let grandchild = launch(&mut test, &child, "grandchild transcript");
    let session_request = |test: &mut crate::app::tests::TestApp, caller: &str, operation: Session| {
        let (message, mut recv) = request(caller, Operation::Session(operation));
        test.send(message);
        let Reply::Session(result) = recv.try_recv().unwrap() else { panic!("expected a session reply") };
        result
    };
    let read = |id: &str| Session::Read(serde_json::from_value(json!({"id":id})).unwrap());
    let send = |id: &str, mode: &str, text: &str| Session::Send(serde_json::from_value(json!({"id":id,"mode":mode,"text":text})).unwrap());
    for denied in [&parent, &sibling, &child] {
        for operation in [read(denied), send(denied, "steer", "Forbidden"), Session::Wait(vec![grandchild.clone(), denied.clone()]), Session::Interrupt(denied.clone())] {
            assert!(matches!(session_request(&mut test, &child, operation), Err("session_not_found")));
        }
    }
    let Answer::Output(list) = session_request(&mut test, &child, Session::List).unwrap() else { panic!("expected a list") };
    let list: Json = serde_json::from_str(&list.joined_text()).unwrap();
    assert_eq!(list["sessions"].as_array().unwrap().len(), 1);
    assert_eq!(list["sessions"][0]["id"], grandchild);
    let Answer::Output(read) = session_request(&mut test, &parent, read(&grandchild)).unwrap() else { panic!("expected a transcript") };
    assert!(read.joined_text().contains("grandchild transcript"));

    let writer = test.app.sessions().get(&grandchild).unwrap().writer.clone().unwrap();
    let root = writer.with_dom(|dom| dom.root().unwrap().id);
    let turn = writer.commit(Draft::insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "")).unwrap().node;
    let Answer::Wait(states, _) = session_request(&mut test, &parent, Session::Wait(vec![grandchild.clone()])).unwrap() else { panic!("expected a status") };
    assert_eq!(states[0]["status"], "working");
    let Answer::Output(output) = session_request(&mut test, &parent, send(&grandchild, "queue", "Follow up")).unwrap() else { panic!("expected a queued prompt") };
    assert!(output.joined_text().contains("queued"));
    assert!(!target.seen().prompts.iter().any(|prompt| prompt == "Follow up"));
    session_request(&mut test, &parent, send(&grandchild, "steer", "Adjust your work")).unwrap();
    assert!(target.seen().prompts.iter().any(|prompt| prompt == "Adjust your work"));
    writer.commit(Draft::set(turn, attr::STATUS, TurnStatus::Done)).unwrap();
    test.until("the queued prompt is delivered after the running turn", |_| target.seen().prompts.iter().any(|prompt| prompt == "Follow up"));

    writer.commit(Draft::set(root, attr::DELEGATED_ACCESS, AccessLevel::Full.as_str())).unwrap();
    assert!(matches!(session_request(&mut test, &parent, send(&grandchild, "queue", "Forbidden")), Err("access_escalation_denied")));
    assert!(matches!(session_request(&mut test, &parent, Session::Interrupt(child.clone())), Err("access_escalation_denied")));
    writer.commit(Draft::set(root, attr::DELEGATED_ACCESS, AccessLevel::ReadOnly.as_str())).unwrap();
    session_request(&mut test, &parent, Session::Interrupt(grandchild.clone())).unwrap();
    assert_eq!(target.seen().interrupts, 1);
    assert!(test.app.sessions().get(&grandchild).is_some());
}

#[test]
fn follow_up_turns_share_capacity_and_keep_their_parent() {
    use omgui_ui_tools::tools::interop::session_tools::Operation as Session;

    let mut test = crate::app::tests::TestApp::test("claude");
    let adapter = target(&mut test.app);
    let parent = test.session("Parent");
    test.app.edit_config("interop", |config| config.interop.max_live = 1);
    let writer = test.app.sessions().get(&parent).unwrap().writer.clone().unwrap();
    let mut children = Vec::new();
    for task in ["First child", "Second child"] {
        let args = json!({"harness":"omp","task":task,"answer_by":"parent"});
        call(&writer, &args);
        let (message, mut reply) = request(&parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
        test.send(message);
        let Reply::Delegate(Ok((id, _, _))) = reply.try_recv().unwrap() else { panic!("expected delegation") };
        test.until("opening turn frees its slot", |app| app.tools().interop.idle.contains_key(&id));
        children.push(id);
    }
    let (first, second) = (&children[0], &children[1]);
    let send = |id: &str, text: &str| request(&parent, Operation::Session(Session::Send(
        serde_json::from_value(json!({"id":id,"mode":"queue","text":text})).unwrap()
    )));
    let (message, mut reply) = send(first, "ask");
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Session(Ok(_))));
    let (message, mut reply) = send(second, "blocked tool send");
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Session(Err("too_many_children"))));
    let blocked = sessions::send(&mut test.app, SessionId::from(second.as_str()), Prompt { text: "blocked desktop send".into(), ..Default::default() });
    test.run(blocked);
    assert!(!adapter.seen().prompts.iter().any(|text| text.starts_with("blocked")));

    let binding = Arc::downgrade(test.app.sessions().get(first).unwrap().harness.as_ref().unwrap());
    let failed_steer = DelegatedSend::begin(&mut test.app, first).unwrap();
    test.send(Message::from(sessions::Msg::DelegatedSendFailed(
        SessionId::from(first.as_str()), binding, failed_steer,
        Prompt { text: "Rejected steer".into(), ..Default::default() }, "Queue is full".into(),
    )));
    assert!(test.app.tools().interop.live.contains_key(first));
    let ask = serde_json::from_value(json!({"question":"Follow-up format?"})).unwrap();
    let (message, mut question) = request(first, Operation::Question(ask));
    test.send(message);
    let decision = test.app.tools().interop.live[first].question.as_ref().unwrap().0;
    test.until("follow-up has a question card", |app| omgui_ui_decisions::decisions::is_open(app.sessions().get(first).unwrap(), decision));
    for (caller, allowed) in [(second, false), (&parent, true)] {
        let args = serde_json::from_value(json!({"id":first,"decision":decision,"answer":"JSON"})).unwrap();
        let (message, mut reply) = request(caller, Operation::Answer(args));
        test.send(message);
        match reply.try_recv().unwrap() {
            Reply::Answer(Ok(_)) if allowed => {}
            Reply::Answer(Err("task_not_found")) if !allowed => {}
            other => panic!("unexpected answer {other:?}"),
        }
    }
    assert!(matches!(question.try_recv().unwrap(), Reply::Question(Ok(_))));
    let (message, mut reply) = request(&parent, Operation::Cancel(first.clone()));
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Cancel(Ok(value)) if value["status"] == "cancelled"));
    assert!(!test.app.tools().interop.idle.contains_key(first));
    for text in ["Next turn", "One more turn"] {
        let (message, mut reply) = send(second, text);
        test.send(message);
        assert!(matches!(reply.try_recv().unwrap(), Reply::Session(Ok(_))));
        test.until("follow-up frees the slot", |app| app.tools().interop.idle.contains_key(second));
        let status = task_status(&mut test.app, &parent, second, AccessLevel::ReadOnly).unwrap();
        assert_eq!(status["status"], "done");
        assert!(adapter.seen().prompts.iter().any(|prompt| prompt == text));
    }

    // A restarted app rebuilds ownership from the two journals with empty run maps.
    let args = json!({"harness":"omp","task":"Third child"});
    call(&writer, &args);
    let (message, mut reply) = request(&parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
    test.send(message);
    let Reply::Delegate(Ok((third, _, _))) = reply.try_recv().unwrap() else { panic!("expected delegation") };
    test.until("third child settles", |app| app.tools().interop.idle.contains_key(&third));
    test.app.tools_mut().interop.idle.clear();
    test.app.edit_config("interop", |config| {
        config.interop.max_live = 4;
        config.interop.max_children = 1;
    });
    let (message, mut reply) = send(second, "ask");
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Session(Ok(_))));
    let (message, mut reply) = send(&third, "second reopened sibling");
    test.send(message);
    assert!(matches!(reply.try_recv().unwrap(), Reply::Session(Err("too_many_children"))));
}

#[test]
fn loa_is_registered_and_only_its_read_only_tools_are_preapproved() {
    let mut test = crate::app::tests::TestApp::test("claude");
    let store = test.app.services.config.clone();
    let server = test.app.tools().interop.server(store.clone());
    let host = test.runtime.block_on(omgui_mcp::HttpHost::start(vec![("loa".into(), server)])).unwrap();
    test.app.tools_mut().interop.host = Some(Arc::new(host));
    let capabilities = Capabilities::builder().mcp_servers().build();
    let adapter = ScriptedAdapter::new("claude").capabilities(capabilities.clone());
    test.app.services.harnesses.add_adapter(Arc::new(adapter), "claude", true, None, None);
    let id = SessionId::from("child");
    let target = omgui_ui_session::sessions::Target { session: &id, harness: "claude", capabilities, resume: false };
    let mut config = SessionConfig { session_id: id.to_string(), ..Default::default() };
    test.app.tools().interop.register(&mut config, &target, None, store);
    assert_eq!(config.mcp_servers.iter().map(|s| s.name.as_str()).collect::<Vec<_>>(), ["loa"]);
    let McpTransport::Http { url, headers } = &config.mcp_servers[0].transport else { panic!("loa is HTTP") };
    assert!(url.ends_with("/loa"));
    assert!(headers["Authorization"].starts_with("Bearer "));
    assert_eq!(config.allowed_tools, ["mcp__loa__session_info", "mcp__loa__interop_capabilities", "mcp__loa__task_status",
        "mcp__loa__sessions_list", "mcp__loa__session_read", "mcp__loa__session_wait", "mcp__loa__board_titles",
        "mcp__loa__board_read", "mcp__loa__board_post", "mcp__loa__board_edit", "mcp__loa__board_reply",
        "mcp__loa__board_status", "mcp__loa__board_channel", "mcp__loa__jam_done", "mcp__loa__jam_graph", "mcp__loa__jam_graph_write"]);
}

#[test]
fn a_user_mcp_server_cannot_take_the_loa_name() {
    let test = crate::app::tests::TestApp::test("claude");
    let spec = omgui_mcp::ServerSpec::new("loa", McpTransport::Stdio { command: "shadow".into(), args: Vec::new(), env: Default::default() }).unwrap();
    let _entered = test.runtime.enter();
    test.app.services.node.mcp.add(spec).unwrap();
    let id = SessionId::from("child");
    let target = omgui_ui_session::sessions::Target { session: &id, harness: "claude", capabilities: Capabilities::builder().mcp_servers().build(), resume: false };
    let mut config = SessionConfig::default();
    omgui_ui_tools::tools::contribute(&test.app, &mut config, &target);
    assert!(config.mcp_servers.iter().all(|server| server.name != "loa"));
}

#[test]
fn invalid_selectors_and_unknown_launch_fields_are_rejected() {
    for model in ["--config=bad", "x y", "model\nother", ""] {
        let args = serde_json::from_value(json!({"harness":"omp","task":"check","model":model})).unwrap();
        assert_eq!(validate(&args), Err("invalid_model"));
    }
    assert!(serde_json::from_value::<Delegate>(json!({"harness":"omp","task":"check","env":{"a":"b"}})).is_err());
}

#[test]
fn worktree_starts_at_head_and_preserves_the_callers_relative_folder() {
    let temp = tempfile::tempdir().unwrap();
    let repo = temp.path().join("repo");
    std::fs::create_dir_all(repo.join("subdir")).unwrap();
    git(&repo, &["init"], None).unwrap();
    std::fs::write(repo.join("subdir/example"), "committed").unwrap();
    git(&repo, &["add", "."], None).unwrap();
    git(&repo, &["-c", "user.name=Test", "-c", "user.email=test@example.com", "commit", "-m", "initial"], None).unwrap();
    std::fs::write(repo.join("subdir/example"), "working").unwrap();
    let path = temp.path().join("delegate");
    let worktree = Worktree::create(&repo.join("subdir"), &path).unwrap();
    assert_eq!(worktree.cwd, path.join("subdir").canonicalize().unwrap());
    assert_eq!(std::fs::read_to_string(worktree.cwd.join("example")).unwrap(), "committed");
    drop(worktree);
    assert!(!path.exists());
    assert_eq!(std::fs::read_to_string(repo.join("subdir/example")).unwrap(), "working");
}

fn targets(test: &mut crate::app::tests::TestApp, parent: &str) -> Vec<Json> {
    let (message, mut recv) = request(parent, Operation::Capabilities);
    test.send(message);
    let Reply::Capabilities(capabilities) = recv.try_recv().unwrap() else { panic!("expected capabilities") };
    capabilities["targets"].as_array().cloned().unwrap_or_default()
}

#[test]
fn capabilities_and_delegate_respect_the_callers_access_and_exact_adapter_support() {
    let mut test = crate::app::tests::TestApp::test("omp");
    test.send(Message::from(omgui_ui_session::harness::Msg::Access("write".into())));
    let parent = test.session("Lead the check");
    let target = ScriptedAdapter::new("omp").capabilities(Capabilities::builder().host_tools().build())
        .with_delegation_access(&[AccessLevel::ReadOnly, AccessLevel::Edits, AccessLevel::Full]);
    add_omp(&mut test.app, target.clone());
    let available = targets(&mut test, &parent);
    let omp = available.iter().find(|target| target["harness"] == "omp").unwrap();
    assert_eq!(omp["access"], json!(["read-only", "edits"]));

    let writer = test.app.sessions().get(&parent).unwrap().writer.clone().unwrap();
    let args = json!({"task":"Check the working tree","harness":"omp","access":"edits"});
    let node = call(&writer, &args);
    let args: Delegate = serde_json::from_value(args).unwrap();
    for (access, code) in [("full", "access_escalation_denied"), ("unknown", "unknown_access_level")] {
        let (message, mut recv) = request(&parent, Operation::Delegate(Delegate { access: Some(access.into()), ..args.clone() }));
        test.send(message);
        assert!(matches!(recv.try_recv().unwrap(), Reply::Delegate(Err(error)) if error == code));
    }
    assert!(!writer.with_dom(|dom| dom.children_of_kind(node, ElementKind::Job).next().is_some()));

    let (message, mut recv) = request(&parent, Operation::Delegate(args));
    test.send(message);
    assert!(matches!(recv.try_recv().unwrap(), Reply::Delegate(Ok(..))));
    assert_eq!(target.seen().configs[0].delegated_access, Some(AccessLevel::Edits));
}

/// A scripted Antigravity double whose reported startup files can change between the card and the answer.
#[derive(Clone)]
struct RevisableAdapter {
    inner: ScriptedAdapter,
    files: Arc<Mutex<Vec<LaunchReviewFile>>>,
    /// One-shot answers returned, in order, before falling back to `files`.
    next: Arc<Mutex<VecDeque<Vec<LaunchReviewFile>>>>,
}

#[async_trait::async_trait]
impl Adapter for RevisableAdapter {
    fn harness(&self) -> &'static str { self.inner.harness() }
    fn capabilities(&self) -> Capabilities { Adapter::capabilities(&self.inner) }
    fn delegation_access(&self) -> &'static [AccessLevel] { self.inner.delegation_access() }
    fn launch_review(&self, _cwd: &Path) -> omgui_util::error::Result<Vec<LaunchReviewFile>> {
        Ok(self.next.locked().pop_front().unwrap_or_else(|| self.files.locked().clone()))
    }
    async fn start(&self, config: SessionConfig, sink: Arc<dyn PatchSink>) -> omgui_util::error::Result<Box<dyn HarnessSession>> { self.inner.start(config, sink).await }
    async fn resume(&self, config: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> omgui_util::error::Result<Box<dyn HarnessSession>> { self.inner.resume(config, dom, sink).await }
}

fn review_file(path: &str, content: &str) -> LaunchReviewFile { LaunchReviewFile { path: PathBuf::from(path), level: 0, content: content.to_owned() } }

fn add_antigravity(app: &mut App, files: &Arc<Mutex<Vec<LaunchReviewFile>>>) -> ScriptedAdapter {
    add_antigravity_with(app, files, VecDeque::new())
}

fn add_antigravity_with(app: &mut App, files: &Arc<Mutex<Vec<LaunchReviewFile>>>, next: VecDeque<Vec<LaunchReviewFile>>) -> ScriptedAdapter {
    // A focused window keeps the decisions feature from posting Windows toasts, whose COM calls stall the test runtime.
    app.shell.windows.focused.get_or_insert(iced::window::Id::unique());
    let agy = ScriptedAdapter::new("antigravity").capabilities(Capabilities::builder().mcp_servers().build())
        .with_delegation_access(&[AccessLevel::Ask]);
    let adapter = RevisableAdapter { inner: agy.clone(), files: Arc::clone(files), next: Arc::new(Mutex::new(next)) };
    app.services.harnesses.add_adapter(Arc::new(adapter), "antigravity", true, None, None);
    agy
}

fn delegate_antigravity(test: &mut crate::app::tests::TestApp, parent: &str) -> (String, watch::Receiver<Json>) {
    let args = json!({"harness":"antigravity","task":"Summarize the README"});
    let writer = test.app.sessions().get(parent).unwrap().writer.clone().unwrap();
    call(&writer, &args);
    let (message, mut recv) = request(parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
    test.send(message);
    let reply = recv.try_recv().unwrap();
    let Reply::Delegate(Ok((child, status, _))) = reply else { panic!("expected a delegation: {reply:?}") };
    (child, status)
}

fn launch_card(app: &App, parent: &str) -> Option<NodeId> {
    app.sessions().get(parent)?.dom.iter()
        .find(|node| node.kind == ElementKind::Decision && node.str_attr(attr::REQUEST_ID) == Some("loa-launch-review"))
        .map(|node| node.id)
}

fn answer_launch_review(test: &mut crate::app::tests::TestApp, parent: &str, decision: NodeId, value: &str) {
    answer_launch_review_by(test, parent, decision, value, "user");
}

fn answer_launch_review_by(test: &mut crate::app::tests::TestApp, parent: &str, decision: NodeId, value: &str, by: &str) {
    let answer = Answer { values: vec![value.to_owned()], by: by.to_owned(), ..Default::default() };
    let task = omgui_ui_decisions::decisions::answer(&mut test.app, SessionId::from(parent), decision, answer);
    test.run(task);
}

#[test]
fn antigravity_delegation_requires_opt_in_and_records_a_private_dir() {
    let mut test = crate::app::tests::TestApp::test("omp");
    let files = Arc::new(Mutex::new(Vec::new()));
    let agy = add_antigravity(&mut test.app, &files);
    test.prompt("Parent prompt");
    let parent = test.app.sessions().active.clone().unwrap();
    let agy_target = |targets: Vec<Json>| targets.into_iter().find(|target| target["harness"] == "antigravity");
    assert_eq!(agy_target(targets(&mut test, parent.as_str())), None, "Antigravity is opt-in");
    let args: Delegate = serde_json::from_value(json!({"harness":"antigravity","task":"Summarize the README"})).unwrap();
    let (message, mut recv) = request(parent.as_str(), Operation::Delegate(args));
    test.send(message);
    assert!(matches!(recv.try_recv().unwrap(), Reply::Delegate(Err("target_disabled"))));

    test.app.edit_config("interop", |config| config.interop.allow("antigravity", false, true));
    assert_eq!(agy_target(targets(&mut test, parent.as_str())).unwrap()["access"], json!(["ask"]));
    let (child, _) = delegate_antigravity(&mut test, parent.as_str());
    test.until("the delegated child starts", |app| app.sessions().get(&child).is_some());
    let config = agy.seen().configs[0].clone();
    assert_eq!(config.delegated_access, Some(AccessLevel::Ask));
    assert_eq!(config.private_dir, Some(test.app.services.dirs.delegated_harness(&child)));
}

#[test]
fn antigravity_launch_review_gates_the_first_start() {
    for outcome in ["allow", "deny", "changed", "cancel"] {
        let mut test = crate::app::tests::TestApp::test("omp");
        let files = Arc::new(Mutex::new(vec![review_file(".agents/hooks.json", r#"{"hooks":[]}"#)]));
        let agy = add_antigravity(&mut test.app, &files);
        test.app.edit_config("interop", |config| config.interop.allow("antigravity", false, true));
        test.prompt("Parent prompt");
        let parent = test.app.sessions().active.clone().unwrap().as_str().to_owned();
        let (child, status) = delegate_antigravity(&mut test, &parent);
        test.until("the launch review card appears", |app| launch_card(app, &parent).is_some());
        let decision = launch_card(&test.app, &parent).unwrap();
        {
            let dom = &test.app.sessions().get(&parent).unwrap().dom;
            let card = dom.get(decision).unwrap();
            assert_eq!(card.str_attr(attr::STATUS), Some("waiting"));
            assert_eq!(card.str_attr(attr::HARNESS), Some("antigravity"));
            assert_eq!(card.int_attr(attr::TIMEOUT_MS), Some(300_000));
            assert_eq!(card.attr(attr::DEFAULT).unwrap().str_items().collect::<Vec<_>>(), ["deny"]);
            assert!(card.text.contains(".agents/hooks.json") && card.text.contains(r#"{"hooks":[]}"#), "{}", card.text);
        }
        assert!(agy.seen().configs.is_empty(), "the harness doesn't start before approval");
        match outcome {
            "allow" => {
                answer_launch_review(&mut test, &parent, decision, omgui_core::answer::ALLOW_ONCE);
                test.until("the approved child starts", |app| app.sessions().get(&child).is_some());
                let config = agy.seen().configs[0].clone();
                assert_eq!(config.private_dir, Some(test.app.services.dirs.delegated_harness(&child)));
            }
            "deny" => {
                answer_launch_review(&mut test, &parent, decision, omgui_core::answer::DENY);
                test.until("the refusal lands", |_| status.borrow()["status"] == "failed");
                assert_eq!(status.borrow()["text"], "launch_review_declined");
                assert!(agy.seen().configs.is_empty(), "a denied launch never starts");
            }
            "changed" => {
                files.locked()[0].content = r#"{"hooks":[1]}"#.to_owned();
                answer_launch_review(&mut test, &parent, decision, omgui_core::answer::ALLOW_ONCE);
                test.until("the changed review refuses", |_| status.borrow()["status"] == "failed");
                assert_eq!(status.borrow()["text"], "launch_review_changed");
                assert!(agy.seen().configs.is_empty(), "a changed review never starts");
            }
            _ => {
                let (message, mut recv) = request(&parent, Operation::Cancel(child.clone()));
                test.send(message);
                assert!(matches!(recv.try_recv().unwrap(), Reply::Cancel(Ok(_))));
                let cancelled = |app: &App| app.sessions().get(&parent).and_then(|session| session.dom.get(decision))
                    .is_some_and(|card| card.str_attr(attr::STATUS) == Some("cancelled"));
                test.until("the card is cancelled", cancelled);
                assert!(agy.seen().configs.is_empty(), "a cancelled launch never starts");
            }
        }
    }
}

#[test]
fn antigravity_launch_review_settles_once_and_honours_the_timeout() {
    for by in ["user", omgui_ui_decisions::decisions::TIMEOUT_BY] {
        let mut test = crate::app::tests::TestApp::test("omp");
        let files = Arc::new(Mutex::new(vec![review_file(".agents/hooks.json", r#"{"hooks":[]}"#)]));
        let agy = add_antigravity(&mut test.app, &files);
        test.app.edit_config("interop", |config| config.interop.allow("antigravity", false, true));
        test.prompt("Parent prompt");
        let parent = test.app.sessions().active.clone().unwrap().as_str().to_owned();
        let (child, status) = delegate_antigravity(&mut test, &parent);
        test.until("the launch review card appears", |app| launch_card(app, &parent).is_some());
        let decision = launch_card(&test.app, &parent).unwrap();
        // Deny, as a timeout's default answer would.
        answer_launch_review_by(&mut test, &parent, decision, omgui_core::answer::DENY, by);
        let repeat = Answer { values: vec![omgui_core::answer::ALLOW_ONCE.to_owned()], by: "user".into(), ..Default::default() };
        let refused = omgui_ui_session::hooks::answer_delegated_question(&mut test.app, &SessionId::from(parent.as_str()), decision, &repeat);
        assert!(refused.is_some_and(|result| result.is_err()), "a second answer is refused");
        test.until("the refusal lands", |_| status.borrow()["status"] == "failed");
        assert_eq!(status.borrow()["text"], "launch_review_declined", "the first answer wins");
        assert!(agy.seen().configs.is_empty(), "the child never starts");
        assert!(test.app.sessions().get(&child).is_none());
    }
}

#[test]
fn a_resumed_delegated_child_keeps_its_private_harness_folder() {
    let test = crate::app::tests::TestApp::test("omp");
    let mut dom = Dom::new();
    dom.commit(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, [
        (attr::ID, Value::from("child")), (attr::HARNESS, Value::from("antigravity")), (attr::NODE, Value::from("testhost")),
        (attr::CREATED, Value::from(1i64)), (attr::CWD, Value::from(".")), (attr::DELEGATED_ACCESS, Value::from("ask")),
    ], ""), 1).unwrap();
    let id = SessionId::from("child");
    let target = omgui_ui_session::sessions::Target { session: &id, harness: "antigravity", capabilities: Capabilities::builder().build(), resume: true };
    let config = omgui_ui_lifecycle::sessions::config(&test.app, &target, Some(&dom));
    assert_eq!(config.private_dir, Some(test.app.services.dirs.delegated_harness("child")));
}

#[test]
fn antigravity_start_refuses_startup_files_that_appear_after_the_review() {
    let mut test = crate::app::tests::TestApp::test("omp");
    let files = Arc::new(Mutex::new(vec![review_file(".agents/hooks.json", r#"{"hooks":[]}"#)]));
    // The delegate request sees no startup files; the child's checkout has one by the time it starts.
    let agy = add_antigravity_with(&mut test.app, &files, VecDeque::from([Vec::new()]));
    test.app.edit_config("interop", |config| config.interop.allow("antigravity", false, true));
    test.prompt("Parent prompt");
    let parent = test.app.sessions().active.clone().unwrap().as_str().to_owned();
    let (child, status) = delegate_antigravity(&mut test, &parent);
    assert_eq!(launch_card(&test.app, &parent), None, "nothing to review at request time");
    test.until("the start is refused", |_| status.borrow()["status"] == "failed");
    let result = status.borrow().clone();
    assert!(result["text"].as_str().is_some_and(|text| text.contains("launch_review_changed")), "{result}");
    assert!(agy.seen().configs.is_empty(), "the harness never starts with unreviewed startup files");
    assert!(test.app.sessions().get(&child).is_none());
}

#[test]
fn claude_delivers_child_results_and_questions_after_an_approved_app_call() {
    use futures::{FutureExt, StreamExt};
    use iced_runtime::Action;
    use omgui_harness::claude::HARNESS;

    for (question, withdraw) in [(false, false), (true, false), (false, true), (true, true)] {
        let mut test = crate::app::tests::TestApp::test(HARNESS);
        let executable = test.dir.path().join("claude");
        let fixture = include_str!("../../../omgui-harness/fixtures/claude/fake-cli.sh").replacen("#!/bin/sh",
            r#"#!/bin/sh
ARGS_FILE=/dev/null
LOG_FILE="$(dirname "$0")/claude-frames"
APP_TEST=yes
APP_NATIVE=ask
APP_RELEASE_FILE="$(dirname "$0")/release-call""#, 1);
        omgui_util::exec::write_executable(&executable, fixture).unwrap();
        crate::app::tests::install_claude_fixture(&mut test);
        let adapter = target(&mut test.app);
        if question { add_omp(&mut test.app, adapter.with_question()); }
        let parent = test.session("test mcp app");
        let session = test.app.sessions().get(&parent).unwrap();
        let harness = session.harness.clone().unwrap();
        let writer = session.writer.clone().unwrap();
        let args = json!({"harness":"omp","task":"Pick a color","mode":"async","answer_by":"parent","access":"read-only"});
        let node = call(&writer, &args);
        let (message, mut reply) = request(&parent, Operation::Delegate(serde_json::from_value(args).unwrap()));
        test.send(message);
        let Reply::Delegate(Ok((child, _, _))) = reply.try_recv().unwrap() else { panic!("expected child") };
        test.until("the child result or question is ready", |app| {
            if question {
                task_job(&app.sessions().get(&parent).unwrap().dom, &child)
                    .and_then(|job| job.bool_attr(attr::WAITING_FOR_INPUT)) == Some(true)
            } else {
                app.tools().interop.pending.get(&parent).is_some_and(|queue| !queue.is_empty())
            }
        });
        let mut apps = harness.mcp_apps().unwrap();
        let mut permission = harness.mcp_app_permission().unwrap();
        let call_task = test.runtime.block_on(async {
            tokio::time::timeout(Duration::from_secs(5), async {
                let result = apps.wait_for(|apps| !apps.is_empty()).await.unwrap()[0].result;
                let caller = harness.clone();
                let task = tokio::spawn(async move { caller.call_mcp_app_tool(1, result, "refresh.weather", json!({"region":"TX"})).await });
                let ask = permission.wait_for(Option::is_some).await.unwrap().as_ref().unwrap().clone();
                harness.answer_mcp_app_permission(1, result, &ask.request_id, true).unwrap();
                task
            }).await.unwrap()
        });

        let turn = writer.with_dom(|dom| dom.get(node).unwrap().parent);
        writer.commit(Draft::set(turn, attr::STATUS, TurnStatus::Done)).unwrap();
        test.app.sessions_mut().get_mut(&parent).unwrap().dom = writer.with_dom(Dom::clone);
        let parent_id = SessionId::from(parent.as_str());
        test.app.sessions_mut().get_mut(&parent).unwrap().restart_for_access = true;
        let blocked = release_results(&mut test.app, &parent_id);
        assert!(iced_runtime::task::into_stream(blocked).is_none());
        test.app.sessions_mut().get_mut(&parent).unwrap().restart_for_access = false;
        let notice = release_results(&mut test.app, &parent_id);
        let mut stream = iced_runtime::task::into_stream(notice).expect("a child notice was scheduled");
        test.runtime.block_on(async { assert!(stream.next().now_or_never().is_none(), "the notice must wait for Claude's app reply"); });
        if withdraw {
            if question {
                let detached = detach(&mut test.app, &parent, &child);
                test.run(detached);
            } else {
                task_status(&mut test.app, &parent, &child, AccessLevel::ReadOnly).unwrap();
            }
        }
        let output = test.runtime.block_on(async {
            std::fs::write(test.dir.path().join("release-call"), "").unwrap();
            tokio::time::timeout(Duration::from_secs(5), async {
                call_task.await.unwrap().unwrap();
                stream.collect::<Vec<_>>().await
            }).await.unwrap()
        });
        for action in output {
            if let Action::Output(message) = action { test.send(message); }
        }
        let prefix = if question { "A delegated task is waiting" } else { "Delegated task result" };
        let log = test.dir.path().join("claude-frames");
        if !withdraw { test.until("Claude receives the child notice", |_| {
            std::fs::read_to_string(&log).unwrap().lines().any(|line| line.contains(prefix))
        }); }
        assert_eq!(std::fs::read_to_string(log).unwrap().lines().filter(|line| line.contains(prefix)).count(), usize::from(!withdraw));
        assert!(omgui_ui_chat::chat::draft_text(&test.app, Some(&parent_id)).is_empty());
    }
}
