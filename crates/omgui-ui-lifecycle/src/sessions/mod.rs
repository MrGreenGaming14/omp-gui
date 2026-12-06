//! The session behaviour: starting, sending, feeding, closing and the slash commands; the root registers [`lifecycle`].
pub mod branch;
mod feed;
mod goal;
mod hooks;
mod mcp_auth;
mod ops;
pub mod plan;
mod remote;
mod rewind;
mod roles;
mod title;
pub mod transfer;

use std::path::PathBuf;
use std::sync::Arc;

use iced::{Subscription, Task};
use omgui_bus::{Event, SessionId};
use omgui_contracts::harness::{Feature, HarnessSession, Prompt, SessionConfig};
use omgui_contracts::tools::ToolSpec;
use omgui_core::{DecisionStatus, Dom, ElementKind, JobKind, JobStatus, NodeId, Op, Patch, SessionMode, TurnStatus, attr};
use omgui_session::hooks::SMALL_MODEL;

use omgui_ui_core::app::{App, Message};
use omgui_ui_core::commands::Command;
use omgui_ui_session::hooks::Lifecycle;
use omgui_ui_session::sessions::StateAccess as _;
use omgui_ui_session::sessions::{Change, Events, Feed, How, Msg, Queue, Session, Source, Spawn, Started, State, Stored, Target, TurnRows, allows_cancel, busy, folder, harness_instance, new_session_id, running_jobs, turns};
use crate::harness;
use ops::{activate, close, delete, interrupt, interrupt_and_close, load_child, open, open_copy, read_turns, release_worker, replace, reserve_notice, restart_for_access, resume, send_notice, send_recovered, spawn, start, start_from_center};
pub use ops::rename;

fn derive(session: &SessionId, dom: &Dom, patch: &Patch) -> Option<Change> {
    let session = session.clone();
    let node = dom.get(patch.node)?;
    let status = || node.str_attr(attr::STATUS);
    match (&patch.op, node.kind) {
        (Op::Insert { .. }, ElementKind::Turn) => Some(Change::TurnStarted { session, turn: node.id }),
        (Op::Set { name, .. }, ElementKind::Compaction) if name != attr::STATUS => None,
        (Op::Insert { .. } | Op::Set { .. }, ElementKind::Compaction) if status().is_none_or(|s| s == JobStatus::Done.as_str()) => Some(Change::Compaction { session, node: node.id }),
        (Op::Set { name, .. }, ElementKind::Decision) if name != attr::STATUS => None,
        (Op::Insert { .. } | Op::Set { .. }, ElementKind::Decision) => match status().and_then(DecisionStatus::parse)? {
            DecisionStatus::Waiting => Some(Change::DecisionWaiting { session, decision: node.id }),
            DecisionStatus::Answered => Some(Change::DecisionAnswered { session, decision: node.id }),
            DecisionStatus::Expired | DecisionStatus::Cancelled => None,
        },
        (Op::Set { name, .. }, ElementKind::Turn) if name == attr::STATUS => match status().and_then(TurnStatus::parse)? {
            status @ (TurnStatus::Done | TurnStatus::Error | TurnStatus::Cancelled) => Some(Change::TurnEnded { session, turn: node.id, status }),
            TurnStatus::Running | TurnStatus::Waiting => None,
        },
        _ => None,
    }
}

fn apply(dom: &mut Dom, event: Event) -> omgui_util::error::Result<Option<Arc<Patch>>> {
    let seq = dom.seq();
    match event {
        Event::Patch(patch) if patch.seq <= seq => Ok(None),
        Event::Patch(patch) => dom.apply(&patch).map(|()| Some(patch)),
        Event::Appends(appends) if appends.last_seq <= seq => Ok(None),
        Event::Appends(appends) => {
            let patch = Patch { seq: appends.first_seq, node: appends.node, ts: appends.ts, op: Op::Append { text: appends.text } };
            dom.apply(&patch)?;
            for seq in appends.first_seq + 1..=appends.last_seq {
                dom.apply(&Patch { seq, node: patch.node, ts: patch.ts, op: Op::Append { text: String::new() } })?;
            }
            Ok(Some(Arc::new(patch)))
        }
        Event::Lagged { .. } => Ok(None),
    }
}

