use std::collections::HashSet;
use std::path::{Path, PathBuf};

use iced::widget::{Space, column, container, row, scrollable, text_editor};
use iced::{Alignment, Element, Fill, Task};
use omgui_mcp::bridge;
use omgui_models::service::Backend;
use omgui_settings::models::agents::{self, AgentDefinition, AgentFile, AgentSource, FieldError, ModelSpec, Overwrite};
use omgui_settings::models::selector::THINKING_LEVELS;
use omgui_util::error::{Errc, Error, Result};

use omgui_ui_kit::widgets::{action, check, confirm, editor, errors, field, label, pick, section_header, two_line_row, width_responsive};
use omgui_ui_core::app::{App, Message};
use omgui_ui_core::commands::Command;
use omgui_ui_kit::style::{self, ButtonKind, Tone};
use omgui_ui_kit::theme::{LayoutRole, SpaceRole, TextRole, sp, width};

use omgui_harness::omp::HARNESS as OMP;
use omgui_ui_session::harness::{OMP_ONLY, is_omp};
const MODEL_DEFAULT: &str = "(omp default)";
const THINKING_DEFAULT: &str = "(default)";

#[derive(Clone, Debug)]
pub enum Msg {
    Loaded { load: Load, result: Result<Data, String> },
    Template(String), Pick(usize), New,
    Name(String), Description(String), Model(String), Thinking(String), Tool(String, bool), Spawn(String, bool), Body(text_editor::Action),
    Save, Toggle, Delete, Confirm, Cancel, Close,
}

impl omgui_ui_core::app::FeatureMsg for Msg {
    fn update(self, app: &mut omgui_ui_core::app::App) -> iced::Task<omgui_ui_core::app::Message> { update(app, self) }
}


fn own(msg: Msg) -> Message { Message::from(msg) }

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Load { Refresh, New, Edit(String) }

#[derive(Clone, Debug)]
pub struct Data { agent_dir: PathBuf, files: Vec<AgentFile>, broken: Vec<String> }

#[derive(Clone, Debug)]
enum Pending { Replace(PathBuf), Delete(PathBuf) }

#[derive(Default)]
pub struct State {
    agent_dir: Option<PathBuf>, files: Vec<AgentFile>, ready: bool,
    base: Option<PathBuf>, editing: Option<PathBuf>, template: Option<usize>,
    name: String, description: String, model: Option<ModelSpec>, thinking: Option<String>, tools_on: Vec<String>, spawns_on: Vec<String>, body: text_editor::Content,
    errors: Vec<FieldError>, pending: Option<Pending>, show_errors: bool,
}

/// Reaches this feature's state in [`App`](omgui_ui_core::app::App).
pub trait StateAccess {
    fn agents(&self) -> &State;
    fn agents_mut(&mut self) -> &mut State;
}

impl StateAccess for omgui_ui_core::app::App {
    fn agents(&self) -> &State { self.state() }
    fn agents_mut(&mut self) -> &mut State { self.state_mut() }
}


pub const COMMANDS: &[Command] = &[
    Command::new("agents.new", "New agent", "Agents", |app, _| open_for(app, Load::New)).shown(is_omp),
    Command::new("agents.edit.", "", "Agents", |app, name| open_for(app, Load::Edit(name.to_owned()))).each(|app| {
        if !is_omp(app) {
            return Vec::new();
        }
        let mut seen = HashSet::new();
        app.agents().files.iter().map(|file| file.definition.name()).filter(|name| seen.insert(*name)).map(|name| (name.to_owned(), format!("Edit agent: {name}"))).collect()
    }),
];

pub fn boot(app: &mut App) -> Task<Message> { if app.services.harnesses.runnable(OMP).is_some() { read(app, Load::Refresh) } else { Task::none() } }

fn read(app: &App, load: Load) -> Task<Message> {
    Task::perform(read_agents(app.services.models.clone(), app.shell.workspace.cwd.clone()), move |result| own(Msg::Loaded { load: load.clone(), result }))
}

pub fn refresh(app: &App) -> Task<Message> { read(app, Load::Refresh) }

