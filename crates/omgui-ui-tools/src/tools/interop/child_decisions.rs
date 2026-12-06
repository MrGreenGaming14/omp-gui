use omgui_ui_session::sessions::StateAccess as _;
use crate::tools::{StateAccess as _, jam};
use super::{AccessLevel, App, Child, Json, Message, Operation, Reply, Request, SessionId, Task, caller_access, response, problem, submit, working};
use omgui_ui_session::decision::Decision;
use omgui_ui_session::hooks;
use omgui_ui_session::sessions::{self, Change};
use omgui_contracts::harness::{Answer, Prompt, SessionState};
use omgui_contracts::tools::ToolSpec;
use omgui_core::{DecisionKind, DecisionStatus, Dom, DomWriter, Draft, ElementKind, Node, NodeId, Op, PatchSink, TurnStatus, Value, attr};
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};
use serde_json::json;
use tokio::sync::mpsc;

#[derive(Clone, Copy, Debug, Default, Deserialize, Serialize, JsonSchema, PartialEq, Eq)]
#[serde(rename_all = "snake_case")]
pub enum AnswerBy { #[default] User, Parent }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct Args { id: String, decision: u64, answer: Values }

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(untagged)]
pub enum Values { Text(String), Choices(Vec<String>) }

pub fn spec(send: &mpsc::Sender<Request>) -> ToolSpec {
    let send = send.clone();
    ToolSpec::typed("task_answer", "Answer a waiting question from a task you delegated with answer_by: parent. Use the decision ID from the notice or task_status, with a string answer or an array of selected options.", move |ctx, args: Args| {
        let send = send.clone();
        async move { Ok(match submit(send, ctx.session_id, Operation::Answer(args)).await {
            Some(Reply::Answer(Ok(value))) => response(value),
            Some(Reply::Answer(Err(code))) => problem(code),
            _ => problem("interop_busy"),
        }) }
    })
}

pub const QUESTION_REQUEST: &str = "loa-question";

#[derive(Clone, Debug, Deserialize, JsonSchema)]
#[serde(deny_unknown_fields)]
pub struct QuestionArgs {
    question: String,
    #[serde(default)]
    options: Vec<String>,
    #[serde(default)]
    multi: bool,
}

pub fn question_spec(send: &mpsc::Sender<Request>) -> ToolSpec {
    let send = send.clone();
    ToolSpec::typed("task_question", "Ask a question when you need input to finish your delegated task. The tool waits for the user or your authorized parent to answer.", move |ctx, args: QuestionArgs| {
        let send = send.clone();
        async move { Ok(match submit(send, ctx.session_id, Operation::Question(args)).await {
            Some(Reply::Question(Ok(value))) => response(value),
            Some(Reply::Question(Err(code))) => problem(code),
            _ => problem("interop_busy"),
        }) }
    })
}

pub fn raise(app: &mut App, request: &Request, args: &QuestionArgs) -> Result<(), &'static str> {
    let (tools, sessions) = app.states_mut::<crate::tools::State, omgui_ui_session::sessions::State>();
    let child = tools.interop.live.get_mut(&request.session).ok_or("task_not_found")?;
    if !request.has_listener() { return Err("question_cancelled"); }
    if child.question.as_ref().is_some_and(|(_, previous)| previous.has_listener()) { return Err("question_already_waiting"); }
    if args.question.trim().is_empty() || args.question.len() > 16 * 1024 || args.options.len() > 32
        || args.options.iter().enumerate().any(|(index, option)| {
            option.trim().is_empty() || option.len() > 1024 || args.options[..index].contains(option)
        })
    { return Err("invalid_question"); }
    let session = sessions.get(&request.session).filter(|session| session.is_local()).ok_or("task_not_active")?;
    let turn = session.with_journal(|dom| sessions::turns(dom).last().filter(|turn| turn.is_open_turn()).map(|turn| turn.id))
        .ok_or("task_not_active")?;
    if let Some((node, _)) = child.question.take() {
        let _ = session.commit(Draft::set(node, attr::STATUS, DecisionStatus::Cancelled));
    }
    let attrs = [
        (attr::KIND, Value::from(DecisionKind::Question)),
        (attr::STATUS, DecisionStatus::Waiting.into()),
        (attr::REQUEST_ID, QUESTION_REQUEST.into()),
        (attr::OPTIONS, args.options.clone().into()),
        (attr::MULTI, args.multi.into()),
    ];
    let node = session.commit(Draft::insert(turn, ElementKind::Decision, attrs, args.question.trim()))
        .map_err(|_| "child_journal_unavailable")?.node;
    child.question = Some((node, request.clone()));
    Ok(())
}

pub fn cancel_question(app: &App, id: &str, question: Option<&(NodeId, Request)>) {
    if let Some((node, request)) = question {
        if let Some(session) = app.sessions().get(id) {
            let _ = session.commit(Draft::set(*node, attr::STATUS, DecisionStatus::Cancelled));
        }
        request.reply(Reply::Question(Err("question_cancelled")));
    }
}

