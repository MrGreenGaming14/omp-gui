use std::collections::BTreeMap;

use iced::widget::{Space, button, column, container, row, scrollable, text_input, tooltip};
use iced::{Center, Element, Fill, FillPortion, Task};
use omgui_jam::{graph::{self, ConfigInfo}, run::{Control, NodeState, Run, RunStatus}};
use omgui_ui_core::app::{App, Message};
use omgui_ui_core::shell::picker::{self, Choice};
use omgui_ui_kit::icons::Icon;
use omgui_ui_kit::{style::{self, ButtonKind as B, Surface, Tone}, text::format_clock, theme::{ColorRole as C, LayoutRole as L, SpaceRole as S, TextRole as T, for_theme, sp, tokens, width}, widgets::{self as w, popover}};
use omgui_ui_session::hooks;

use super::{JamUi, Page, Tile, active_root, board, current, current_mut, refresh};

#[derive(Default)]
pub(super) struct State {
    menu: Option<Menu>,
    configs: Vec<ConfigInfo>,
    prompt: Option<Prompt>,
    error: Option<String>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Menu { Configs, More }

const PERMISSIONS: [(&str, &str, &str); 3] = [
    ("ask", "Ask first", "Programs and agent actions ask"),
    ("tools", "Auto agents", "Agent actions run; programs ask"),
    ("full", "Full access", "Everything runs without asking"),
];

#[derive(Clone, Debug)]
pub(super) enum Start { Config(String), Blank, Again(String) }

impl Start {
    fn name(&self) -> &str { match self { Self::Config(name) => name, Self::Blank => "Blank", Self::Again(_) => "this graph again" } }
}

enum Prompt {
    Start { start: Start, replace: Option<String>, args: BTreeMap<String, (String, bool)> },
    Cancel(String),
    Save { run: String, name: String, global: bool },
}

#[derive(Clone, Debug)]
pub(super) enum Msg {
    Page(Page), Menu(Option<Menu>), Pick(Start), Arg(String, String), Start, Cancel(String), ConfirmCancel,
    Control(String, Control), SaveAs(String), SaveName(String), SaveWhere, Save, Dismiss, History(Option<String>),
    MarkAllRead, NewTile(Page), Permissions(&'static str),
}

fn send(tile: Tile, msg: Msg) -> Message { Message::from(super::Msg::Header(tile, msg)) }

pub(super) fn escape(app: &mut App, tile: Tile) -> bool {
    let Some(ui) = current_mut(app) else { return false; };
    let state = &mut ui.headers[tile.index()];
    if state.menu.take().is_some() { return true; }
    let closed = state.prompt.take().is_some() || state.error.is_some();
    state.error = None;
    closed
}

pub(super) fn mark_read(app: &mut App) -> Task<Message> {
    board::update(app, board::Msg::MarkAllRead)
}

pub(super) fn update(app: &mut App, tile: Tile, msg: Msg) -> Task<Message> {
    let Some(root) = active_root(app) else { return Task::none(); };
    let i = tile.index();
    match msg {
        Msg::Page(page) => if let Some(ui) = current_mut(app) { ui.pages[i] = page; ui.headers[i].menu = None; },
        Msg::Menu(menu) => {
            let Some(ui) = current(app) else { return Task::none(); };
            let menu = menu.filter(|menu| ui.headers[i].menu != Some(*menu));
            let configs = (menu == Some(Menu::Configs)).then(|| hooks::jam_configs(app, &root));
            let state = &mut current_mut(app).unwrap().headers[i];
            state.menu = menu;
            if let Some(configs) = configs { state.configs = configs; }
        }
        Msg::Pick(start) => {
            refresh(app, root.clone());
            let ui = current_mut(app).unwrap();
            let replace = ui.live_run().map(|run| run.id.clone());
            let same = matches!(&start, Start::Config(name) if ui.live_run().and_then(|run| run.config.as_ref()) == Some(name));
            let state = &mut ui.headers[i];
            state.menu = None;
            state.error = None;
            state.prompt = None;
            if same { return Task::none(); }
            let args = if let Start::Config(name) = &start {
                let Some(config) = state.configs.iter().find(|item| &item.name == name) else { return Task::none(); };
                let parsed = std::fs::read_to_string(&config.path).map_err(|error| format!("{}: {error}", config.path.display()))
                    .and_then(|source| graph::parse(&config.path, &source).map_err(|errors| errors.iter().map(ToString::to_string).collect::<Vec<_>>().join("\n")));
                match parsed {
                    Ok(graph) => graph.args.into_iter().map(|(name, req)| (name, (String::new(), req == graph::ArgReq::Required))).collect(),
                    Err(error) => { state.error = Some(error); return Task::none(); }
                }
            } else { BTreeMap::new() };
            let run_now = args.is_empty() && replace.is_none();
            state.prompt = Some(Prompt::Start { start, replace, args });
            if run_now { return update(app, tile, Msg::Start); }
        }
        Msg::Arg(name, value) => if let Some(Prompt::Start { args, .. }) = current_mut(app).and_then(|ui| ui.headers[i].prompt.as_mut()) {
            if let Some((arg, _)) = args.get_mut(&name) { *arg = value; }
        },
        Msg::Start => {
            refresh(app, root.clone());
            let ui = current(app).unwrap();
            let Some(Prompt::Start { start, replace, args }) = ui.headers[i].prompt.as_ref() else { return Task::none(); };
            if args.values().any(|(value, required)| *required && value.is_empty()) { return Task::none(); }
            if ui.live_run().map(|run| &run.id).is_some_and(|id| replace.as_ref() != Some(id)) {
                let id = ui.live_run().unwrap().id.clone();
                let state = &mut current_mut(app).unwrap().headers[i];
                if let Some(Prompt::Start { replace, .. }) = state.prompt.as_mut() { *replace = Some(id); }
                state.error = Some("The current run changed. Confirm the replacement again.".into());
                return Task::none();
            }
            let replace = replace.is_some();
            let args = args.iter().filter(|(_, (value, _))| !value.is_empty()).map(|(name, (value, _))| (name.clone(), value.clone())).collect();
            let result = match start {
                Start::Config(name) => {
                    let name = name.clone();
                    hooks::jam_start_config(app, &root, &name, args, replace)
                }
                Start::Blank => hooks::jam_start_source(app, &root, &graph::to_toml(&super::editor::starter()), args, true, replace),
                Start::Again(id) => {
                    let Some(run) = ui.records().find(|run| &run.id == id) else { return Task::none(); };
                    let source = graph::to_toml(run.loaded.top());
                    let args = run.loaded.args.clone();
                    hooks::jam_start_source(app, &root, &source, args, false, replace)
                }
            };
            let ui = current_mut(app).unwrap();
            match result {
                Ok(task) => {
                    ui.headers[i].prompt = None;
                    ui.headers[i].error = None;
                    ui.pages[i] = Page::Graph;
                    ui.history = None;
                    refresh(app, root);
                    return task;
                }
                Err(error) => ui.headers[i].error = Some(error),
            }
        }
        Msg::Cancel(run) => {
            if let Some(ui) = current_mut(app) { ui.headers[i].prompt = Some(Prompt::Cancel(run)); }
        }
        Msg::ConfirmCancel => {
            let Some(Prompt::Cancel(run)) = current_mut(app).and_then(|ui| ui.headers[i].prompt.take()) else { return Task::none(); };
            return control(app, root, run, Control::Cancel);
        }
        Msg::Control(run, action) => return control(app, root, run, action),
        Msg::SaveAs(run) => if let Some(ui) = current_mut(app) {
            let state = &mut ui.headers[i];
            state.menu = None;
            state.error = None;
            state.prompt = Some(Prompt::Save { run, name: String::new(), global: false });
        },
        Msg::SaveName(value) => if let Some(Prompt::Save { name, .. }) = current_mut(app).and_then(|ui| ui.headers[i].prompt.as_mut()) { *name = value; },
        Msg::SaveWhere => if let Some(Prompt::Save { global, .. }) = current_mut(app).and_then(|ui| ui.headers[i].prompt.as_mut()) { *global = !*global; },
        Msg::Save => {
            let Some(ui) = current(app) else { return Task::none(); };
            let Some(Prompt::Save { run, name, global }) = ui.headers[i].prompt.as_ref() else { return Task::none(); };
            let Some(run) = ui.records().find(|record| &record.id == run) else { return Task::none(); };
            if name.trim().is_empty() { return Task::none(); }
            let result = hooks::jam_save_config(app, &root, name.trim(), &graph::to_toml(run.loaded.top()), *global);
            let state = &mut current_mut(app).unwrap().headers[i];
            state.error = result.err();
            if state.error.is_none() { state.prompt = None; }
        }
        Msg::Dismiss => if let Some(ui) = current_mut(app) { ui.headers[i].prompt = None; ui.headers[i].error = None; },
        Msg::History(id) => if let Some(ui) = current_mut(app) {
            ui.history = id;
            ui.pages[i] = Page::Graph;
            ui.headers[i].menu = None;
            ui.headers[i].prompt = None;
        },
        Msg::MarkAllRead => {
            if let Some(ui) = current_mut(app) { ui.headers[i].menu = None; }
            return mark_read(app);
        }
        Msg::Permissions(mode) => {
            let task = hooks::jam_permissions(app, &root, mode);
            refresh(app, root);
            return task;
        }
        Msg::NewTile(page) => {
            if let Some(ui) = current_mut(app) { ui.headers[i].menu = None; }
            let new = match page { Page::Board => Tile::Board, Page::Graph => Tile::Graph };
            let new = if new == tile { Tile::Jam } else { new };
            if !app.shell.layout_locked && !app.shell.tiles.holds(new.id()) {
                if let Some(pane) = app.shell.tiles.find(tile.id()).map(|(pane, _)| pane) {
                    app.shell.tiles.add(pane, new.id(), Some(iced::widget::pane_grid::Axis::Vertical));
                }
            }
            return super::open(app, new, page);
        }
    }
    Task::none()
}

fn control(app: &mut App, root: String, run: String, action: Control) -> Task<Message> {
    let task = hooks::jam_control(app, &root, &run, action);
    refresh(app, root);
    task
}

fn action<'a>(tile: Tile, text: impl iced::widget::text::IntoFragment<'a>, kind: B, msg: Msg) -> Element<'a, Message> {
    w::text_button(text, kind, Some(send(tile, msg)))
}