pub fn listed(app: &App) -> impl Iterator<Item = (&str, bool)> { app.agents().files.iter().map(|file| (file.definition.name(), file.enabled)) }

fn tool_choices(app: &App) -> (Vec<String>, Option<String>) {
    let defaults = |reason: String| (bridge::DEFAULT_TOOLS.iter().map(|tool| (*tool).to_owned()).collect(), Some(format!("Showing omp's default tools: {reason}")));
    match omgui_ui_session::hooks::omp_tool_names(app) {
        Some(Ok(tools)) if !tools.is_empty() => (tools, None),
        Some(Ok(_)) => defaults("omp reported no tools".to_owned()),
        Some(Err(error)) => defaults(error),
        None if app.services.harnesses.runnable(OMP).is_none() => defaults("omp isn't available".to_owned()),
        None => (bridge::DEFAULT_TOOLS.iter().map(|tool| (*tool).to_owned()).collect(), None),
    }
}

pub fn open(app: &mut App) -> Task<Message> { open_for(app, Load::New) }

fn open_for(app: &mut App, load: Load) -> Task<Message> {
    if !is_omp(app) {
        app.notify(OMP_ONLY);
        return Task::none();
    }
    let read = read(app, load);
    Task::batch([omgui_ui_core::shell::show_screen(app, "agents"), read, omgui_ui_session::hooks::relist_omp_tools(app), super::models::read_catalog_if_missing(app)])
}

pub fn view_configs(app: &App) -> Option<Element<'_, Message>> { (is_omp(app) && app.agents().ready).then(|| app.agents().body(app)) }

pub fn view_screen(app: &App) -> Element<'_, Message> {
    let close = action("Close", ButtonKind::Ghost, Some(own(Msg::Close))).into();
    column![section_header("Agents", [close]), app.agents().body(app)].spacing(sp(SpaceRole::M)).padding(sp(SpaceRole::M)).into()
}

pub fn update(app: &mut App, msg: Msg) -> Task<Message> {
    let is_edit = matches!(msg, Msg::Name(_) | Msg::Description(_) | Msg::Model(_) | Msg::Thinking(_) | Msg::Tool(..) | Msg::Spawn(..) | Msg::Body(_));
    let cwd = app.shell.workspace.cwd.clone();
    let (tools, _) = tool_choices(app);
    let s = app.agents_mut();
    let notice = match msg {
        Msg::Loaded { load, result: Ok(data) } => {
            let (notice, task) = loaded(app, load, data);
            if let Some(notice) = notice {
                app.notify(notice);
            }
            return task;
        }
        Msg::Loaded { load, result: Err(error) } => (load != Load::Refresh).then_some(error),
        Msg::Close => return omgui_ui_core::shell::close_screen(app, "agents"),
        Msg::Save => {
            (s.pending, s.show_errors) = (None, true);
            s.save(&cwd, &tools)
        }
        Msg::Toggle => s.toggle(&cwd),
        Msg::Delete => set(&mut s.pending, s.editing.clone().map(Pending::Delete)),
        Msg::Cancel => set(&mut s.pending, None),
        Msg::Confirm => match s.pending.take() {
            Some(Pending::Replace(path)) => s.replace(&path, &cwd, &tools),
            Some(Pending::Delete(path)) => s.delete(&path, &cwd),
            None => None,
        },
        Msg::Template(label) => {
            let copied = s.templates().iter().position(|template| *template == label).and_then(|index| index.checked_sub(1));
            s.fill(copied, true);
            None
        }
        Msg::New => s.fill(None, false),
        Msg::Pick(index) => s.edit(index),
        Msg::Name(name) => set(&mut s.name, name),
        Msg::Description(description) => set(&mut s.description, description),
        Msg::Model(choice) => {
            s.model = s.model_choice(&choice);
            None
        }
        Msg::Thinking(choice) => set(&mut s.thinking, (choice != THINKING_DEFAULT).then_some(choice)),
        Msg::Tool(tool, on) => toggle(&mut s.tools_on, tool, on),
        Msg::Spawn(agent, on) => toggle(&mut s.spawns_on, agent, on),
        Msg::Body(action) => {
            s.body.perform(action);
            None
        }
    };
    if app.agents().show_errors && is_edit {
        app.agents_mut().check(&tools);
    }
    if let Some(notice) = notice {
        app.notify(notice);
    }
    Task::none()
}

