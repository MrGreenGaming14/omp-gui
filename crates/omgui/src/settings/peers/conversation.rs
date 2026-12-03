mod poll;
mod view;

use std::collections::HashMap;
use std::path::PathBuf;
use std::time::{Duration, Instant};

use iced::widget::text_editor;
use iced::{Element, Subscription, Task};
use omgui_p2p::{AgentDecision, AgentReceipt, AgentReply, AgentRequest, AgentSubmission, ClientResult, ClientSubmission, Node, NodeId, RunPhase};
use omgui_trust::Action;
use omgui_util::text::random_hex;
use omgui_util::time::now_ms;

use crate::app::{App, Message};
use crate::kit::dialogs;
use crate::shell;

use poll::{DecisionState, Sample, Watch};

const MAX_ATTACHMENTS: usize = 4;
const FRESH_FOR: Duration = Duration::from_secs(25);
type Answer<T> = Result<T, String>;

#[derive(Clone, Copy, Debug)]
pub enum AttachmentKind { Portable, SourceOnly }

#[derive(Default)]
pub(crate) struct State {
    generation: u64,
    conversation: Option<Conversation>,
}

struct Conversation {
    peer: NodeId,
    requests: Vec<ClientSubmission>,
    selected: Option<String>,
    selection: u64,
    watches: HashMap<String, Watch>,
    draft: text_editor::Content,
    attachments: Vec<PathBuf>,
    source: Option<PathBuf>,
    confirm_source_revocation: Option<String>,
    revoking_source: Option<String>,
    source_access: Option<Answer<bool>>,
    summarizing_source: Option<String>,
    source_summary: Option<(String, Answer<String>)>,
    chooser: bool,
    queuing: bool,
    delivering: Option<String>,
    failed_delivery: HashMap<String, String>,
    rights: Option<Vec<Action>>,
    rights_checked: Option<Instant>,
    connection_error: Option<String>,
    local_error: Option<String>,
    polling: bool,
    next_poll: Instant,
    failures: u32,
}

#[derive(Clone, Debug)]
pub enum Msg {
    Close,
    Tick,
    Refresh,
    Edit(text_editor::Action),
    Attach(AttachmentKind),
    RemoveAttachment(usize),
    RemoveSource,
    ConfirmSourceRevocation(Option<String>),
    RevokeSource(String),
    SummarizeSource(String),
    Submit,
    Select(String),
    RetryDelivery(String),
    RepairResult { run: String, pin: omgui_p2p::HistoryHash },
    Answer { run: String, decision: String, allow: bool },
    Filename { run: String, name: String, value: String },
    Download { run: String, name: String },
    Finished { generation: u64, peer: NodeId, result: Completion },
}

#[derive(Clone, Debug)]
pub enum Completion {
    Attachment(AttachmentKind, Answer<Option<PathBuf>>),
    SourceRevoked(String, Answer<()>),
    SourceSummarized(String, Answer<String>),
    Queued(Answer<String>, u64),
    Delivered(String, Answer<AgentReceipt>),
    Polled(Box<Sample>),
    Answered { run: String, decision: String, result: Answer<bool> },
    Results(String, Answer<Vec<ClientResult>>),
    Destination { run: String, name: String, selection: u64, result: Answer<Option<PathBuf>> },
    Saved { run: String, name: String, result: Answer<PathBuf> },
}

fn own(msg: Msg) -> Message { super::own(super::Msg::Conversation(msg)) }

pub(super) fn open(app: &mut App, peer: NodeId) -> Task<Message> {
    let Some(node) = app.services.peer.get() else {
        app.notify("The peer node isn't running");
        return Task::none();
    };
    if app.peers.conversation.conversation.as_ref().is_some_and(|c| c.peer == peer) {
        return drive(app, true);
    }
    if let Err(error) = node.set_active_client_agent(Some(peer)) {
        app.notify(format!("Can't remember this personal agent: {error}"));
    }
    let mut conversation = Conversation::new(peer);
    match node.active_client_submission(peer) {
        Ok(saved) => conversation.selected = saved,
        Err(error) => conversation.local_error = Some(format!("Can't restore the selected request: {error}")),
    }
    conversation.reload(&node);
    let state = &mut app.peers.conversation;
    state.generation += 1;
    state.conversation = Some(conversation);
    drive(app, true)
}

