use omgui_ui_session::sessions::StateAccess as _;
use iced::{Element, Task};
use omgui_bus::SessionId;
use omgui_contracts::harness::{Answer, Feature, Prompt};
use omgui_core::{Dom, Draft, NodeId, PatchSink, SessionMode, answer, attr};
use omgui_session::plan::{self as plan_mode, Outcome, Verdict};

use omgui_ui_core::app::{App, Message, fallible};
use omgui_ui_core::commands::Command;
use omgui_ui_kit::icons::Icon;
use omgui_ui_kit::text::capitalized;
use omgui_ui_core::shell::picker::{Choice, picker};
use omgui_ui_session::sessions::{self as session, Session};
use omgui_ui_session::sessions::plan::{Msg, Plan};

fn own(msg: Msg) -> Message { Message::from(session::Msg::Plan(msg)) }

pub const COMMANDS: &[Command] = &[
    Command::new("sessions.plan", "", "Session", |app, _| {
        let next = if in_plan(app) { SessionMode::Normal } else { SessionMode::Plan };
        pick_mode(app, next)
    })
    .each(|app| match app.sessions().active() {
        Some(s) => vec![(String::new(), (if in_plan(app) || s.mode() == SessionMode::Plan { "Leave plan mode" } else { "Enter plan mode" }).to_owned())],
        None => Vec::new(),
    }),
    Command::new("sessions.mode.plan", "", "", |app, _| pick_mode(app, SessionMode::Plan)).slash_only().slash("plan", "Plan mode: read only until you approve a plan"),
    Command::new("sessions.mode.normal", "", "", |app, _| pick_mode(app, SessionMode::Normal)).slash_only().slash("normal", "Leave plan mode"),
    Command::new("composer.mode.", "", "Composer", |app, mode| match SessionMode::parse(mode) {
        Some(mode) => pick_mode(app, mode),
        None => omgui_ui_core::commands::unknown(app, "composer.mode.", mode),
    })
    .each(|app| match app.sessions().active {
        Some(_) => SessionMode::ALL.iter().map(|mode| (mode.as_str().to_owned(), format!("Mode: {}", mode.as_str()))).collect(),
        None => Vec::new(),
    }),
];

pub fn chip(app: &App) -> Element<'_, Message> {
    let mode = app.sessions().active().map_or(SessionMode::Normal, Session::mode);
    let choices = SessionMode::ALL.iter().map(|m| Choice { label: m.as_str().to_owned(), detail: None, current: *m == mode, on: Some(Message::Run(format!("composer.mode.{}", m.as_str()))) }).collect();
    picker(app, "mode", Icon::FileText, capitalized(mode.as_str()), true, false, choices)
}

fn asks_first(app: &App, harness: &str) -> bool { !app.services.harnesses.traits(harness).approval_modes.is_empty() }

fn native(app: &App, harness: &str) -> bool { app.services.harnesses.has(harness, Feature::PlanMode) }

fn in_plan(app: &App) -> bool { app.sessions().active().is_some_and(|s| s.plan.is_some()) }

pub fn update(app: &mut App, msg: Msg) -> Task<Message> {
    match msg {
        Msg::Answered { session, decision, result } => {
            let prompt = match result {
                Ok((prompt, revise)) => {
                    if let Some(step) = revise
                        && let Some(open) = app.sessions_mut().get_mut(session.as_str())
                    {
                        open.plan = Some(Plan { step: Some(step) });
                    }
                    let mut prompt = Prompt { text: prompt, by: app.services.node.key.clone(), ..Prompt::default() };
                    if revise.is_some() { add_plan_context(&mut prompt); }
                    prompt
                }
                Err(error) => {
                    omgui_ui_session::hooks::answer_failed(app, session.as_str(), decision, Some(format!("Can't answer the plan: {error}")));
                    restore(app);
                    return Task::none();
                }
            };
            if app.sessions().is_active(session.as_str()) {
                return super::send(app, session, prompt);
            }
        }
    }
    Task::none()
}

pub(super) fn restore(app: &mut App) {
    let Some(session) = app.sessions().active() else { return };
    let harness = session.harness_id().unwrap_or_default();
    if session.mode() != SessionMode::Plan || session.plan.is_some() || native(app, harness) { return }
    let (enforced, step) = (asks_first(app, harness), plan_mode::open_step(&session.dom));
    if !enforced {
        app.notify("Plan mode can't be enforced here: this harness can't be limited to read-only tools");
        return;
    }
    if let Some(session) = app.sessions_mut().active_mut() { session.plan = Some(Plan { step }) }
}

pub(super) fn gate(app: &App, session: &SessionId, decision: NodeId) -> Task<Message> {
    let Some(open) = app.sessions().get(session.as_str()) else { return Task::none() };
    if open.plan.is_none() { return Task::none() }
    let (Some(node), Some(harness)) = (open.dom.get(decision), open.harness.clone()) else { return Task::none() };
    let Some(answer) = plan_mode::verdict(node) else { return Task::none() };
    fallible(async move { harness.answer(decision, answer).await })
}