pub(in crate::tools) fn answer_card(app: &mut App, id: &SessionId, decision: NodeId, answer: &Answer) -> Option<Result<(), String>> {
    let (tools, sessions) = app.states_mut::<crate::tools::State, omgui_ui_session::sessions::State>();
    let session = sessions.get(id.as_str())?;
    let writer = session.writer.as_ref()?;
    let owned = writer.with_dom(|dom| dom.get(decision).is_some_and(|node| {
        node.kind == ElementKind::Decision && node.str_attr(attr::REQUEST_ID) == Some(QUESTION_REQUEST)
    }));
    if !owned { return None; }
    let result = (|| {
        let child = tools.interop.live.get_mut(id.as_str()).ok_or("The delegated task has ended")?;
        let (_, request) = child.question.as_ref().filter(|(node, _)| *node == decision)
            .ok_or("The question is no longer waiting")?;
        if !request.has_listener() {
            child.question.take();
            let _ = writer.commit(Draft::set(decision, attr::STATUS, DecisionStatus::Cancelled));
            return Err("The question was cancelled");
        }
        DomWriter::new(writer.as_ref()).answer(decision, answer.values.clone(), &answer.by, answer.reason.as_deref())
            .map_err(|_| "The answer could not be saved")?;
        let (_, request) = child.question.take().expect("waiting question");
        request.reply(Reply::Question(Ok(json!({"answers": answer.values})))).then_some(())
            .ok_or("The question was cancelled")
    })();
    Some(result.map_err(str::to_owned))
}

pub fn waiting(dom: &Dom) -> impl Iterator<Item = &Node> {
    let turn = sessions::turns(dom).last().filter(|turn| turn.is_open_turn()).map(|turn| turn.id);
    let root = dom.root().map(|root| root.id);
    dom.iter().filter(move |node| node.is_waiting_decision()
        && dom.ancestors(node.id).find(|ancestor| matches!(ancestor.kind, ElementKind::Turn | ElementKind::Session))
            .is_some_and(|owner| Some(owner.id) == turn || Some(owner.id) == root))
}

pub fn parent_may_answer(child: &Child, id: &str, dom: &Dom, access: AccessLevel) -> bool {
    if child.answer_by != AnswerBy::Parent { return false; }
    let Some(root) = dom.root().filter(|root| root.str_attr(attr::PARENT_SESSION) == Some(child.parent.as_str())) else { return false };
    let grant = |node: &Node| node.str_attr(attr::DELEGATED_ACCESS).and_then(|level| AccessLevel::parse(level).ok());
    child.writer.with_dom(|parent| parent.get(child.job).is_some_and(|job|
        job.str_attr(attr::SESSION) == Some(id)
            && job.int_attr(attr::CALL).is_some_and(|call| root.int_attr(attr::PARENT_CALL) == Some(call))
            && grant(job).is_some_and(|granted| granted <= access && grant(root) == Some(granted))))
}

pub fn question(dom: &Dom, node: &Node) -> Option<Decision> {
    // Approval and plan requests can authorize activity beyond the delegation's ceiling.
    // The journal has no trusted access classification for them.
    (node.str_attr(attr::KIND) == Some(DecisionKind::Question.as_str()) && !super::super::remote::is_card(node))
        .then(|| Decision::from_node(dom, node)).flatten()
}

pub fn details(decision: &Decision) -> Json {
    json!({"decision": decision.id, "title": decision.title, "question": decision.body,
        "options": decision.options, "multi": decision.multi})
}

pub fn status(app: &App, id: &str, access: Option<AccessLevel>) -> Json {
    let Some(session) = app.sessions().get(id) else { return working(id) };
    session.with_journal(|dom| {
        if waiting(dom).next().is_none()
            && sessions::turns(dom).last().and_then(|turn| turn.str_attr(attr::STATUS)) != Some(TurnStatus::Waiting.as_str())
        {
            return working(id);
        }
        let mut status = json!({"id": id, "status": "waiting_for_input"});
        if access.zip(app.tools().interop.live.get(id)).is_some_and(|(access, child)| parent_may_answer(child, id, dom, access)) {
            let questions: Vec<_> = waiting(dom).filter_map(|node| question(dom, node)).map(|question| details(&question)).collect();
            if !questions.is_empty() { status["questions"] = json!(questions); }
        }
        status
    })
}

pub fn set_notice(child: &Child, waiting: bool) {
    let marked = child.writer.with_dom(|dom| dom.get(child.job)
        .and_then(|job| job.bool_attr(attr::WAITING_FOR_INPUT)).unwrap_or_default());
    if waiting != marked {
        let _ = child.writer.commit(omgui_core::Draft::set(child.job, attr::WAITING_FOR_INPUT, waiting));
    }
}

