use super::no_session;
use omgui_contracts::harness::{Answer, HarnessSession};
use omgui_core::{DecisionKind, Dom, DomWriter, Draft, ElementKind, MessageKind, Node, NodeId, PatchSink, Role, SessionMode, TodoState, Value, answer, attr};
use omgui_util::error::{Errc, Result, fail};

pub const PLAN_STEP: &str = "[Plan mode] Tools that change files or run commands are blocked until the user \
approves a plan. Investigate with read-only tools only, then answer with a concise numbered plan for the \
user to review. Do not make any changes yet.";

const DENY_REASON: &str = "Plan mode is read-only: write a plan for the user to review instead.";

pub fn verdict(decision: &Node) -> Option<Answer> {
    decision.is_waiting_approval().then(|| Answer {
        values: vec![answer::DENY.to_owned()],
        reason: Some(DENY_REASON.to_owned()),
        by: "plan-mode".to_owned(),
    })
}

pub fn begin(dom: &Dom, sink: &dyn PatchSink) -> Result<NodeId> {
    let root = dom.root().ok_or_else(no_session)?.id;
    sink.commit(Draft::set(root, attr::MODE, SessionMode::Plan))?;
    insert_step(sink, root, "Write and review a plan")
}

fn insert_step(sink: &dyn PatchSink, root: NodeId, text: &str) -> Result<NodeId> {
    Ok(sink.commit(Draft::insert(root, ElementKind::Todo, [(attr::STATE, Value::from(TodoState::InProgress))], text))?.node)
}

pub fn submit(sink: &dyn PatchSink, session: NodeId, step: NodeId, plan: &str) -> Result<NodeId> {
    sink.commit(Draft::set(step, attr::STATE, "done"))?;
    let attrs = [(attr::KIND, Value::from("plan")), (attr::STATUS, Value::from("waiting")), (attr::CREATED, Value::Int(omgui_util::time::now_ms()))];
    Ok(sink.commit(Draft::insert(session, ElementKind::Decision, attrs, plan))?.node)
}

pub fn is_app_plan(dom: &Dom, decision: NodeId) -> bool {
    let Some(node) = dom.get(decision) else { return false };
    node.kind == ElementKind::Decision
        && node.str_attr(attr::KIND) == Some(DecisionKind::Plan.as_str())
        && dom.root().is_some_and(|root| root.children.contains(&decision))
}

pub fn plan_text(dom: &Dom, turn: NodeId) -> Option<&str> {
    dom.children_of_kind(turn, ElementKind::Message)
        .filter(|m| m.str_attr(attr::ROLE) == Some(Role::Assistant.as_str()))
        .filter(|m| m.str_attr(attr::KIND).is_none_or(|k| k == MessageKind::Text.as_str()))
        .map(|m| m.text.trim())
        .filter(|text| !text.is_empty())
        .last()
}

pub fn open_step(dom: &Dom) -> Option<NodeId> {
    let root = dom.root()?;
    dom.children_of_kind(root.id, ElementKind::Todo)
        .filter(|t| t.str_attr(attr::STATE) == Some(TodoState::InProgress.as_str()))
        .last()
        .map(|t| t.id)
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Verdict {
    Approve,
    Edit(String),
    Reject(String),
}

pub enum Outcome {
    Execute { prompt: String },
    Revise { prompt: String, step: NodeId },
}

pub async fn answer_plan(session: &dyn HarnessSession, dom: &Dom, sink: &dyn PatchSink, decision: NodeId, by: &str, verdict: Verdict) -> Result<Outcome> {
    if !is_app_plan(dom, decision) {
        return fail(Errc::InvalidArgument, format!("{decision} is not a plan review the app raised"));
    }
    let root = dom.root().ok_or_else(no_session)?.id;
    let (value, reason) = match &verdict {
        Verdict::Approve => (answer::APPROVE, None),
        Verdict::Edit(edited) => (answer::EDIT, Some(edited.as_str())),
        Verdict::Reject(feedback) => (answer::REJECT, Some(feedback.as_str())),
    };
    DomWriter::new(sink).answer(decision, vec![Value::from(value)], by, reason)?;
    let plan = match verdict {
        Verdict::Reject(feedback) => {
            let step = insert_step(sink, root, "Revise the plan")?;
            let prompt = format!("The user rejected the plan. Feedback: {feedback}\nRevise the plan.");
            return Ok(Outcome::Revise { prompt, step });
        }
        Verdict::Edit(edited) => edited,
        Verdict::Approve => dom.get(decision).map(|d| d.text.clone()).unwrap_or_default(),
    };
    match session.set_mode(SessionMode::Normal).await {
        Err(error) if error.code != Errc::Unsupported => return Err(error),
        _ => {}
    }
    sink.commit(Draft::set(root, attr::MODE, SessionMode::Normal))?;
    Ok(Outcome::Execute { prompt: format!("The user approved this plan. Carry it out now.\n\n{plan}") })
}