pub(super) fn reset(app: &mut App) {
    let state = &mut app.peers.conversation;
    state.conversation = None;
    state.generation += 1;
}

pub(super) fn dismiss(app: &mut App) {
    if app.peers.conversation.conversation.is_none() { return; }
    reset(app);
    if let Some(node) = app.services.peer.get()
        && let Err(error) = node.set_active_client_agent(None)
    {
        app.notify(format!("Can't clear the active personal agent: {error}"));
    }
}

fn visible(app: &App) -> bool {
    app.peers.conversation.conversation.is_some() && app.shell.windows.overlay.is_none() && shell::screen_is(app, super::SCREEN)
}

pub(super) fn subscription(app: &App) -> Subscription<Message> {
    if visible(app) || app.peers.conversation.conversation.as_ref().is_some_and(Conversation::pending) {
        iced::time::every(Duration::from_millis(500)).map(|_| own(Msg::Tick))
    } else {
        Subscription::none()
    }
}

pub(super) fn view(app: &App) -> Option<Element<'_, Message>> {
    app.peers.conversation.conversation.as_ref().map(|c| view::conversation(app, c).map(own))
}

fn work(generation: u64, peer: NodeId, task: impl Future<Output = Completion> + Send + 'static) -> Task<Message> {
    Task::perform(task, move |result| own(Msg::Finished { generation, peer, result }))
}

impl Conversation {
    fn new(peer: NodeId) -> Self {
        Self {
            peer, requests: Vec::new(), selected: None, selection: 0, watches: HashMap::new(),
            draft: text_editor::Content::new(), attachments: Vec::new(), chooser: false, queuing: false,
            source: None, confirm_source_revocation: None, revoking_source: None, source_access: None,
            summarizing_source: None, source_summary: None,
            delivering: None, failed_delivery: HashMap::new(), rights: None, rights_checked: None, connection_error: None,
            local_error: None, polling: false, next_poll: Instant::now(), failures: 0,
        }
    }

    fn reload(&mut self, node: &Node) {
        match node.client_submissions(self.peer) {
            Ok(requests) => {
                self.requests = requests;
                if self.selected().is_none() {
                    // The SDK lists oldest first; an explicit earlier selection still wins.
                    let latest = self.requests.last().map(|s| s.submission_id.clone());
                    self.select(node, latest);
                } else {
                    self.refresh_source_access(node);
                }
            }
            Err(error) => self.local_error = Some(format!("Can't read requests on this device: {error}")),
        }
    }

    fn select(&mut self, node: &Node, id: Option<String>) {
        if self.selected == id { return; }
        if let Err(error) = node.set_active_client_submission(self.peer, id.as_deref()) {
            self.local_error = Some(format!("Can't remember the selected request: {error}"));
        }
        self.selected = id;
        self.selection += 1;
        self.confirm_source_revocation = None;
        self.refresh_source_access(node);
        self.next_poll = Instant::now();
    }

    fn refresh_source_access(&mut self, node: &Node) {
        self.source_access = self.selected().filter(|request| request.source_only)
            .map(|request| node.source_is_revoked(self.peer, &request.submission_id).map_err(|error| error.to_string()));
    }

    fn selected(&self) -> Option<&ClientSubmission> {
        let id = self.selected.as_deref()?;
        self.requests.iter().find(|s| s.submission_id == id)
    }

    fn active_run(&self) -> Option<&str> { self.selected()?.run_id.as_deref() }

