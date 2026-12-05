use iced::{Task, keyboard::{Event, Key, Modifiers, key::Named}};
use omgui_ui_core::{app::{App, Message}, shell::windows::Detached};

use super::{Page, Tile, board, current, graph, header};

pub(super) fn focused_tile(app: &App) -> Option<Tile> {
    let windows = &app.shell.windows;
    let id = if windows.focused.is_some() && windows.focused != windows.main {
        windows.detached.iter().find_map(|(id, what)| match what {
            Detached::Tab(tab) if Some(*id) == windows.focused => Some(tab.as_str()),
            _ => None,
        })?
    } else {
        let tiles = &app.shell.tiles;
        let pane = tiles.focus?;
        let stack = tiles.grid.get(pane)?;
        let tab = stack.tabs.get(stack.active)?;
        if !tiles.rendered(tab) || windows.is_detached(tab) { return None; }
        tab.as_str()
    };
    [Tile::Jam, Tile::Board, Tile::Graph].into_iter().find(|tile| tile.id() == id)
}

pub fn key(app: &mut App, event: &Event) -> Option<Task<Message>> {
    let tile = focused_tile(app)?;
    let Event::KeyPressed { key, modifiers, .. } = event else { return None; };
    if app.shell.palette.is_open() || app.shell.picker.is_some() || app.shell.tiles.menu.is_some() || app.shell.windows.overlay.is_some() || app.shell.screen.is_some() { return None; }
    let page = current(app).map(|ui| ui.pages[tile.index()]);
    if modifiers.difference(Modifiers::CTRL).is_empty() && modifiers.control() {
        let tab = match key.as_ref() { Key::Character("1") => Some(Page::Board), Key::Character("2") => Some(Page::Graph), _ => None };
        if let Some(tab) = tab { return Some(header::update(app, tile, header::Msg::Page(tab))); }
    }
    if key.as_ref() == Key::Named(Named::Escape) && !modifiers.control() && !modifiers.alt() && !modifiers.logo() {
        if header::escape(app, tile) { return Some(Task::none()); }
        return Some(match page {
            Some(Page::Board) => board::update(app, board::Msg::Escape),
            Some(Page::Graph) => graph::update(app, graph::Msg::Escape),
            None => Task::none(),
        });
    }
    match page? {
        Page::Board => {
            let msg = match key.as_ref() {
                Key::Character("n" | "N") if modifiers.is_empty() => board::Msg::NewPost,
                Key::Named(Named::Enter) if modifiers.is_empty() && board::confirming(app) => board::Msg::Keep,
                Key::Named(Named::Enter) if *modifiers == Modifiers::CTRL => board::Msg::SubmitFocused,
                _ => return None,
            };
            Some(board::update(app, msg))
        }
        Page::Graph => graph::key(app, key, *modifiers).map(|msg| graph::update(app, msg)),
    }
}
