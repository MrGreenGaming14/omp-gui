use omgui_ui_session::sessions::StateAccess as _;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use iced::Task;
use omgui_bus::SessionId;
use omgui_contracts::harness::Prompt;
use omgui_settings::models::config::RoleAssignment;
use omgui_settings::models::selector::Selector;
use omgui_util::error::{Errc, Error, fail};

use omgui_ui_session::sessions::Msg;
use omgui_ui_session::sessions::roles::Roles;
use omgui_ui_core::app::{App, Message};

pub(super) fn locate(app: &App) -> Task<Message> {
    let backend = app.services.models.clone();
    Task::perform(async move { backend.files().await.map(|files| files.config()).map_err(|e| e.msg) }, |r| Message::from(Msg::ConfigLocated(r)))
}

pub fn locate_if_missing(app: &App) -> Task<Message> { if matches!(app.sessions().roles.config, Some(Ok(_))) { Task::none() } else { locate(app) } }

pub(super) fn located(app: &mut App, result: Result<PathBuf, String>) -> Task<Message> {
    app.sessions_mut().roles.config = Some(result);
    Task::none()
}

fn roles(app: &App) -> Option<Result<Roles, String>> {
    let cache = &app.sessions().roles;
    let path = match cache.config.as_ref()? {
        Ok(path) => path,
        Err(error) => return Some(Err(format!("Can't find omp's config: {error}"))),
    };
    let mtime = std::fs::metadata(path).and_then(|meta| meta.modified()).ok();
    if let (Some(mtime), Some((cached, roles))) = (mtime, cache.roles.borrow().as_ref())
        && *cached == mtime
    {
        return Some(Ok(roles.clone()));
    }
    let roles = model_roles(path).map_err(|e| e.msg);
    if let (Some(mtime), Ok(roles)) = (mtime, &roles) { *cache.roles.borrow_mut() = Some((mtime, roles.clone())) }
    Some(roles)
}

pub fn candidates(app: &App, role: &str) -> Option<Result<Vec<Selector>, String>> {
    Some(roles(app)?.and_then(|roles| roles.into_iter().find(|r| r.role == role).map(|r| r.candidates).ok_or_else(|| format!("omp has no model role {role}"))))
}

fn model_roles(path: &Path) -> omgui_util::error::Result<Roles> {
    let parse = |what: String| move |error: Error| Error::new(Errc::Parse, format!("{what}: {error}"));
    let config = omgui_settings::models::config::OmpConfig::load(path).map_err(parse(format!("Can't read {}", path.display())))?;
    config.model_roles().map_err(parse(format!("Can't read the model roles in {}", path.display())))
}

pub(super) fn rows(app: &App) -> Vec<(String, String)> {
    let roles = app.sessions().active.as_ref().and_then(|_| roles(app)?.ok()).unwrap_or_default();
    roles.into_iter().map(|r| {
        let title = format!("Model role: {} ({})", r.role, r.candidates.first().map_or("no model".into(), ToString::to_string));
        (r.role, title)
    }).collect()
}

pub(super) fn role(app: &mut App, role: String) -> Task<Message> { role_with_effort(app, role, None) }

/// Switches to a role and then applies an explicit thinking level, if one was given, to the model the
/// role selects. The level comes after a successful switch so it is validated against the destination.
pub(super) fn role_with_effort(app: &mut App, role: String, thinking: Option<String>) -> Task<Message> {
    let Some((id, running, busy)) = app.sessions().active.clone().and_then(|id| app.sessions().get(id.as_str()).map(|s| (id.clone(), s.harness.is_some(), s.turn_busy()))) else {
        app.notify("Open a session to switch its model role");
        return Task::none();
    };
    if !running {
        app.notify("Model roles switch a running session: send a message to resume it first");
        return Task::none();
    }
    let problem = match roles(app) {
        Some(Err(error)) => Some(error),
        Some(Ok(roles)) if !roles.iter().any(|r| r.role == role) => {
            let names: Vec<&str> = roles.iter().map(|r| r.role.as_str()).collect();
            Some(if role.is_empty() { format!("Name a model role: /role <{}>", names.join("|")) } else { format!("omp has no model role {role}; its roles: {}", names.join(", ")) })
        }
        None if role.is_empty() => Some("Name a model role: /role <name>".to_owned()),
        _ => None,
    };
    if let Some(problem) = problem { return Task::done(Message::Notice(problem)) }
    let Some(session) = app.sessions_mut().get_mut(id.as_str()) else { return Task::none() };
    if session.role.switching || busy {
        session.role.pending = Some((role, thinking));
        return Task::none();
    }
    switch(app, id, role, thinking)
}