    fn pending(&self) -> bool { self.requests.iter().any(|request| request.run_id.is_none()) }

    fn live_rights(&self) -> Option<&[Action]> {
        self.rights.as_deref().filter(|_| self.rights_checked.is_some_and(|at| at.elapsed() < FRESH_FOR))
    }

    fn has(&self, action: Action) -> bool { self.live_rights().is_some_and(|rights| rights.contains(&action)) }

    fn can_queue(&self) -> bool {
        self.live_rights().is_none_or(|rights| rights.contains(&Action::Submit)) && !self.queuing && !self.chooser
    }

    fn can_attach(&self, kind: AttachmentKind) -> bool {
        self.can_queue() && self.source.is_none() && match kind {
            AttachmentKind::Portable => self.attachments.len() < MAX_ATTACHMENTS,
            AttachmentKind::SourceOnly => self.attachments.is_empty(),
        }
    }

    fn can_revoke_source(&self, id: &str) -> bool {
        self.revoking_source.is_none() && matches!(self.source_access, Some(Ok(false)))
            && self.selected().is_some_and(|request| request.source_only && request.submission_id == id)
    }

    fn can_summarize_source(&self, request: &ClientSubmission) -> bool {
        self.selected.as_deref() == Some(request.submission_id.as_str()) && request.source_only && request.run_id.is_some()
            && matches!(self.source_access, Some(Ok(false))) && self.revoking_source.is_none()
            && self.confirm_source_revocation.is_none() && self.summarizing_source.is_none()
            && self.has(Action::Submit) && self.has(Action::Run)
    }

    fn can_decide(&self, run: &str, watch: &Watch, attempt: &str, decision: &AgentDecision) -> bool {
        self.active_run() == Some(run) && self.has(Action::Read) && self.has(Action::Approve) && watch.current() && watch.answering.is_none()
            && watch.state.as_ref().is_some_and(|state| matches!(state.phase(), RunPhase::Assigned | RunPhase::Running) && state.attempt_id == attempt)
            && decision.expires_ms > now_ms()
            && matches!(watch.decisions.get(&decision.decision_id), Some(DecisionState::Pending))
    }

    fn can_download(&self, run: &str, watch: &Watch, name: &str) -> bool {
        self.active_run() == Some(run) && self.has(Action::Read) && watch.current()
            && watch.state.as_ref().is_some_and(|state| state.phase() == RunPhase::Completed)
            && watch.saving.is_none()
            && omgui_p2p::is_portable_filename(watch.filename(name))
            && watch.results.as_ref().is_some_and(|items| items.iter().any(|item| item.name == name && item.saved.is_none()))
    }
}

fn drive(app: &mut App, force: bool) -> Task<Message> {
    let showing = visible(app);
    let Some(node) = app.services.peer.get() else { return Task::none(); };
    let generation = app.peers.conversation.generation;
    let Some(c) = app.peers.conversation.conversation.as_mut() else { return Task::none(); };
    if force { c.next_poll = Instant::now(); }
    let mut tasks = Task::none();
    if !c.polling && (showing || c.pending()) && Instant::now() >= c.next_poll {
        let request = if showing {
            c.active_run().map(str::to_owned).map(|run| c.watches.entry(run.clone()).or_default().request(run))
        } else { None };
        c.polling = true;
        let peer = c.peer;
        let remote = node.clone();
        tasks = work(generation, peer, async move { Completion::Polled(Box::new(poll::refresh(remote, peer, request).await)) });
    }
    if c.has(Action::Submit) && c.delivering.is_none()
        && let Some(request) = c.requests.iter().find(|s| s.run_id.is_none() && !c.failed_delivery.contains_key(&s.submission_id))
    {
        let id = request.submission_id.clone();
        c.delivering = Some(id.clone());
        let peer = c.peer;
        let remote = node.clone();
        tasks = Task::batch([tasks, work(generation, peer, async move {
            let result = remote.deliver_client_submission(peer, &id).await.map_err(|error| error.to_string());
            Completion::Delivered(id, result)
        })]);
    }
    if showing && c.has(Action::Read) && let Some(run) = c.active_run().map(str::to_owned)
        && let Some(watch) = c.watches.get_mut(&run) && watch.can_list_results()
    {
        let state = watch.state.as_ref().expect("completed state for result files").clone();
        watch.listing = true;
        let peer = c.peer;
        tasks = Task::batch([tasks, work(generation, peer, async move {
            let result = node.client_results(peer, &state).await.map_err(|error| error.to_string());
            Completion::Results(run, result)
        })]);
    }
    tasks
}