fn set<T>(slot: &mut T, value: T) -> Option<String> {
    *slot = value;
    None
}

fn toggle(list: &mut Vec<String>, item: String, on: bool) -> Option<String> {
    list.retain(|entry| *entry != item);
    if on {
        list.push(item);
    }
    None
}

fn loaded(app: &mut App, load: Load, data: Data) -> (Option<String>, Task<Message>) {
    let s = app.agents_mut();
    s.agent_dir = Some(data.agent_dir);
    s.set_files(data.files);
    s.ready |= load != Load::Refresh;
    let miss = match &load {
        Load::Refresh => return (None, Task::none()),
        Load::Edit(name) => match s.files.iter().position(|file| file.definition.name() == name.as_str()) {
            Some(index) => { drop(s.edit(index)); None }
            None => Some(name.clone()),
        },
        Load::New => { drop(s.fill(None, false)); None }
    };
    if let Some(name) = miss {
        let close = if omgui_ui_core::shell::screen_is(app, "agents") { omgui_ui_core::shell::close_screen(app, "agents") } else { Task::none() };
        return (Some(format!("No agent named {name}")), close);
    }
    let notice = (!data.broken.is_empty()).then(|| format!("Some agent files can't be read: {}", data.broken.join("; ")));
    (notice, Task::none())
}

impl State {
    fn set_files(&mut self, files: Vec<AgentFile>) {
        self.files = files;
        self.template = self.template.filter(|index| *index < self.files.len());
    }

    fn fill(&mut self, base: Option<usize>, copy: bool) -> Option<String> {
        let file = base.and_then(|index| self.files.get(index));
        let def = file.map(|file| &file.definition);
        self.base = file.map(|file| file.path.clone());
        self.template = base.filter(|_| copy);
        self.name = def.map_or_else(String::new, |def| if copy { format!("{}-copy", def.name()) } else { def.name().to_owned() });
        self.description = def.map_or_else(String::new, |def| def.description().to_owned());
        self.model = def.and_then(AgentDefinition::model);
        self.thinking = def.and_then(|def| def.thinking_level().map(str::to_owned));
        self.tools_on = def.and_then(AgentDefinition::tools).unwrap_or_default();
        self.spawns_on = def.and_then(AgentDefinition::spawns).unwrap_or_default();
        self.body = text_editor::Content::with_text(def.map_or("", AgentDefinition::body));
        (self.errors, self.show_errors, self.editing, self.pending) = (Vec::new(), false, None, None);
        None
    }

    fn edit(&mut self, index: usize) -> Option<String> {
        let path = self.files.get(index)?.path.clone();
        self.fill(Some(index), false);
        set(&mut self.editing, Some(path))
    }

    fn edit_path(&mut self, path: &Path) {
        if let Some(index) = self.files.iter().position(|file| file.path == path) {
            self.edit(index);
        }
    }

    fn other_agents(&self) -> Vec<String> {
        let mut names: Vec<String> = Vec::new();
        for name in self.files.iter().map(|file| file.definition.name()) {
            if name != self.name.trim() && !names.iter().any(|n| n == name) {
                names.push(name.to_owned());
            }
        }
        names
    }

    fn definition(&self, known_tools: &[String]) -> Result<AgentDefinition> {
        let mut def = match self.base.as_ref().and_then(|base| self.files.iter().find(|file| file.path == *base)) {
            Some(file) => file.definition.clone(),
            None => AgentDefinition::new("", "")?,
        };
        let (name, description, body) = (self.name.trim(), self.description.trim(), self.body.text());
        let (tools, spawns) = (ordered(&self.tools_on, known_tools), ordered(&self.spawns_on, &self.other_agents()));
        if name != def.name() { def.set_name(name)?; }
        if description != def.description() { def.set_description(description)?; }
        if self.model != def.model() { def.set_model(self.model.clone())?; }
        if self.thinking.as_deref() != def.thinking_level() { def.set_thinking_level(self.thinking.as_deref())?; }
        if tools != def.tools() { def.set_tools(tools)?; }
        if spawns != def.spawns() { def.set_spawns(spawns)?; }
        if body != def.body() { def.set_body(body); }
        Ok(def)
    }