fn react(app: &mut App, change: &Change) -> Task<Message> {
    if let Change::Patch(_, patch) = change
        && matches!(patch.op, Op::Append { .. })
    {
        let mut tasks = omgui_ui_session::hooks::changed_chat(app, change);
        tasks.extend(omgui_ui_session::hooks::changed_appended(app, change));
        return Task::batch(tasks);
    }
    let id = match change {
        Change::Activated(_) => None,
        Change::Loaded(id) | Change::Patch(id, _) | Change::Closed(id) => Some(id),
        Change::TurnStarted { session, .. } | Change::TurnEnded { session, .. } | Change::DecisionWaiting { session, .. } | Change::DecisionAnswered { session, .. } | Change::Compaction { session, .. } => Some(session),
    };
    if let Change::Loaded(id) | Change::Patch(id, _) | Change::Activated(Some(id)) = change { sync_summary(app, id) }
    if id.and_then(|id| app.sessions().get(id.as_str())).is_some_and(|s| !s.is_local()) {
        let mut tasks = omgui_ui_session::hooks::changed_chat(app, change);
        tasks.extend(omgui_ui_session::hooks::changed_decisions(app, change));
        return Task::batch(tasks);
    }
    if let Change::Activated(Some(id)) = change {
        app.shell.screen = None;
        app.shell.sidebar.done.remove(id.as_str());
    }
    let mut tasks = vec![changed(app, change), mcp_auth::changed(app, change)];
    tasks.extend(omgui_ui_session::hooks::changed_chat(app, change));
    tasks.extend(omgui_ui_session::hooks::changed_panels(app, change));
    tasks.extend(omgui_ui_session::hooks::changed_decisions(app, change));
    tasks.extend(omgui_ui_session::hooks::changed(app, change));
    tasks.push(harness::changed(app, change));
    Task::batch(tasks)
}

fn sync_summary(app: &mut App, id: &SessionId) { if app.sessions_mut().get_mut(id.as_str()).is_some_and(Session::resummarize) { omgui_ui_core::shell::sidebar::reorder(app) } }

fn changed(app: &mut App, change: &Change) -> Task<Message> {
    match change {
        Change::Activated(Some(id)) => {
            plan::restore(app);
            Task::batch([maybe_restart(app, id), roles::locate_if_missing(app), branch::activated(app, id), follow_active(app), branch::refresh_stats(app, id)])
        }
        Change::Activated(None) => Task::batch([roles::locate_if_missing(app), follow_active(app)]),
        Change::Loaded(id) if app.sessions().is_active(id.as_str()) => {
            plan::restore(app);
            follow_active(app)
        }
        Change::Patch(id, patch) => {
            if app.shell.ask.as_ref().is_some_and(|ask| &ask.session == id) && cancellable_subagents(app, id).next().is_none() {
                app.shell.ask = None;
            }
            if let Op::Insert { parent, kind: ElementKind::Turn, .. } = &patch.op
                && let Some(session) = app.sessions_mut().get_mut(id.as_str())
                && session.dom.root().is_some_and(|root| root.id == *parent)
                && let Some(turns) = session.turns.as_mut().filter(|t| !t.iter().any(|(n, _)| *n == patch.node))
            {
                turns.push((patch.node, patch.seq));
            }
            if matches!(&patch.op, Op::Set { name, .. } if name == "x-advisor-cost") {
                return branch::refresh_stats(app, id);
            }
            Task::none()
        }
        Change::DecisionWaiting { session, decision } => plan::gate(app, session, *decision),
        Change::TurnStarted { session, .. } => {
            if app.shell.ask.as_ref().is_some_and(|ask| &ask.session == session) {
                app.shell.ask = None;
            }
            Task::none()
        }
        Change::TurnEnded { session, turn, status } => {
            let stopped = app.sessions_mut().get_mut(session.as_str()).is_some_and(|s| std::mem::take(&mut s.stop));
            let plan = if *status == TurnStatus::Done { plan::review(app, session, *turn) } else { Task::none() };
            let role = roles::turn_ended(app, session);
            let advise = if *status == TurnStatus::Done { hooks::advise(app, session, *turn) } else { Task::none() };
            if *status == TurnStatus::Cancelled && stopped { ask_stop_subagents(app, session) }
            Task::batch([plan, role, advise, branch::refresh_stats(app, session)])
        }
        _ => Task::none(),
    }
}