pub(super) fn update(app: &mut App, msg: Msg) -> Task<Message> {
    match msg {
        Msg::Close => return Task::none(), // The Peers shell closes the screen and dismisses its state.
        Msg::Tick => return drive(app, false),
        Msg::Finished { generation, peer, result } => return finished(app, generation, peer, result),
        _ => {}
    }
    let Some(node) = app.services.peer.get() else { return Task::none(); };
    let generation = app.peers.conversation.generation;
    let Some(c) = app.peers.conversation.conversation.as_mut() else { return Task::none(); };
    let peer = c.peer;
    match msg {
        Msg::Refresh => {
            c.local_error = None;
            c.reload(&node);
            if let Some(run) = c.active_run().map(str::to_owned) && let Some(watch) = c.watches.get_mut(&run) {
                watch.results_error = None;
            }
            drive(app, true)
        }
        Msg::Edit(action) if !c.queuing => { c.draft.perform(action); Task::none() }
        Msg::Attach(kind) if c.can_attach(kind) => {
            c.chooser = true;
            c.local_error = None;
            let start = app.shell.workspace.cwd.clone();
            work(generation, peer, async move { Completion::Attachment(kind, dialogs::open_file(start, "*").await) })
        }
        Msg::RemoveAttachment(index) if !c.queuing && index < c.attachments.len() => {
            c.attachments.remove(index);
            Task::none()
        }
        Msg::RemoveSource if !c.queuing && !c.chooser => {
            c.source = None;
            Task::none()
        }
        Msg::ConfirmSourceRevocation(id) => {
            c.confirm_source_revocation = id.filter(|id| c.can_revoke_source(id));
            Task::none()
        }
        Msg::RevokeSource(id) if c.confirm_source_revocation.as_deref() == Some(id.as_str()) && c.can_revoke_source(&id) => {
            c.confirm_source_revocation = None;
            c.revoking_source = Some(id.clone());
            c.local_error = None;
            work(generation, peer, async move {
                let result = {
                    let id = id.clone();
                    tokio::task::spawn_blocking(move || node.revoke_source(peer, &id)).await
                        .map_err(|error| error.to_string())
                        .and_then(|result| result.map_err(|error| error.to_string()))
                };
                Completion::SourceRevoked(id, result)
            })
        }
        Msg::SummarizeSource(id) if c.selected().is_some_and(|request| request.submission_id == id && c.can_summarize_source(request)) => {
            c.summarizing_source = Some(id.clone());
            c.source_summary = None;
            work(generation, peer, async move {
                let result = node.run_source_summary(peer, &id).await.map_err(|error| error.to_string());
                Completion::SourceSummarized(id, result)
            })
        }
        Msg::Submit if c.can_queue() => {
            let text = c.draft.text();
            if text.trim().is_empty() { return Task::none(); }
            c.local_error = None;
            c.queuing = true;
            let paths = c.attachments.clone();
            let source = c.source.clone();
            let selection = c.selection;
            let submission_id = random_hex(16);
            let submission = AgentSubmission { submission_id: submission_id.clone(), text };
            work(generation, peer, async move {
                let queued = match source {
                    Some(path) => node.queue_source_submission(peer, submission, path).await,
                    None => node.queue_client_submission(peer, submission, paths).await,
                };
                let result = queued.map(|()| submission_id).map_err(|error| error.to_string());
                Completion::Queued(result, selection)
            })
        }
        Msg::RepairResult { run, pin } if c.active_run() == Some(run.as_str()) && c.watches.get(&run)
            .and_then(|watch| watch.state.as_ref()).is_some_and(|state| state.phase() == RunPhase::Completed && state.checkpoint == pin) =>
        {
            let run = omgui_p2p::HistoryRun { agent: peer, run_id: run };
            super::recovery::prepare_repair(app, &run, pin)
        }
        Msg::Select(id) if c.requests.iter().any(|s| s.submission_id == id) => {
            c.select(&node, Some(id));
            drive(app, true)
        }
        Msg::RetryDelivery(id) if c.requests.iter().any(|s| s.submission_id == id && s.run_id.is_none()) => {
            c.failed_delivery.remove(&id);
            drive(app, true)
        }
        Msg::Answer { run, decision, allow } => {
            let Some(watch) = c.watches.get(&run) else { return Task::none(); };
            let Some((attempt, request)) = watch.decision(&decision) else { return Task::none(); };
            if !c.can_decide(&run, watch, attempt, request) { return Task::none(); }
            let watch = c.watches.get_mut(&run).expect("current run watch");
            watch.answering = Some(decision.clone());
            watch.answer_epoch += 1;
            work(generation, peer, async move {
                let call = AgentRequest::Decide { run_id: run.clone(), decision_id: decision.clone(), allow };
                let result = match node.agent_call(peer, call).await {
                    Ok(AgentReply::Decided(saved)) if saved.decision_id == decision => Ok(saved.allow),
                    Ok(_) => Err("The personal agent did not confirm this decision".to_owned()),
                    Err(error) => Err(error.to_string()),
                };
                Completion::Answered { run, decision, result }
            })
        }
        Msg::Filename { run, name, value } if !c.chooser && c.active_run() == Some(run.as_str()) => {
            if let Some(watch) = c.watches.get_mut(&run)
                && watch.saving.is_none()
                && watch.results.as_ref().is_some_and(|items| items.iter().any(|item| item.name == name && item.saved.is_none()))
            {
                watch.filenames.insert(name, value);
                watch.save_error = None;
            }
            Task::none()
        }
        Msg::Download { run, name } if !c.chooser => {
            let Some(watch) = c.watches.get(&run).filter(|w| c.can_download(&run, w, &name)) else { return Task::none(); };
            let filename = watch.filename(&name).to_owned();
            c.chooser = true;
            let selection = c.selection;
            let start = app.shell.workspace.cwd.clone();
            work(generation, peer, async move {
                let result = dialogs::pick_folder(start).await.map(|directory| directory.map(|dir| dir.join(filename)));
                Completion::Destination { run, name, selection, result }
            })
        }
        _ => Task::none(),
    }
}