    fn check(&mut self, tools: &[String]) -> Option<AgentDefinition> {
        let known: Vec<String> = self.files.iter().map(|file| file.definition.name().to_owned()).collect();
        match self.definition(tools) {
            Ok(def) => {
                self.errors = agents::validate(&def, tools, &known);
                self.errors.is_empty().then_some(def)
            }
            Err(error) => {
                self.errors = vec![FieldError { field: "form", message: error.to_string() }];
                None
            }
        }
    }

    fn save(&mut self, project: &Path, tools: &[String]) -> Option<String> {
        let definition = self.check(tools)?;
        if self.agent_dir.is_none() {
            return self.set_error("form", "omp's agent directory isn't known yet".to_owned());
        }
        let clash = self.files.iter().find(|file| file.definition.name() == definition.name() && Some(&file.path) != self.editing.as_ref()).map(|file| file.path.clone());
        match (clash, self.editing.clone()) {
            (Some(path), _) => {
                self.pending = Some(Pending::Replace(path));
                None
            }
            (None, Some(path)) => {
                let result = self.overwrite(&definition, &path);
                self.saved(&definition, result, project)
            }
            (None, None) => {
                let result = agents::write(&self.user_agents(), &definition, Overwrite::No);
                self.saved(&definition, result, project)
            }
        }
    }

    fn replace(&mut self, path: &Path, project: &Path, tools: &[String]) -> Option<String> {
        let old = self.editing.clone();
        let notice = match self.definition(tools) {
            Ok(definition) => {
                let result = self.overwrite(&definition, path);
                self.saved(&definition, result, project)
            }
            Err(error) => return self.show_error(error),
        };
        if let Some(old) = old.filter(|old| old != path && old.exists())
            && self.editing.as_deref() == Some(path)
            && let Err(error) = agents::delete(&old)
        {
            self.set_error("form", error.to_string());
        }
        notice
    }

    fn user_agents(&self) -> PathBuf { self.agent_dir.clone().unwrap_or_default().join("agents") }

    fn overwrite(&self, definition: &AgentDefinition, path: &Path) -> Result<PathBuf> {
        let dir = path.parent().map(Path::to_path_buf).unwrap_or_else(|| self.user_agents());
        let enabled = self.files.iter().find(|file| file.path == path).is_none_or(|file| file.enabled);
        let written = agents::write(&dir, definition, Overwrite::Yes)?;
        if path != written && path.exists() {
            agents::delete(path)?;
        }
        if enabled { Ok(written) } else { agents::set_enabled(&written, false) }
    }

    fn saved(&mut self, definition: &AgentDefinition, result: Result<PathBuf>, project: &Path) -> Option<String> {
        let path = match result {
            Ok(path) => path,
            Err(error) => return self.show_error(error),
        };
        self.relist(project);
        self.edit_path(&path);
        Some(format!("Saved {}. omp sessions started from now on can use it; sessions already running won't.", definition.name()))
    }

    fn show_error(&mut self, error: Error) -> Option<String> {
        let name = error.code == Errc::AlreadyExists || (error.code == Errc::InvalidArgument && error.msg.starts_with("invalid value for name"));
        self.set_error(if name { "name" } else { "form" }, error.to_string())
    }

    fn set_error(&mut self, field: &'static str, message: String) -> Option<String> {
        self.pending = None;
        self.errors.retain(|error| error.field != field);
        self.errors.push(FieldError { field, message });
        None
    }

