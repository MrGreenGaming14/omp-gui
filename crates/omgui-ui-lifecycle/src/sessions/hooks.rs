use omgui_ui_session::sessions::StateAccess as _;
use std::path::Path;
use std::sync::Arc;

use iced::Task;
use omgui_bus::SessionId;
use omgui_contracts::harness::{Feature, Prompt, SessionConfig};
use omgui_core::NodeId;
use omgui_session::hooks::{self, Advisor, TurnHooks};

use super::Msg;
use omgui_ui_core::app::{App, Message};

fn rules(app: &App, cwd: &Path) -> Option<String> { hooks::rules_context(&hooks::discover_rules(cwd, &app.services.home)) }

fn hooked(app: &App, id: &SessionId) -> bool {
    let harness = app.sessions().get(id.as_str()).and_then(super::Session::harness_id).unwrap_or_default();
    !app.services.harnesses.has(harness, Feature::AdvisorRules)
}

pub(super) fn start(app: &App, config: &mut SessionConfig, harness: &str) -> Option<TurnHooks> {
    if app.services.harnesses.has(harness, Feature::AdvisorRules) { return None }
    let rules = rules(app, &config.cwd);
    Some(TurnHooks::start(config, rules))
}

pub(super) fn before_send(app: &mut App, id: &SessionId, prompt: &mut Prompt) {
    if !hooked(app, id) { return }
    let cwd = super::folder(app, Some(id.as_str()));
    let rules = rules(app, &cwd);
    if let Some(session) = app.sessions_mut().get_mut(id.as_str()) {
        let hooks = session.hooks.get_or_insert_with(|| TurnHooks::resumed(rules.clone()));
        prompt.context.extend(hooks.before_turn(rules).into_iter().map(omgui_contracts::harness::ContextBlock::Note));
    }
}

pub(super) fn advise(app: &App, id: &SessionId, turn: NodeId) -> Task<Message> {
    if !super::small_model_available() || !hooked(app, id) { return Task::none() }
    let Some(session) = app.sessions().get(id.as_str()) else { return Task::none() };
    let rules = session.hooks.as_ref().and_then(|hooks| hooks.rules().map(str::to_owned));
    let (dom, id, small) = (session.dom.clone(), id.clone(), Arc::clone(&app.services.summarizer));
    Task::perform(async move { Advisor::new(small(Some(super::SMALL_MODEL)).0).review(&dom, turn, rules.as_deref()).await.map_err(|e| e.msg) }, move |result| {
        Message::from(Msg::Advised { session: id.clone(), turn, result })
    })
}

pub(super) fn advised(app: &mut App, id: &SessionId, turn: NodeId, result: Result<Option<String>, String>) -> Task<Message> {
    let Some(note) = app.report("The advisor failed", result).flatten() else { return Task::none() };
    let Some(session) = app.sessions_mut().get_mut(id.as_str()) else { return Task::none() };
    let recorded = session.writer.as_ref().map(|writer| hooks::record_note(writer.as_ref(), turn, &note));
    if let Some(hooks) = &mut session.hooks { hooks.advise(note) }
    match recorded {
        Some(Err(error)) => Task::done(Message::Notice(format!("Can't record the advisor's note: {error}"))),
        _ => Task::none(),
    }
}