pub(super) fn review(app: &mut App, session: &SessionId, turn: NodeId) -> Task<Message> {
    let Some(open) = app.sessions().get(session.as_str()) else { return Task::none() };
    let Some(step) = open.plan.as_ref().and_then(|p| p.step) else { return Task::none() };
    let (Some(root), Some(text), Some(writer)) = (open.dom.root().map(|r| r.id), plan_mode::plan_text(&open.dom, turn), open.writer.as_ref()) else { return Task::none() };
    let submitted = plan_mode::submit(writer.as_ref(), root, step, text);
    if app.report("Can't raise the plan review", submitted).is_some()
        && let Some(plan) = app.sessions_mut().get_mut(session.as_str()).and_then(|s| s.plan.as_mut())
    {
        plan.step = None;
    }
    Task::none()
}

pub fn pick_mode(app: &mut App, mode: SessionMode) -> Task<Message> {
    let Some(session) = app.sessions().active() else { return Task::none() };
    let harness_id = session.harness_id().unwrap_or_default().to_owned();
    let Some(writer) = session.writer.clone() else { return Task::none() };
    if native(app, &harness_id) {
        let Some(harness) = session.harness.clone() else {
            app.notify("The mode changes once the session runs: send a message first");
            return Task::none();
        };
        return fallible(async move { harness.set_mode(mode).await });
    }
    let root = session.dom.root().map(|root| root.id);
    let (busy, planning) = (session.turn_busy(), session.plan.is_some());
    match mode {
        SessionMode::Plan if !planning => {
            if busy {
                app.notify("Plan mode starts between turns: wait for this one to end");
                return Task::none();
            }
            if !asks_first(app, &harness_id) {
                app.notify(format!("Can't enter plan mode on {}: this harness can't be limited to read-only tools", app.services.harnesses.label(&harness_id)));
                return Task::none();
            }
            match plan_mode::begin(&writer.with_dom(Dom::clone), writer.as_ref()) {
                Ok(step) => {
                    if let Some(session) = app.sessions_mut().active_mut() { session.plan = Some(Plan { step: Some(step) }) }
                    app.notify("Plan mode: tools that change files or run commands are blocked until you approve a plan");
                }
                Err(error) => app.notify(format!("Can't enter plan mode on {}: {error}", app.services.harnesses.label(&harness_id))),
            }
        }
        SessionMode::Normal => {
            if app.sessions_mut().active_mut().and_then(|s| s.plan.take()).is_some()
                && let Some(root) = root
                && let Err(error) = writer.commit(Draft::set(root, attr::MODE, SessionMode::Normal))
            {
                app.notify(error.to_string());
            }
        }
        _ => {}
    }
    Task::none()
}

pub fn before_send(app: &mut App, session: &SessionId, prompt: &mut Prompt) {
    if app.sessions().get(session.as_str()).is_some_and(|s| s.plan.is_some()) {
        add_plan_context(prompt);
    }
}

fn add_plan_context(prompt: &mut Prompt) {
    if !prompt.context.iter().any(|block| block.instruction() == Some(plan_mode::PLAN_STEP)) {
        prompt.context.push(omgui_contracts::harness::ContextBlock::Instruction { instruction: plan_mode::PLAN_STEP.to_owned() });
    }
}

pub fn answer_plan(app: &mut App, session: SessionId, decision: NodeId, answer: Answer) -> Task<Message> {
    let Some(open) = app.sessions().get(session.as_str()) else { return Task::none() };
    let failed = |app: &mut App, error: &str| omgui_ui_session::hooks::answer_failed(app, session.as_str(), decision, Some(error.to_owned()));
    let Some(harness) = open.harness.clone() else {
        failed(app, "The session isn't running: send a message to resume it, then answer the plan");
        return Task::none();
    };
    let Some(writer) = open.writer.clone() else { return Task::none() };
    let dom = open.dom.clone();
    if app.sessions_mut().get_mut(session.as_str()).and_then(|s| s.plan.take()).is_none() {
        failed(app, "This session isn't in plan mode anymore");
        return Task::none();
    };
    let reason = answer.reason.clone().unwrap_or_default();
    let verdict = match answer.values.first().map(String::as_str) {
        Some(answer::APPROVE) => Verdict::Approve,
        Some(answer::EDIT) => Verdict::Edit(reason),
        _ => Verdict::Reject(reason),
    };
    let by = if answer.by.is_empty() { app.services.node.key.clone() } else { answer.by };
    let id = session.clone();
    Task::perform(
        async move {
            let outcome = plan_mode::answer_plan(harness.as_ref(), &dom, writer.as_ref() as &dyn PatchSink, decision, &by, verdict).await.map_err(|e| e.to_string())?;
            Ok(match outcome {
                Outcome::Execute { prompt } => (prompt, None),
                Outcome::Revise { prompt, step } => (prompt, Some(step)),
            })
        },
        move |result| own(Msg::Answered { session: id.clone(), decision, result }),
    )
}