fn menu_row<'a>(tile: Tile, text: impl iced::widget::text::IntoFragment<'a>, msg: Msg) -> Element<'a, Message> {
    w::menu_row(None, text, false, send(tile, msg))
}

fn menu<'a>(body: impl Into<Element<'a, Message>>, menu_width: f32) -> Element<'a, Message> {
    container(scrollable(body).height(iced::Shrink)).width(menu_width).padding(sp(S::Xs)).style(style::container(Surface::Popup)).into()
}

fn permissions<'a>(app: &'a App, ui: &JamUi, tile: Tile, narrow: bool, popup_limit: f32) -> Element<'a, Message> {
    let current = ui.snapshot.as_ref().and_then(|board| board.permissions.as_deref()).unwrap_or("ask");
    let label = PERMISSIONS.iter().find(|(id, ..)| *id == current).map_or("Ask first", |(_, label, _)| *label);
    let choices = PERMISSIONS.iter().map(|&(id, label, detail)| Choice {
        label: label.to_owned(), detail: Some(detail.to_owned()), current: id == current, on: Some(send(tile, Msg::Permissions(id))),
    }).collect();
    let id = match tile { Tile::Jam => "jam.permissions", Tile::Board => "jam.board.permissions", Tile::Graph => "jam.graph.permissions" };
    if narrow {
        let menu = picker::menu(choices, true, width(L::ListWidth).min(popup_limit));
        picker::toggle(app, id, w::label(label, T::Label, Tone::Normal).into(), false, menu)
    } else {
        picker::picker(app, id, Icon::Shield, label.to_owned(), false, true, choices)
    }
}