fn follow_active(app: &mut App) -> Task<Message> {
    let cwd = folder(app, app.sessions().active.as_ref().map(SessionId::as_str));
    sync_project_tabs(app);
    omgui_ui_session::hooks::follow(app, cwd)
}

/// Opens a project tab for every newly opened session that names a project.
fn sync_project_tabs(app: &mut App) {
    let mut fresh = Vec::new();
    for session in app.sessions_mut().open.values_mut().filter(|s| !s.tabbed) {
        let Some(root) = session.dom.root() else { continue };
        fresh.extend(root.str_attr(attr::PROJECT).filter(|project| !project.is_empty()).map(str::to_owned));
        session.tabbed = true;
    }
    for project in fresh {
        omgui_ui_core::shell::workspace::add_project_tab(app, &project);
    }
}

fn send(app: &mut App, id: SessionId, prompt: Prompt) -> Task<Message> {
    match app.sessions().get(id.as_str()).map(|s| &s.source) {
        None | Some(Source::Local) => ops::send(app, id, prompt),
        Some(Source::Remote(_)) => remote::send(app, &id, prompt),
        Some(Source::Child { .. }) => omgui_ui_session::hooks::subagents_send(app, &id, prompt),
        Some(Source::Copy { .. }) => {
            app.notify("This transcript is a read-only copy");
            omgui_ui_session::hooks::unsent(app, Some(&id), &prompt.text)
        }
    }
}

fn rewind(app: &mut App, id: &SessionId, node: NodeId) -> Task<Message> {
    match app.sessions().get(id.as_str()).map(|s| &s.source) {
        Some(Source::Local) => rewind::start(app, id, node),
        Some(Source::Remote(_)) => {
            app.notify("Only the owner rewinds this session; fork it to rewind a copy on this node");
            Task::none()
        }
        _ => Task::none(),
    }
}

pub fn config(app: &App, target: &Target<'_>, dom: Option<&Dom>) -> SessionConfig {
    let workspace = &app.shell.workspace;
    let attr = |name| dom.and_then(Dom::root).and_then(|root| root.str_attr(name));
    let access = omgui_ui_session::harness::configured_access(app, target.harness);
    let base = SessionConfig {
        session_id: target.session.to_string(),
        node: app.services.node.key.clone(),
        cwd: attr(attr::CWD).map_or_else(|| workspace.cwd.clone(), PathBuf::from),
        project: attr(attr::PROJECT).map(str::to_owned).or_else(|| workspace.project.clone()),
        executable: app.services.harnesses.get(target.harness).and_then(|h| h.executable.clone()),
        approval_mode: access.map(|pref| pref.mode.clone()),
        approval_selection: access.map(|pref| pref.selection.clone()).filter(|id| !id.is_empty()),
        ..SessionConfig::default()
    };
    if let Some(access) = attr(attr::DELEGATED_ACCESS) {
        let mut config = SessionConfig {
            delegated_access: Some(omgui_contracts::harness::AccessLevel::parse(access).unwrap_or(omgui_contracts::harness::AccessLevel::ReadOnly)),
            approval_mode: None, model: attr(attr::MODEL).map(str::to_owned), effort: attr(attr::EFFORT).map(str::to_owned),
            private_dir: Some(app.services.dirs.delegated_harness(target.session.as_str())),
            named: true, ..base
        };
        omgui_ui_session::hooks::contribute_delegated(app, &mut config, target, attr(attr::PARENT_SESSION).map(str::to_owned));
        return config;
    }
    let projected = attr(attr::MODE).and_then(SessionMode::parse);
    let mode = app.services.harnesses.adapter(target.harness).and_then(|adapter| adapter.launch_session_mode(projected));
    let mut c = SessionConfig { mode, ..base.clone() };
    omgui_ui_session::hooks::contribute(app, &mut c, target);
    let host: Vec<ToolSpec> = omgui_ui_session::hooks::host_tools(app, &base, target).collect();
    c.host_tools.extend(host);
    c
}

