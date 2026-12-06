//! A delegated launch whose harness reports repository files it would run at startup without asking.
//! The user approves those files in the parent session before the child starts.

use std::path::PathBuf;
use std::sync::Arc;

use iced::Task;
use omgui_bus::SessionId;
use omgui_contracts::harness::{Adapter, Answer, LaunchReviewFile, Prompt, SessionConfig, same_launch_review};
use omgui_core::{DecisionKind, DecisionStatus, DomWriter, Draft, ElementKind, JobStatus, NodeId, PatchSink, Value, answer, attr};
use omgui_ui_core::app::{App, Message};
use omgui_ui_session::sessions::StateAccess as _;
use omgui_ui_session::sessions;
use omgui_util::time::now_ms;
use tokio::sync::mpsc;

use crate::tools::StateAccess as _;

use super::{Isolation, Operation, ParentJournal, Request, finish, start_child};

pub(super) const REQUEST: &str = "loa-launch-review";
const ANSWERED: &str = "The launch review is already answered";
const TITLE: &str = "Repository startup files";
const DEFAULT_TIMEOUT_MS: i64 = 300_000;

/// A validated delegation waiting for the user to approve the files its harness would run at startup.
pub(super) struct Pending {
    pub parent: String,
    pub id: String,
    pub decision: NodeId,
    pub harness: String,
    pub adapter: Arc<dyn Adapter>,
    pub isolation: Isolation,
    /// The checkout `start_child` moves the child into, relative to the parent's folder (see `repository_checkout`).
    pub dir: Option<String>,
    pub call: NodeId,
    pub title: String,
    pub config: SessionConfig,
    pub prompt: Prompt,
    pub cwd: PathBuf,
    pub files: Vec<LaunchReviewFile>,
    pub answer: Option<Vec<String>>,
}

impl Pending {
    fn allowed(&self) -> bool {
        matches!(self.answer.as_deref(), Some([value]) if *value == answer::ALLOW_ONCE || *value == answer::ALLOW_SESSION)
    }
}

/// Shows `files` in the parent session's open turn and returns the approval card's node.
pub(super) fn raise(app: &App, writer: &ParentJournal, parent: &str, harness: &str, files: &[LaunchReviewFile]) -> Result<NodeId, &'static str> {
    if app.sessions().get(parent).is_none() { return Err("parent_not_active"); }
    let label = app.services.harnesses.label(harness).to_owned();
    let timeout = app.services.config.load().ok()
        .and_then(|config| config.unattended.approval)
        .map_or(DEFAULT_TIMEOUT_MS, |default| i64::try_from(default.timeout_secs.saturating_mul(1000)).unwrap_or(i64::MAX));
    let owner = writer.with_dom(|dom| sessions::turns(dom).last().filter(|turn| turn.is_open_turn()).map(|turn| turn.id)
        .or_else(|| dom.root().map(|root| root.id))).ok_or("parent_not_active")?;
    let attrs = [
        (attr::KIND, Value::from(DecisionKind::Approval)),
        (attr::STATUS, DecisionStatus::Waiting.into()),
        (attr::REQUEST_ID, REQUEST.into()),
        (attr::HARNESS, harness.into()),
        (attr::TITLE, TITLE.into()),
        (attr::TIMEOUT_MS, timeout.into()),
        (attr::DEFAULT, Value::List(vec![answer::DENY.into()])),
        (attr::CREATED, now_ms().into()),
    ];
    writer.commit(Draft::insert(owner, ElementKind::Decision, attrs, body(&label, files)))
        .map(|patch| patch.node).map_err(|_| "parent_journal_unavailable")
}

fn body(label: &str, files: &[LaunchReviewFile]) -> String {
    let mut body = format!("{label} will run these repository files when it starts, without asking.");
    for file in files {
        body.push_str(&format!("\n\n`{}`\n\n```\n{}\n```", file.path.display(), file.content.trim_end_matches('\n')));
    }
    body
}

fn waiting(app: &App, parent: &str, decision: NodeId) -> Option<String> {
    app.tools().interop.launches.iter()
        .find(|(_, pending)| pending.parent == parent && pending.decision == decision)
        .map(|(id, _)| id.clone())
}