pub(super) fn top<'a>(app: &'a App, ui: &'a JamUi, tile: Tile, available: f32) -> Element<'a, Message> {
    let state = &ui.headers[tile.index()];
    let page = ui.pages[tile.index()];
    let run = if page == Page::Board { ui.primary_run() } else { ui.selected_run() };
    let name = run.map_or("Saved jam configs", |run| run.config.as_deref().unwrap_or(run.loaded.top().name.as_str()));
    let popup_limit = (available - sp(S::M) * 2.0).max(0.0);
    let configs = (state.menu == Some(Menu::Configs)).then(|| {
        let mut items = column![container(w::label("Saved jam configs", T::Caption, Tone::Faint)).padding([sp(S::Xs), sp(S::S)])];
        let entries = column(state.configs.iter().map(|config| {
            let location = if config.global { "global" } else { ".omp/jams" };
            let title = row![w::label(config.name.as_str(), T::Mono, Tone::Normal), Space::new().width(Fill), w::label(location, T::Caption, Tone::Faint)].spacing(sp(S::S));
            let description = (!config.description.is_empty()).then(|| w::label(config.description.as_str(), T::Caption, Tone::Muted));
            let item = w::row_button(column![title, description], run.is_some_and(|run| run.config.as_deref() == Some(config.name.as_str())), send(tile, Msg::Pick(Start::Config(config.name.clone()))));
            w::tip(item, config.path.display().to_string(), tooltip::Position::Right)
        }));
        items = items.push(entries).push(iced::widget::rule::horizontal(1).style(style::rule)).push(menu_row(tile, "Blank", Msg::Pick(Start::Blank)));
        items = items.push(match run {
            Some(run) => menu_row(tile, "Save current as…", Msg::SaveAs(run.id.clone())),
            None => w::text_button("Save current as…", B::Ghost, None),
        });
        menu(items, (width(L::ListWidth) + sp(S::L) + sp(S::Xl)).min(popup_limit))
    });
    let more = (state.menu == Some(Menu::More)).then(|| {
        let mut items = column![];
        if page == Page::Graph {
            let primary = ui.primary_run().map(|run| &run.id);
            let mut earlier = ui.records().rev().filter(|run| Some(&run.id) != primary).peekable();
            if earlier.peek().is_some() {
                items = items.push(container(w::label("Earlier runs", T::Caption, Tone::Faint)).padding([sp(S::Xs), sp(S::S)]));
                if ui.history.is_some() { items = items.push(menu_row(tile, "Current run", Msg::History(None))); }
                items = items.extend(earlier.map(|run| {
                    let (status, tone) = run_status(run);
                    let started = if run.started == 0 { ui.snapshot.as_ref().and_then(|board| board.runs.iter().find(|entry| entry.id == run.id)).map_or(0, |entry| entry.created) } else { run.started };
                    let time = format_clock(started).unwrap_or_else(|| run.id.clone());
                    w::row_button(row![w::label(time, T::Body, Tone::Muted), Space::new().width(Fill), w::label(status, T::Body, tone)],
                        ui.history.as_deref() == Some(&run.id), send(tile, Msg::History(Some(run.id.clone()))))
                })).push(iced::widget::rule::horizontal(1).style(style::rule));
            }
        }
        let other = match page {
            Page::Board => menu_row(tile, "Open graph in new tile", Msg::NewTile(Page::Graph)),
            Page::Graph => menu_row(tile, "Open board in new tile", Msg::NewTile(Page::Board)),
        };
        menu(items.push(menu_row(tile, "Mark all read", Msg::MarkAllRead)).push(other), (width(L::NavWidth) - sp(S::M)).min(popup_limit))
    });
    let picker = button(w::label(format!("{name} ⌄"), T::Label, Tone::Normal)
        .font(iced::Font { weight: iced::font::Weight::Semibold, ..tokens().font(T::Label) }))
        .style(style::button(B::Secondary)).padding([sp(S::Xs), sp(S::S)]).on_press(send(tile, Msg::Menu(Some(Menu::Configs))));
    let config = popover(picker, configs).own_width().on_dismiss(send(tile, Msg::Menu(None)));
    let more = popover(action(tile, "⋯", B::Ghost, Msg::Menu(Some(Menu::More))), more).own_width().align_end().on_dismiss(send(tile, Msg::Menu(None)));
    let narrow = available < super::NARROW;
    let mut head = row![config].align_y(Center).spacing(sp(S::S));
    let inline = state.prompt.as_ref().and_then(|prompt| match prompt {
        Prompt::Start { start, replace, args } => {
            let label = if replace.is_some() { format!("Start {}? The current run is cancelled.", start.name()) } else { format!("Start {}?", start.name()) };
            let enabled = args.values().all(|(value, required)| !*required || !value.is_empty());
            let label = w::label(label, T::Body, Tone::Normal);
            let actions = row![action(tile, if replace.is_some() { "Keep current" } else { "Back" }, B::Ghost, Msg::Dismiss),
                w::text_button("Start", B::Primary, enabled.then(|| send(tile, Msg::Start)))].spacing(sp(S::S)).align_y(Center);
            let controls: Element<'_, Message> = if narrow { column![label, actions].spacing(sp(S::Xs)).into() }
                else { row![label, actions].spacing(sp(S::S)).align_y(Center).into() };
            if args.is_empty() { Some(controls) } else {
                let fields = column(args.iter().map(|(key, (value, required))| {
                    let key_id = key.clone();
                    row![w::label(if *required { format!("{key} (required)") } else { key.clone() }, T::Caption, Tone::Muted),
                        text_input(key, value).on_input(move |value| send(tile, Msg::Arg(key_id.clone(), value))).style(style::input)]
                        .align_y(Center).spacing(sp(S::S)).into()
                })).spacing(sp(S::Xs));
                Some(column![controls, fields].spacing(sp(S::Xs)).into())
            }
        }
        Prompt::Save { name, global, .. } => Some(row![text_input("Config name", name).on_input(move |value| send(tile, Msg::SaveName(value))).on_submit(send(tile, Msg::Save)).style(style::input),
            action(tile, if *global { "global" } else { ".omp/jams" }, B::Secondary, Msg::SaveWhere), action(tile, "Back", B::Ghost, Msg::Dismiss),
            w::text_button("Save", B::Primary, (!name.trim().is_empty()).then(|| send(tile, Msg::Save)))].spacing(sp(S::S)).align_y(Center).into()),
        Prompt::Cancel(_) => None,
    });
    let own_row = narrow || matches!(&state.prompt, Some(Prompt::Start { args, .. }) if !args.is_empty());
    let inline = if own_row { inline } else { head = head.push(inline); None };
    head = head.push(Space::new().width(Fill)).push(permissions(app, ui, tile, narrow, popup_limit)).push(more);
    strip(column![head, inline, state.error.as_deref().map(|error| w::label(error, T::Caption, Tone::Danger))].spacing(sp(S::Xs)))
}