pub fn boot(app: &mut App) -> Task<Message> { Task::batch([roles::locate(app), ops::read_stored(app)]) }

fn update(app: &mut App, msg: Msg) -> Task<Message> {
    match msg {
        Msg::ConfigLocated(result) => roles::located(app, result),
        Msg::McpAuth(msg) => mcp_auth::update(app, msg),
        Msg::RoleSet { session, result } => roles::set(app, session, result),
        Msg::Advised { session, turn, result } => hooks::advised(app, &session, turn, result),
        Msg::Plan(msg) => plan::update(app, msg),
        Msg::Transfer(msg) => transfer::update(app, msg),
        Msg::Remote(msg) => remote::update(app, msg),
        Msg::Rewound { session, writer, result } => rewind::finished(app, session, writer, result),
        Msg::RecoverRewind { session, fork } => rewind::recover_to_new(app, session, fork),
        Msg::ResolveDraftDelivery { session, restore } => rewind::resolve_delivery(app, &session, restore),
        Msg::StatsLoaded { session, result } => {
            if let (Ok(stats), Some(open)) = (result, app.sessions_mut().get_mut(session.as_str())) {
                open.stats = Some(stats);
            }
            Task::none()
        }
        Msg::Notify(result) => {
            app.notify(match result { Ok(msg) | Err(msg) => msg });
            Task::none()
        }
        Msg::GoalLoaded { session, announce, result } => goal::loaded(app, &session, announce, result),
        msg => ops::update(app, msg),
    }
}

fn before_send(app: &mut App, session: &SessionId, prompt: &mut Prompt) {
    omgui_ui_session::hooks::before_send(app, session, prompt);
    roles::before_send(app, session, prompt);
    hooks::before_send(app, session, prompt);
    plan::before_send(app, session, prompt);
}

enum StopTarget<'a> {
    Native(&'a Arc<dyn HarnessSession>, &'a str),
    Delegated(&'a str),
}

fn cancellable_subagents<'a>(app: &'a App, parent: &'a SessionId) -> impl Iterator<Item = StopTarget<'a>> {
    let session = app.sessions().get(parent.as_str());
    let native = session.and_then(Session::live_harness).filter(|h| app.services.harnesses.has(h.harness(), Feature::CancelSubagent));
    session.into_iter().flat_map(|session| running_jobs(&session.dom, JobKind::Subagent)).filter(|job| allows_cancel(job)).filter_map(move |job| {
        if job.attr(attr::DELEGATED_ACCESS).is_some() {
            let id = job.str_attr(attr::SESSION)?;
            omgui_ui_session::hooks::is_active_child(app, parent.as_str(), id).then_some(StopTarget::Delegated(id))
        } else {
            let id = job.str_attr(attr::ID).filter(|id| !id.is_empty())?;
            Some(StopTarget::Native(native?, id))
        }
    })
}

fn ask_stop_subagents(app: &mut App, id: &SessionId) {
    let running = cancellable_subagents(app, id).count();
    if running == 0 || !app.sessions().is_active(id.as_str()) {
        return;
    }
    let (agent, are) = if running == 1 { ("agent", "is") } else { ("agents", "are") };
    app.ask(id.clone(), format!("{running} {agent} {are} still running. Stop them too?"), Message::from(Msg::StopSubagents(id.clone())));
}

fn turn_ended(app: &mut App, id: &SessionId) -> Task<Message> {
    if app.sessions().get(id.as_str()).is_some_and(|session| session.restart_for_access) {
        return maybe_restart(app, id);
    }
    if app.sessions().is_active(id.as_str()) && roles::hold(app) { return Task::none() }
    let queued = omgui_ui_session::hooks::release(app, id);
    Task::batch([queued, omgui_ui_session::hooks::release_delegation_results(app, id)])
}