fn finished(app: &mut App, generation: u64, peer: NodeId, result: Completion) -> Task<Message> {
    let showing = visible(app);
    let Some(node) = app.services.peer.get() else { return Task::none(); };
    let state = &mut app.peers.conversation;
    let Some(c) = state.conversation.as_mut().filter(|c| c.peer == peer) else { return Task::none(); };
    if state.generation != generation {
        // A local commit can outlive its screen. Re-read durable records, without applying
        // the old action or its selection to the new screen.
        if matches!(result, Completion::Queued(Ok(_), _) | Completion::Delivered(_, Ok(_))) {
            c.reload(&node);
            return drive(app, true);
        }
        return Task::none();
    }
    let mut force = false;
    match result {
        Completion::Attachment(kind, choice) => {
            c.chooser = false;
            match choice {
                Ok(Some(path)) => match kind {
                    AttachmentKind::Portable if !c.attachments.contains(&path) => c.attachments.push(path),
                    AttachmentKind::SourceOnly => c.source = Some(path),
                    AttachmentKind::Portable => {}
                },
                Ok(_) => {}
                Err(error) => c.local_error = Some(error),
            }
        }
        Completion::Queued(result, selection) => {
            c.queuing = false;
            match result {
                Ok(id) => {
                    c.draft = text_editor::Content::new();
                    c.attachments.clear();
                    c.source = None;
                    if selection == c.selection { c.select(&node, Some(id)); }
                    c.reload(&node);
                    force = true;
                }
                Err(error) => c.local_error = Some(format!("Couldn't queue the request: {error}")),
            }
        }
        Completion::SourceRevoked(id, result) => {
            c.revoking_source = None;
            match result {
                Ok(()) if c.selected.as_deref() == Some(id.as_str()) => c.source_access = Some(Ok(true)),
                Ok(()) => {}
                Err(error) => c.local_error = Some(format!("Couldn't revoke source access: {error}")),
            }
            force = true;
        }
        Completion::SourceSummarized(id, result) => {
            c.summarizing_source = None;
            if let Some(run) = c.requests.iter().find(|request| request.submission_id == id).and_then(|request| request.run_id.as_ref())
                && let Some(watch) = c.watches.get_mut(run)
            {
                watch.results_error = None;
            }
            c.source_summary = Some((id, result));
            force = true;
        }
        Completion::Delivered(id, result) => {
            c.delivering = None;
            match result {
                Ok(receipt) => {
                    c.failed_delivery.remove(&id);
                    // The SDK has durably matched this receipt to the queued request.
                    if let Some(request) = c.requests.iter_mut().find(|s| s.submission_id == id) { request.run_id = Some(receipt.run_id); }
                    force = true;
                }
                Err(error) => { c.failed_delivery.insert(id, error); }
            }
        }
        Completion::Polled(sample) => { force = c.apply_poll(*sample, showing); }
        Completion::Answered { run, decision, result } => {
            if let Some(watch) = c.watches.get_mut(&run) {
                watch.answering = None;
                watch.answer_epoch += 1;
                let status = match result {
                    Ok(allow) => DecisionState::Recorded(allow),
                    Err(error) => DecisionState::Unknown(format!("Answer not confirmed: {error}")),
                };
                watch.apply_decision(decision, status, true);
                force = true;
            }
        }
        Completion::Results(run, result) => {
            if let Some(watch) = c.watches.get_mut(&run) {
                watch.listing = false;
                match result {
                    Ok(items) => { watch.results = Some(items); watch.results_error = None; }
                    Err(error) => watch.results_error = Some(error),
                }
            }
        }
        Completion::Destination { run, name, selection, result } => {
            c.chooser = false;
            if c.selection != selection { return Task::none(); }
            let path = match result {
                Ok(Some(path)) => path,
                Ok(None) => return Task::none(),
                Err(error) => { if let Some(watch) = c.watches.get_mut(&run) { watch.save_error = Some(error); } return Task::none(); }
            };
            // The user's dialog may have outlasted the UI's live snapshot. The SDK
            // must authorize this exact result again before accessing it or saving.
            let watch = c.watches.get_mut(&run).expect("current run watch");
            let remote = watch.state.as_ref().expect("completed state for download").clone();
            watch.saving = Some(name.clone());
            watch.save_error = None;
            return work(generation, peer, async move {
                let result = node.save_client_result(peer, &remote, &name, path).await.map_err(|error| error.to_string());
                Completion::Saved { run, name, result }
            });
        }
        Completion::Saved { run, name, result } => {
            if let Some(watch) = c.watches.get_mut(&run) {
                watch.saving = None;
                match result {
                    Ok(path) => {
                        if let Some(item) = watch.results.iter_mut().flatten().find(|item| item.name == name) { item.saved = Some(path); }
                        watch.save_error = None;
                    }
                    Err(error) => watch.save_error = Some(error),
                }
            }
        }
    }
    drive(app, force)
}