    fn toggle(&mut self, project: &Path) -> Option<String> {
        let path = self.editing.clone()?;
        let enabled = self.files.iter().find(|file| file.path == path)?.enabled;
        match agents::set_enabled(&path, !enabled) {
            Ok(path) => {
                let verb = if enabled { "Disabled" } else { "Enabled" };
                let notice = format!("{verb} {}. omp sessions started from now on pick up the change; sessions already running won't.", self.name);
                self.relist(project);
                self.edit_path(&path);
                Some(notice)
            }
            Err(error) => self.show_error(error),
        }
    }

    fn delete(&mut self, path: &Path, project: &Path) -> Option<String> {
        if let Err(error) = agents::delete(path) {
            return self.show_error(error);
        }
        let notice = format!("Deleted {}. omp sessions started from now on won't have it; sessions already running keep it.", self.name);
        self.relist(project);
        self.fill(None, false);
        Some(notice)
    }

    fn relist(&mut self, project: &Path) {
        let Some(agent_dir) = &self.agent_dir else { return };
        let (files, _) = agents::list(agent_dir, Some(project));
        self.set_files(files);
    }

    fn body<'a>(&'a self, app: &'a App) -> Element<'a, Message> {
        width_responsive(move |available| self.split_body(app, available))
    }

    fn split_body<'a>(&'a self, app: &'a App, available: f32) -> Element<'a, Message> {
        let mut list = column![action("New agent", ButtonKind::Secondary, Some(own(Msg::New)))].spacing(sp(SpaceRole::Xs));
        if self.files.is_empty() {
            list = list.push(label("No agents yet", TextRole::Label, Tone::Muted));
        }
        for (index, file) in self.files.iter().enumerate() {
            let source = if file.source == AgentSource::User { "User" } else { "Project" };
            let detail = if file.enabled { source.to_owned() } else { format!("{source}  ·  disabled") };
            list = list.push(two_line_row(file.definition.name(), detail, self.editing.as_ref() == Some(&file.path), own(Msg::Pick(index))));
        }
        let list = container(scrollable(list).height(Fill)).width(width(LayoutRole::NavWidth).min(available * 0.4));
        let form = scrollable(container(self.form(app)).padding(omgui_ui_kit::theme::pad_x(SpaceRole::M))).style(style::scrollbar).width(Fill).height(Fill);
        row![list, form].spacing(sp(SpaceRole::L)).height(Fill).into()
    }

