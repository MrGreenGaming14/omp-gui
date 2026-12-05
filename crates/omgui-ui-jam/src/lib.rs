mod board;
mod canvas;
mod chip;
mod editor;
mod empty;
mod graph;
mod header;
mod keys;
mod runs;

use std::{collections::HashMap, sync::Arc};

use iced::futures::{StreamExt, stream};
use iced::widget::{column, responsive};
use iced::{Element, Fill, Subscription, Task};
use omgui_jam::{USER, board::{Board, Event, Unread}, run::{Run, RunStatus}};
use omgui_ui_core::{app::{App, FeatureMsg, Message}, commands::Command, shell};
use omgui_ui_session::{hooks, sessions::StateAccess as _};

pub use chip::chip;
pub use keys::key;

const NARROW: f32 = 600.0;

#[derive(Default)]
pub struct State {
    jams: HashMap<String, JamUi>,
}

pub trait StateAccess {
    fn jam(&self) -> &State;
    fn jam_mut(&mut self) -> &mut State;
}

impl StateAccess for App {
    fn jam(&self) -> &State { self.state() }
    fn jam_mut(&mut self) -> &mut State { self.state_mut() }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
enum Page { #[default] Board, Graph }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Tile { Jam, Board, Graph }

impl Tile {
    fn id(self) -> &'static str { match self { Self::Jam => "jam", Self::Board => "jam.board", Self::Graph => "jam.graph" } }
    fn index(self) -> usize { match self { Self::Jam => 0, Self::Board => 1, Self::Graph => 2 } }
}

pub(crate) struct JamUi {
    pub snapshot: Option<Arc<Board>>,
    pub board: board::State,
    pub graph: graph::State,
    pub runs: Vec<Result<Run, String>>,
    pub history: Option<String>,
    unread: Vec<Unread>,
    chip_open: bool,
    pages: [Page; 3],
    headers: [header::State; 3],
    error: Option<String>,
}

impl Default for JamUi {
    fn default() -> Self {
        Self { snapshot: None, board: board::State::default(), graph: graph::State::default(), runs: Vec::new(), history: None,
            unread: Vec::new(), chip_open: false, pages: [Page::Board, Page::Board, Page::Graph], headers: std::array::from_fn(|_| header::State::default()), error: None }
    }
}

impl JamUi {
    fn records(&self) -> impl DoubleEndedIterator<Item = &Run> { self.runs.iter().filter_map(|run| run.as_ref().ok()) }
    fn live_run(&self) -> Option<&Run> { self.records().rfind(|run| matches!(run.status, RunStatus::Running | RunStatus::Paused)) }
    fn primary_run(&self) -> Option<&Run> { self.live_run().or_else(|| self.records().next_back()) }
    pub fn selected_run(&self) -> Option<&Run> {
        self.history.as_ref().and_then(|id| self.records().find(|run| &run.id == id)).or_else(|| self.primary_run())
    }
}

#[derive(Clone, Debug)]
pub(crate) enum Msg {
    Load(String), Changed(Result<Event, u64>), Board(board::Msg), Graph(graph::Msg), Header(Tile, header::Msg), Chip(chip::Msg),
    ShowNode { run: Option<String>, path: String }, ShowPosts { author: String }, ShowChannel(String), PrimeComposer,
}

impl FeatureMsg for Msg {
    fn update(self, app: &mut App) -> Task<Message> { update(app, self) }
}

pub(crate) fn active_root(app: &App) -> Option<String> { hooks::jam_root(app, app.sessions().active.as_ref()?.as_str()) }

pub(crate) fn current(app: &App) -> Option<&JamUi> { app.jam().jams.get(&active_root(app)?) }
pub(crate) fn current_mut(app: &mut App) -> Option<&mut JamUi> {
    let root = active_root(app)?;
    app.jam_mut().jams.get_mut(&root)
}

pub fn subscription(app: &App) -> Subscription<Message> {
    let boards = app.services.boards.clone();
    let changes = omgui_ui_core::watch::watch("jam-ui", move || boards.subscribe(), |event| Some(Message::from(Msg::Changed(event))));
    let load = active_root(app).map_or_else(Subscription::none, |root| Subscription::run_with(root, |root| {
        stream::iter([Message::from(Msg::Load(root.clone()))]).chain(stream::pending())
    }));
    Subscription::batch([changes, load])
}

pub(crate) fn refresh(app: &mut App, root: String) {
    let snapshot = app.services.boards.load(&root);
    let ui = app.jam_mut().jams.entry(root).or_default();
    match snapshot {
        Ok(snapshot) => {
            ui.error = None;
            if ui.snapshot.as_ref().is_some_and(|old| Arc::ptr_eq(old, &snapshot)) { return; }
            ui.board.refresh(&snapshot);
            ui.unread = snapshot.unread(USER);
            let prior = ui.snapshot.replace(snapshot);
            let snapshot = ui.snapshot.as_ref().unwrap();
            for (index, entry) in snapshot.runs.iter().enumerate() {
                let old = prior.as_ref().and_then(|old| old.runs.get(index)).filter(|old| old.id == entry.id);
                if old == Some(entry) { continue; }
                if old.is_some_and(|old| old.record == entry.record) {
                    if let Ok(run) = &ui.runs[index] { ui.graph.refresh(entry, old, run, Some(run)); }
                    continue;
                }
                let run = Run::from_record(&entry.record);
                if let Ok(run) = &run {
                    let previous = old.and_then(|_| ui.runs.get(index)).and_then(|entry| entry.as_ref().ok());
                    ui.graph.refresh(entry, old, run, previous);
                }
                if let Some(slot) = ui.runs.get_mut(index) { *slot = run; } else { ui.runs.push(run); }
            }
            ui.runs.truncate(snapshot.runs.len());
        }
        Err(error) => ui.error = Some(error.to_string()),
    }
}

fn update(app: &mut App, msg: Msg) -> Task<Message> {
    match msg {
        Msg::Load(root) => refresh(app, root),
        Msg::Changed(Ok(event)) => {
            let root = event.root();
            if app.jam().jams.contains_key(root) || active_root(app).as_deref() == Some(root) { refresh(app, root.to_owned()); }
        }
        Msg::Changed(Err(_)) => {
            let roots: Vec<_> = app.jam().jams.keys().cloned().collect();
            for root in roots { refresh(app, root); }
        }
        Msg::Board(msg) => return board::update(app, msg),
        Msg::Graph(msg) => return graph::update(app, msg),
        Msg::Header(tile, msg) => return header::update(app, tile, msg),
        Msg::Chip(msg) => return chip::update(app, msg),
        Msg::PrimeComposer => return empty::prime(app),
        Msg::ShowNode { run, path } => {
            let tile = keys::focused_tile(app).unwrap_or(Tile::Jam);
            if let Some(ui) = current_mut(app) { ui.pages[tile.index()] = Page::Graph; ui.history = run; }
            return graph::update(app, graph::Msg::Select(path));
        }
        Msg::ShowPosts { author } => {
            let tile = keys::focused_tile(app).unwrap_or(Tile::Jam);
            if let Some(ui) = current_mut(app) { ui.pages[tile.index()] = Page::Board; }
            return board::update(app, board::Msg::Author(author));
        }
        Msg::ShowChannel(channel) => {
            let tile = keys::focused_tile(app).unwrap_or(Tile::Jam);
            if let Some(ui) = current_mut(app) { ui.pages[tile.index()] = Page::Board; }
            return board::update(app, board::Msg::Channel(channel));
        }
    }
    Task::none()
}

pub const COMMANDS: &[Command] = &[
    Command::new("jam.open", "Open Jam board", "Jam", |app, _| open(app, Tile::Jam, Page::Board)),
    Command::new("jam.runs", "Open Jam graph", "Jam", |app, _| open(app, Tile::Jam, Page::Graph)),
];

fn open(app: &mut App, tile: Tile, page: Page) -> Task<Message> {
    if let Some(root) = active_root(app) {
        refresh(app, root);
        if let Some(ui) = current_mut(app) { ui.pages[tile.index()] = page; if page == Page::Graph { ui.history = None; } }
    }
    shell::open_tab(app, tile.id())
}

pub fn view(app: &App) -> Element<'_, Message> { view_tile(app, Tile::Jam) }
pub fn view_board(app: &App) -> Element<'_, Message> { view_tile(app, Tile::Board) }
pub fn view_graph(app: &App) -> Element<'_, Message> { view_tile(app, Tile::Graph) }

fn view_tile(app: &App, tile: Tile) -> Element<'_, Message> {
    let Some(root) = active_root(app) else { return empty::no_jam(app); };
    let Some(ui) = app.jam().jams.get(&root) else { return empty::notice("Loading Jam…"); };
    if let Some(error) = &ui.error { return empty::notice(error); }
    responsive(move |size| {
        let body = match ui.pages[tile.index()] {
            Page::Board => board::view(app, size.width),
            Page::Graph if ui.selected_run().is_none() => empty::no_graph(),
            Page::Graph => graph::view(app, size.width),
        };
        column![header::top(app, ui, tile, size.width), header::status(ui, tile, size.width), body].height(Fill).into()
    }).into()
}