pub(super) fn run_status(run: &Run) -> (&str, Tone) {
    match &run.status {
        RunStatus::Running => ("running", Tone::Accent), RunStatus::Paused => ("paused", Tone::Warn),
        RunStatus::Finished { outcome } => (outcome.as_deref().unwrap_or("finished"), Tone::Ok),
        RunStatus::Failed => ("failed", Tone::Danger), RunStatus::Cancelled => ("cancelled", Tone::Muted),
    }
}

fn strip<'a>(body: impl Into<Element<'a, Message>>) -> Element<'a, Message> {
    column![container(body).padding([sp(S::S), sp(S::M)]).width(Fill)
        .style(|theme| container::Style::default().background(for_theme(theme).color(C::Ground))), iced::widget::rule::horizontal(1).style(style::rule)].into()
}

fn segments(counts: [(usize, C); 4], narrow: bool) -> Element<'static, Message> {
    let line = row(counts.into_iter().filter(|(count, _)| *count > 0).map(|(count, color)| container(Space::new()).width(FillPortion(count.min(usize::from(u16::MAX)) as u16)).height(Fill)
        .style(move |theme| container::Style::default().background(for_theme(theme).color(color))).into()));
    container(line).width(sp(S::Xl) * if narrow { 2.5 } else { 5.0 }).height((sp(S::Xs) + sp(S::S)) / 2.0).style(style::container(Surface::Well)).into()
}