    fn field<'a>(&'a self, name: &'static str, key: &str, input: impl Into<Element<'a, Message>>) -> Element<'a, Message> {
        let errors = self.errors.iter().filter(|error| error.field == key).map(|error| label(error.message.as_str(), TextRole::Caption, Tone::Danger).into());
        column![label(name, TextRole::Label, Tone::Muted), input.into()].extend(errors).spacing(sp(SpaceRole::Xs)).into()
    }

    fn form<'a>(&'a self, app: &'a App) -> Element<'a, Message> {
        let mut form = column![].spacing(sp(SpaceRole::M)).max_width(width(LayoutRole::ContentWidth));
        let question = self.pending.as_ref().map(|pending| match pending {
            Pending::Replace(_) => (format!("Replace {}?", self.name.trim()), "Replace"),
            Pending::Delete(_) => (format!("Delete {}?", self.name), "Delete"),
        });
        if let Some((question, yes)) = question {
            form = form.push(confirm(question, yes, "Cancel", Some(own(Msg::Confirm)), own(Msg::Cancel)));
        }
        if let Some(path) = &self.editing {
            let enabled = self.files.iter().find(|file| file.path == *path).is_none_or(|file| file.enabled);
            let toggle = action(if enabled { "Disable" } else { "Enable" }, ButtonKind::Secondary, Some(own(Msg::Toggle)));
            form = form.push(row![toggle, action("Delete", ButtonKind::Danger, Some(own(Msg::Delete)))].spacing(sp(SpaceRole::S)));
        }
        let form_errors: Vec<String> = self.errors.iter().filter(|error| error.field == "form").map(|error| error.message.clone()).collect();
        if !form_errors.is_empty() {
            form = form.push(errors(form_errors));
        }
        let templates = self.templates();
        let template = templates[self.template.map_or(0, |index| index + 1)].clone();
        let mut models = vec![MODEL_DEFAULT.to_owned()];
        models.extend(super::models::omp_selectors(app));
        let model = self.model.as_ref().map_or_else(|| MODEL_DEFAULT.to_owned(), |spec| spec.entries().join(", "));
        if !models.contains(&model) {
            models.push(model.clone());
        }
        let levels: Vec<String> = std::iter::once(THINKING_DEFAULT.to_owned()).chain(THINKING_LEVELS.map(str::to_owned)).collect();
        let thinking = self.thinking.clone().unwrap_or_else(|| THINKING_DEFAULT.to_owned());
        form = form
            .push(self.field("Template", "template", pick(templates, Some(template), "Blank", |t| own(Msg::Template(t)))))
            .push(self.field("Name", "name", field("my-agent", &self.name, |s| own(Msg::Name(s)))))
            .push(self.field("Description", "description", field("What the agent is for", &self.description, |s| own(Msg::Description(s)))))
            .push(self.field("Model", "model", pick(models, Some(model), MODEL_DEFAULT, |s| own(Msg::Model(s)))))
            .push(self.field("Thinking level", "thinkingLevel", pick(levels, Some(thinking), THINKING_DEFAULT, |s| own(Msg::Thinking(s)))));
        let (tool_names, tools_note) = tool_choices(app);
        let tools = column![checks(&tool_names, &self.tools_on, Msg::Tool)]
            .push(tools_note.map(|note| label(note, TextRole::Caption, Tone::Muted)))
            .push(self.tools_on.is_empty().then(|| label("None ticked: the agent gets omp's default tools", TextRole::Caption, Tone::Muted)))
            .spacing(sp(SpaceRole::Xs));
        let others = self.other_agents();
        let spawns = if others.is_empty() && self.spawns_on.is_empty() { label("No other agents to spawn", TextRole::Caption, Tone::Muted).into() } else { checks(&others, &self.spawns_on, Msg::Spawn) };
        let save = row![action("Save", ButtonKind::Primary, Some(own(Msg::Save))), Space::new().width(Fill)].align_y(Alignment::Center);
        let prompt = editor(&self.body, "The agent's system prompt", Some(|a| own(Msg::Body(a))));
        form.push(self.field("Tools", "tools", tools)).push(self.field("May spawn", "spawns", spawns)).push(self.field("Prompt", "body", prompt)).push(save).into()
    }

    fn templates(&self) -> Vec<String> { std::iter::once("Blank".to_owned()).chain(self.files.iter().map(|file| format!("Copy of {}", file.definition.name()))).collect() }

    fn model_choice(&self, label: &str) -> Option<ModelSpec> {
        match &self.model {
            _ if label == MODEL_DEFAULT => None,
            Some(current) if current.entries().join(", ") == label => Some(current.clone()),
            _ => Some(ModelSpec::One(label.to_owned())),
        }
    }
}

fn checks<'a>(names: &[String], selected: &[String], message: fn(String, bool) -> Msg) -> Element<'a, Message> {
    let extras = selected.iter().filter(|item| !names.contains(item));
    column(names.iter().chain(extras).map(|name| {
        let item = name.clone();
        check(selected.contains(name), name.clone(), move |on| own(message(item.clone(), on)))
    }))
    .spacing(sp(SpaceRole::Xs))
    .into()
}

fn ordered(selected: &[String], known: &[String]) -> Option<Vec<String>> {
    let mut out: Vec<String> = known.iter().filter(|item| selected.contains(item)).cloned().collect();
    out.extend(selected.iter().filter(|item| !known.contains(item)).cloned());
    (!out.is_empty()).then_some(out)
}

async fn read_agents(backend: Backend, project: PathBuf) -> Result<Data, String> {
    let agent_dir = backend.files().await.map_err(|error| format!("Can't find omp's agent directory: {error}"))?.agent_dir;
    let (files, broken) = agents::list(&agent_dir, Some(&project));
    let broken = broken.into_iter().map(|(path, error)| format!("{}: {error}", path.display())).collect();
    Ok(Data { agent_dir, files, broken })
}