/// Answers the launch-review card. The queued internal request settles the launch, so a feed resync can't strand it.
pub(crate) fn answer_card(app: &mut App, id: &SessionId, decision: NodeId, reply: &Answer) -> Option<Result<(), String>> {
    let writer = app.sessions().get(id.as_str()).and_then(|session| session.writer.clone())?;
    let owned = writer.with_dom(|dom| dom.get(decision).is_some_and(|node|
        node.kind == ElementKind::Decision && node.str_attr(attr::REQUEST_ID) == Some(REQUEST)));
    if !owned { return None; }
    let result = (|| {
        let child = waiting(app, id.as_str(), decision).ok_or("The launch review is no longer waiting")?;
        if app.tools().interop.launches.get(&child).is_some_and(|pending| pending.answer.is_some()) { return Err(ANSWERED); }
        let open = writer.with_dom(|dom| dom.get(decision).is_some_and(|node| node.str_attr(attr::STATUS) == Some(DecisionStatus::Waiting.as_str())));
        if !open { return Err("The launch review is no longer waiting"); }
        enqueue(app, &child).map_err(|()| "interop_busy")?;
        DomWriter::new(writer.as_ref()).answer(decision, reply.values.clone(), &reply.by, reply.reason.as_deref())
            .map_err(|_| "The answer could not be saved")?;
        if let Some(pending) = app.tools_mut().interop.launches.get_mut(&child) { pending.answer = Some(reply.values.clone()); }
        Ok(())
    })();
    Some(result.map_err(str::to_owned))
}

/// Queues the launch's settlement on the interop request channel, even if the ordinary queue is full.
fn enqueue(app: &App, child: &str) -> Result<(), ()> {
    let send = app.tools().interop.send.clone();
    let request = Request { session: child.to_owned(), operation: Operation::LaunchReview(child.to_owned()), reply: Default::default(), retries: 0 };
    match send.try_send(request) {
        Ok(()) => Ok(()),
        Err(mpsc::error::TrySendError::Full(request)) => match tokio::runtime::Handle::try_current() {
            Ok(runtime) => { runtime.spawn(async move { let _ = send.send(request).await; }); Ok(()) }
            Err(_) => Err(()),
        },
        Err(mpsc::error::TrySendError::Closed(_)) => Err(()),
    }
}

/// Removes the waiting launch and settles it: an allowed review re-checks the files and starts the child, anything else refuses it.
pub(crate) fn settle(app: &mut App, id: &str) -> Task<Message> {
    let Some(pending) = app.tools_mut().interop.launches.remove(id) else { return Task::none() };
    resolve(app, pending)
}

fn resolve(app: &mut App, pending: Pending) -> Task<Message> {
    if !pending.allowed() { return finish(app, &pending.id, JobStatus::Error, "launch_review_declined".into()); }
    match pending.adapter.launch_review(&pending.cwd) {
        Ok(files) if same_launch_review(&files, &pending.files) => {}
        _ => return finish(app, &pending.id, JobStatus::Error, "launch_review_changed".into()),
    }
    let live = app.tools().interop.live.get(&pending.id).is_some_and(|child| child.parent == pending.parent);
    if !live { return Task::none(); }
    if app.sessions().starting.is_some() { return finish(app, &pending.id, JobStatus::Error, "session_starting".into()); }
    let start = start_child(app, &pending.isolation, pending.dir, &pending.parent, pending.call, &pending.title, Arc::clone(&pending.adapter), pending.files);
    sessions::spawn(app, sessions::Spawn {
        id: SessionId::from(pending.id.as_str()), harness: pending.harness, start,
        prompt: Some(pending.prompt), delegated: Some((pending.config, pending.parent)),
    })
}

/// Drops a waiting launch for a cancelled child and cancels its card.
pub(crate) fn cancel(app: &mut App, parent: &str, id: &str) -> bool {
    if !app.tools().interop.launches.get(id).is_some_and(|pending| pending.parent == parent) { return false; }
    let Some(pending) = app.tools_mut().interop.launches.remove(id) else { return false };
    if let Some(writer) = app.sessions().get(parent).and_then(|session| session.writer.clone()) {
        let _ = writer.commit(Draft::set(pending.decision, attr::STATUS, DecisionStatus::Cancelled));
    }
    true
}