fn tab<'a>(tile: Tile, active: Page, page: Page, label: &'static str, trailing: Option<Element<'a, Message>>) -> Element<'a, Message> {
    let kind = B::Row { selected: active == page };
    button(row![w::label(label, T::Body, Tone::Normal), trailing].align_y(Center).spacing(sp(S::Xs)))
        .style(style::button(kind)).padding([sp(S::Xs), sp(S::S)]).on_press(send(tile, Msg::Page(page))).into()
}

pub(super) fn status(ui: &JamUi, tile: Tile, available: f32) -> Element<'_, Message> {
    let run = if ui.pages[tile.index()] == Page::Board { ui.primary_run() } else { ui.selected_run() };
    let unread = ui.board.unread_count();
    let held = ui.live_run().map_or(0, |run| run.nodes.iter().filter(|node| node.state == NodeState::Held).count());
    let active = ui.pages[tile.index()];
    let tabs = container(row![tab(tile, active, Page::Board, "Board", (unread > 0).then(|| w::label(unread.to_string(), T::Caption, Tone::Muted).into())),
        tab(tile, active, Page::Graph, "Graph", (held > 0).then(|| w::label(format!("{held} held"), T::Caption, Tone::Warn).into()))])
        .style(style::container(Surface::Well));
    let mut left = row![tabs].spacing(sp(S::S)).align_y(Center);
    let Some(run) = run else { return strip(left); };
    let top = &run.loaded.top().nodes;
    let total = top.len();
    let progress = &ui.graph.runs[&run.id];
    let (mut done, mut running, mut held) = (0, 0, 0);
    for node in top {
        match progress.progress(run, &node.id).0.map(|row| row.state) {
            Some(NodeState::Done | NodeState::Failed) => done += 1,
            Some(NodeState::Running) => running += 1,
            Some(NodeState::Held) => held += 1,
            _ => {}
        }
    }
    let (status, tone) = run_status(run);
    let status = if matches!(run.status, RunStatus::Finished { .. }) { "finished" } else { status };
    left = left.push(w::label(status, T::Body, tone));
    let narrow = available < super::NARROW;
    if total > 0 {
        left = left.push(segments([(done, C::Ok), (running, C::Accent), (held, C::Warn), (total - done - running - held, C::Raised)], narrow));
    }
    if available >= width(L::ListWidth) { left = left.push(w::label(format!("{done}/{total}"), T::Caption, Tone::Muted)); }
    let cancel = match &ui.headers[tile.index()].prompt { Some(Prompt::Cancel(id)) => id == &run.id, _ => false };
    let actions = if cancel {
        row![w::label("Cancel this run?", T::Body, Tone::Normal), action(tile, "Keep running", B::Ghost, Msg::Dismiss), action(tile, "Cancel run", B::Danger, Msg::ConfirmCancel)]
    } else if matches!(run.status, RunStatus::Running | RunStatus::Paused) {
        let (caption, control) = if run.status == RunStatus::Paused { ("Resume", Control::Resume) } else { ("Pause", Control::Pause) };
        let cancel = button(w::label("Cancel run", T::Body, Tone::Danger)).style(style::button(B::Ghost))
            .padding(style::button_padding(B::Ghost, [sp(S::Xs), sp(S::S)])).on_press(send(tile, Msg::Cancel(run.id.clone())));
        row![action(tile, caption, B::Secondary, Msg::Control(run.id.clone(), control)), cancel]
    } else {
        row![action(tile, "Run again", B::Secondary, Msg::Pick(Start::Again(run.id.clone())))]
    }.spacing(sp(S::Xs)).align_y(Center);
    if narrow { strip(column![left, actions].spacing(sp(S::Xs))) }
    else { strip(left.push(Space::new().width(Fill)).push(actions)) }
}