fn maybe_restart(app: &mut App, id: &SessionId) -> Task<Message> {
    let Some(retire) = ops::retire_for_access(app, id) else { return Task::none() };
    Task::batch([retire, omgui_ui_session::hooks::release(app, id), omgui_ui_session::hooks::release_delegation_results(app, id)])
}

fn undelivered(app: &mut App, id: &SessionId, prompt: Prompt, notice: String) -> Task<Message> {
    if let Some(session) = app.sessions_mut().get_mut(id.as_str()) { session.sent = false }
    app.notify(notice);
    let restored = omgui_ui_session::hooks::unsent_prompt(app, Some(id), prompt);
    Task::batch([restored, maybe_restart(app, id)])
}

fn small_model_available() -> bool { !cfg!(any(test, feature = "testing")) && omgui_util::exec::which("omp").is_some() }

pub fn subscription(app: &App) -> Subscription<Message> {
    Subscription::batch([feed::subscription(app), feed::events(app), mcp_auth::subscription(app)])
}

pub const COMMANDS: &[Command] = &[
    Command::new("sessions.model", "", "", |app, model| {
        if model.trim().is_empty() {
            return omgui_ui_core::commands::run(app, "models.model");
        }
        match omgui_settings::models::selector::Selector::parse(model) {
            Ok(omgui_settings::models::selector::Selector::Model { model, thinking }) => omgui_ui_session::hooks::set_model(app, &model, thinking.as_deref()),
            Ok(omgui_settings::models::selector::Selector::Role { role, thinking }) => roles::role_with_effort(app, role, thinking),
            Err(_) => omgui_ui_session::hooks::set_model(app, model.trim(), None),
        }
    })
    .slash_only()
    .slash("model", "Switch this session's model: /model <provider/model[:thinking]>"),
    Command::new("sessions.rename", "", "", ops::rename_active).slash_only().native().slash("rename", "Rename this session: /rename <name>"),
    Command::new("sessions.clear", "Clear context", "Session", |app, _| ops::clear_context(app))
        .shown(|app| ops::active_has(app, Feature::ClearContext))
        .slash("clear", "Clear the conversation context in place"),
    Command::new("sessions.role", "", "", |app, name| roles::role(app, name.to_owned())).slash_only().slash("role", "Switch to one of omp's model roles: /role <name>"),
    Command::new("sessions.delete", "Delete session", "Session", |app, _| app.sessions().active.clone().map_or_else(Task::none, |id| delete(app, id.as_str()))).shown(omgui_ui_session::sessions::has_active),
    Command::new("sessions.role.", "", "Model roles", |app, name| roles::role(app, name.to_owned())).each(roles::rows),
    Command::new("sessions.btw.", "", "", omgui_ui_session::hooks::btw_ask)
        .slash_only()
        .when(omgui_ui_session::sessions::btw::available)
        .slash("btw", "Ask a side question about this session: /btw <question>"),
    Command::new("sessions.option.", "", "Session options", ops::set_option).each(ops::option_rows),
];


/// The session behaviour the root registers in the session hooks row.
pub fn lifecycle() -> Lifecycle {
    Lifecycle {
        update, react, send, rewind, config, start, start_from_center, spawn, open, open_copy, load_child, activate, resume,
        reserve_notice, send_notice, send_recovered, interrupt, interrupt_and_close, close, replace, delete, release_worker,
        read_turns, restart_for_access, maybe_restart,
        locate_roles: roles::locate_if_missing,
        roles_candidates: roles::candidates,
        remember_draft: rewind::remember_draft,
        fork_at: branch::fork_at,
        plan_chip: plan::chip,
        goal_chip: goal::chip,
        answer_plan: plan::answer_plan,
        transfer_screen: transfer::view_screen,
        mcp_auth_view: mcp_auth::view,
        remote_list: remote::list,
        remote_show: remote::show,
        remote_opened: remote::opened,
        remote_close: remote::close,
        remote_answer: remote::answer,
        remote_view: remote::view,
        harness_boot: harness::boot,
        probe_all: harness::probe_all,
        set_access: harness::set_access,
        harness_update: harness::update,
        access_chip: harness::access_chip,
        harness_chip: harness::chip,
        harness_tab: harness::view_tab,
    }
}