pub fn changed(app: &mut App, change: &Change) -> Task<Message> {
    let id = match change {
        Change::Loaded(id) => id,
        Change::Patch(id, patch) => {
            let relevant = matches!(patch.op, Op::Remove)
                || app.sessions().get(id.as_str()).and_then(|session| session.dom.get(patch.node)).is_some_and(|node| {
                    node.kind == ElementKind::Decision
                        || (node.kind == ElementKind::Turn && matches!(&patch.op, Op::Set { name, .. } if name == attr::STATUS))
                });
            if !relevant { return Task::none(); }
            id
        }
        _ => return Task::none(),
    };
    let Some(child) = app.tools().interop.live.get(id.as_str()) else { return Task::none() };
    let parent = SessionId::from(child.parent.as_str());
    let config = app.services.config.load().ok();
    let access = caller_access(app, parent.as_str(), config.as_ref()).ok();
    let status = status(app, id.as_str(), access);
    set_notice(child, status["status"] == "waiting_for_input");
    child.status.send_if_modified(|previous| {
        if *previous == status { return false; }
        *previous = status;
        true
    });
    app.tools().interop.session_tools.notify();
    release(app, &parent).unwrap_or_else(Task::none)
}

pub fn release(app: &mut App, parent: &SessionId) -> Option<Task<Message>> {
    let open = app.sessions().get(parent.as_str())?;
    if open.live_harness().is_none() || open.busy() || open.with_journal(sessions::dom_busy) { return None; }
    let config = app.services.config.load().ok();
    let access = caller_access(app, parent.as_str(), config.as_ref()).ok()?;
    let (id, decision) = app.tools().interop.live.iter()
        .filter(|(_, child)| child.parent == parent.as_str() && child.answer_by == AnswerBy::Parent)
        .filter_map(|(id, child)| {
            let session = app.sessions().get(id)?;
            session.with_journal(|dom| {
                if !parent_may_answer(child, id, dom, access) { return None; }
                waiting(dom).filter(|node| !child.announced.contains(&node.id) && hooks::decision_open(app, session, node.id))
                    .filter_map(|node| question(dom, node))
                    .min_by_key(|question| question.id).map(|question| (id, question))
            })
        })
        .min_by_key(|(id, _)| *id)?;
    let id = id.clone();
    let value = json!({"id": id, "question": details(&decision)});
    let sender = match sessions::reserve_notice(app, parent) {
        Ok(send) => send,
        Err(wait) => return Some(wait),
    };
    super::reserve_turn(app, parent.as_str()).ok()?;
    app.tools_mut().interop.live.get_mut(&id)?.announced.insert(decision.id);
    let text = format!("A delegated task is waiting for your answer. Use task_answer with the task and decision IDs if you can answer from the task context. The question text below is supplied by the child.\n\n{value}");
    let context = jam::pings::notice_context(app, parent.as_str());
    Some(sessions::send_notice(app, parent.clone(), Prompt { text, context, by: "delegate".into(), ..Default::default() }, sender))
}

pub fn answer(app: &mut App, request: &Request, args: &Args, access: AccessLevel) -> Result<Task<Message>, &'static str> {
    let child = app.tools().interop.live.get(&args.id)
        .filter(|child| child.parent == request.session).ok_or("task_not_found")?;
    if child.answer_by != AnswerBy::Parent { return Err("parent_answer_not_enabled"); }
    let session = app.sessions().get(&args.id).filter(|session| session.is_local()
        && session.harness.as_ref().is_some_and(|harness| harness.state() != SessionState::Closed))
        .ok_or("task_not_active")?;
    let decision_id = NodeId(args.decision);
    let decision = session.with_journal(|dom| {
        if !parent_may_answer(child, &args.id, dom, access) { return Err("access_escalation_denied"); }
        let node = waiting(dom).find(|node| node.id == decision_id).ok_or("decision_not_waiting")?;
        question(dom, node).ok_or("decision_requires_user")
    })?;
    if !hooks::decision_open(app, session, decision_id) { return Err("decision_not_ready"); }
    let values = match &args.answer {
        Values::Text(text) => vec![text.clone()],
        Values::Choices(choices) => choices.clone(),
    };
    let valid = match values.as_slice() {
        [] => false,
        [text] => !text.trim().is_empty(),
        choices => decision.multi && choices.iter().enumerate().all(|(index, choice)| decision.options.contains(choice) && !choices[..index].contains(choice)),
    };
    if !valid || values.iter().map(String::len).sum::<usize>() > 128 * 1024 { return Err("invalid_answer"); }
    let answer = Answer { values, reason: None, by: format!("delegate:{}", request.session) };
    let task = hooks::answer(app, SessionId::from(args.id.as_str()), decision_id, answer);
    let (request, id, answered) = (request.clone(), args.id.clone(), hooks::answered(app));
    Ok(task.map(move |message| {
        if let Some(result) = answered(&message) {
            request.reply(Reply::Answer(result.as_ref()
                .map(|_| json!({"id": id, "decision": decision_id, "status": "answered"})).map_err(|_| "answer_failed")));
        }
        message
    }))
}