fn switch(app: &mut App, id: SessionId, role: String, thinking: Option<String>) -> Task<Message> {
    let running = app.sessions().get(id.as_str()).and_then(|s| Some((s.harness.clone()?, s.dom.root()?.id, Arc::clone(s.writer.as_ref()?))));
    let Some((harness, root, writer)) = running else {
        app.notify(format!("Can't switch to model role {role}: the session no longer runs"));
        return release_held(app, &id);
    };
    let hold = app.sessions().is_active(id.as_str()) && !super::busy(app, Some(&id));
    let capabilities = app.services.harnesses.adapter(harness.harness()).map(|adapter| adapter.capabilities()).unwrap_or_default();
    let backend = app.services.models.clone();
    if let Some(session) = app.sessions_mut().get_mut(id.as_str()) {
        session.role.switching = true;
        session.sent |= hold;
        session.role.held |= hold;
    }
    let switch = async move {
        let roles = model_roles(&backend.files().await?.config())?;
        let Some(RoleAssignment { candidates, .. }) = roles.iter().find(|r| r.role == role) else {
            let names: Vec<&str> = roles.iter().map(|r| r.role.as_str()).collect();
            return fail(Errc::NotFound, format!("omp has no model role {role}; its roles: {}", names.join(", ")));
        };
        let mut selected = omgui_session::select_role(harness.as_ref(), &capabilities, writer.as_ref(), root, &role, candidates).await?;
        if let Some(level) = thinking {
            selected.effort_error = match harness.set_effort(level.clone()).await {
                Ok(()) => None,
                Err(error) => Some(format!("{level} thinking wasn't applied: {error}")),
            };
        }
        Ok((role, selected))
    };
    Task::perform(switch, move |result| Message::from(Msg::RoleSet { session: id.clone(), result: result.map_err(|e| e.msg) }))
}

pub(super) fn set(app: &mut App, id: SessionId, result: Result<(String, omgui_session::RoleSelected), String>) -> Task<Message> {
    let selected = app.report("Can't switch the model role", result);
    if let Some((role, selected)) = &selected {
        app.notify(format!("Model role {role}: {}{}", selected.model, selected.effort_error.as_ref().map(|error| format!("; {error}")).unwrap_or_default()));
    }
    let Some(session) = app.sessions_mut().get_mut(id.as_str()) else { return Task::none() };
    session.role.switching = false;
    session.role.note = selected.map(|(role, _)| role).or(session.role.note.take());
    match session.role.pending.take() {
        Some((role, thinking)) => switch(app, id, role, thinking),
        None => release_held(app, &id),
    }
}

pub(super) fn turn_ended(app: &mut App, id: &SessionId) -> Task<Message> {
    match app.sessions_mut().get_mut(id.as_str()).and_then(|s| s.role.pending.take()) {
        Some((role, thinking)) => switch(app, id.clone(), role, thinking),
        None => Task::none(),
    }
}

pub(super) fn hold(app: &mut App) -> bool {
    let Some(session) = app.sessions_mut().active_mut().filter(|s| s.role.pending.is_some() || s.role.switching) else { return false };
    (session.role.held, session.sent) = (true, false);
    true
}

fn release_held(app: &mut App, id: &SessionId) -> Task<Message> {
    let active = app.sessions().is_active(id.as_str());
    let Some(session) = app.sessions_mut().get_mut(id.as_str()) else { return Task::none() };
    if !std::mem::take(&mut session.role.held) || !active || session.turn_busy() { return Task::none() }
    session.sent = false;
    omgui_ui_session::hooks::release(app, id)
}

pub(super) fn before_send(app: &mut App, id: &SessionId, prompt: &mut Prompt) {
    if let Some(role) = app.sessions_mut().get_mut(id.as_str()).and_then(|s| s.role.note.take()) {
        prompt.context.push(omgui_contracts::harness::ContextBlock::Note(omgui_contracts::session::role_note(&role)));
    }
}
