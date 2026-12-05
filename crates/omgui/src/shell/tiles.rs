//! Tile catalog and pane-grid rendering; layout state lives in `state`, and
//! single-tab dragging in `drag`.

pub mod drag;

use omgui_ui_core::shell::tiles::*;
use omgui_ui_session::sessions::StateAccess as _;
use omgui_ui_profiles::profiles::StateAccess as _;
use omgui_settings::app::{Instances, TileDef, parse_tile_tab, tile_tab};
use std::borrow::Cow;

use iced::advanced::layout::{self, Layout as WidgetLayout};
use iced::advanced::renderer::{self, Renderer as _};
use iced::advanced::widget::{Tree, Widget};
use iced::widget::operation::{self, AbsoluteOffset};
use iced::widget::pane_grid::{self, Pane};
use iced::widget::{column, container, mouse_area, row, scrollable, space};
use iced::{Alignment, Element, Fill, Length, Rectangle, Renderer, Size, Task, Theme, mouse};
use omgui_settings::app::Layout;

use omgui_ui_core::app::{App, Message};
use omgui_ui_kit::icons::{Icon, tinted};
use omgui_ui_kit::style::{self, ButtonKind, Surface, Tone};
use omgui_ui_kit::theme::{LayoutRole, SpaceRole as Sp, TextRole as T, sp, width};
use omgui_ui_kit::widgets::{Tab, icon_button, label, menu_row, tab_scroll, tab_strip, text_button, width_responsive};
use crate::shell::{button_bars, sidebar, windows};
use omgui_ui_chat::chat;
use omgui_ui_panels::panels;
use omgui_ui_sandbox::sandbox;
use omgui_ui_profiles::screens;
use omgui_ui_settings::settings;
use omgui_ui_surfaces::surfaces;
use omgui_ui_terminal::terminal;
use omgui_ui_tools::tools;
use omgui_ui_usage::usage;

const WHEEL_LINE: f32 = 40.0;

type KindView = for<'a> fn(&'a App) -> Element<'a, Message>;

fn composer_view(app: &App) -> Element<'_, Message> { chat::view_composer(app, app.sessions().active.as_ref()) }

/// The tile catalog: `(id, title, icon, view)`. Unknown ids are kept and
/// drawn as a placeholder with a remove button for forward compatibility.
const KINDS: &[(&str, &str, Option<Icon>, KindView)] = &[
    ("sidebar", "Sidebar", Some(Icon::PanelRight), sidebar::view),
    ("chat", "Chat", Some(Icon::Sparkles), super::chat_tile),
    ("composer", "Composer", Some(Icon::Brain), composer_view),
    ("diff", "Diff", Some(Icon::GitCompare), |app| panels::diff::view_tab(app, "diff").unwrap()),
    ("files", "Files", Some(Icon::Folder), |app| panels::files::view_tab(app, "files").unwrap()),
    (settings::projects::notes::TAB, "Notes", Some(Icon::FileText), settings::projects::notes::view_tab),
    ("terminal", "Terminal", Some(Icon::Terminal), |app| terminal::view_tab(app, "terminal").unwrap()),
    ("harnesses", "Harnesses", None, |app| omgui_ui_session::harness::view_tab(app, "harnesses").unwrap()),
    ("agents", "Agents", Some(Icon::Bot), |app| panels::agents::view_tab(app, "agents").unwrap()),
    ("jobs", "Background Jobs", Some(Icon::Terminal), |app| panels::agents::view_tab(app, "jobs").unwrap()),
    ("session", "Session tree", Some(Icon::GitFork), |app| panels::tree::view_tab(app, "session").unwrap()),
    ("jam", "Jam", None, omgui_ui_jam::view),
    ("jam.board", "Jam Board", None, omgui_ui_jam::view_board),
    ("jam.graph", "Jam Graph", None, omgui_ui_jam::view_graph),
    ("btw", "Side questions", Some(Icon::CircleDot), panels::btw::view),
    ("tools", "Tools", Some(Icon::Wrench), |app| tools::view_tab(app, "tools").unwrap()),
    ("remote-shell", "Remote shell", Some(Icon::Terminal), |app| terminal::view_tab(app, "remote-shell").unwrap()),
    ("surfaces", "Surfaces", Some(Icon::Globe), |app| surfaces::view_tab(app, "surfaces").unwrap()),
    ("peers", "Peers", None, |app| settings::peers::view_tab(app, "peers").unwrap()),
    ("sandbox", "Sandbox", None, |app| sandbox::view_tab(app, "sandbox").unwrap()),
    ("profiles", "Profiles", Some(Icon::Settings), screens::profiles::view),
    ("buttons", "Buttons", Some(Icon::Play), screens::buttons::view),
    ("screen.sessions", "Sessions", Some(Icon::GitFork), omgui_ui_session::sessions::transfer::view_screen),
    ("screen.decisions", "Decisions", Some(Icon::Shield), omgui_ui_decisions::decisions::view_screen),
    ("screen.models", "Models", Some(Icon::Cpu), settings::models::view_screen),
    ("screen.agents", "Agents", Some(Icon::Bot), settings::agents::view_screen),
    ("screen.workflows", "Workflows", Some(Icon::SlidersHorizontal), settings::workflows::view_screen),
    ("screen.projects", "Projects", Some(Icon::Folder), settings::projects::view_screen),
    ("screen.peers", "Peers", Some(Icon::Globe), settings::peers::view_screen),
    ("screen.updates", "Updates", Some(Icon::Gauge), settings::updates::view_screen),
    ("usage", "Usage", Some(Icon::Gauge), usage::view),
    ("appearance", "Appearance", Some(Icon::SlidersHorizontal), screens::appearance::view),
];

fn msg(m: Msg) -> Message { Message::Shell(omgui_ui_core::shell::Msg::Tiles(m)) }
fn windows_msg(m: omgui_ui_core::shell::windows::Msg) -> Message { Message::Shell(omgui_ui_core::shell::Msg::Window(m)) }

pub(crate) fn update(app: &mut App, msg: Msg) -> Task<Message> {
    if app.shell.layout_locked && edits_layout(&msg) {
        return Task::none();
    }
    // Closing the inline placeholder of a detached tab keeps its window, so only a sole inline tab is guarded.
    if let Msg::Close(pane, index) = msg
        && app.shell.tiles.can_close(pane)
        && let Some(id) = app.shell.tiles.grid.get(pane).and_then(|stack| stack.tabs.get(index)).cloned()
        && !app.shell.windows.is_detached(&id)
        && omgui_ui_surfaces::editor::close_blocked(app, &id)
    {
        return Task::none();
    }
    match msg {
        Msg::Drag(msg) => return drag::update(app, msg),
        other => {
            let tiles = &mut app.shell.tiles;
            match other {
                Msg::Focus(pane) => {
                    if tiles.menu.is_some_and(|(target, _)| target != pane) { tiles.menu = None; }
                    tiles.focus_pane(pane);
                }
                Msg::Select(pane, index) => tiles.select(pane, index),
                Msg::Close(pane, index) => { tiles.close(pane, index); }
                Msg::Menu(pane, side) => tiles.menu = if tiles.menu == Some((pane, side)) { None } else { Some((pane, side)) },
                Msg::DismissMenu(pane) => {
                    if tiles.menu.is_some_and(|(target, _)| target == pane) { tiles.menu = None; }
                }
                Msg::AddKind(pane, id) => {
                    let Some((_, side)) = tiles.menu.take().filter(|(target, _)| *target == pane) else { return Task::none() };
                    if title(app, &id).is_none() || !available(app, &id) { return Task::none() }
                    app.shell.tiles.add(pane, &id, side);
                    if matches!(app.shell.screen, Some(s) if Some(s) == id.strip_prefix("screen.")) {
                        app.shell.screen = None;
                    }
                }
                Msg::Maximize(pane) => tiles.toggle_maximize(pane),
                Msg::Reset => {
                    let windows = std::mem::take(&mut tiles.windows);
                    let revision = tiles.revision.wrapping_add(1);
                    *tiles = Tiles::from_layout(&Layout::default());
                    tiles.revision = revision;
                    for win in &windows {
                        if !tiles.contains(&win.tab) {
                            tiles.open(&win.tab, false);
                        }
                    }
                    tiles.windows = windows;
                }
                Msg::ToggleDock => tiles.toggle_dock(),
                Msg::Resize(split, ratio) => {
                    tiles.grid.resize(split, ratio.clamp(MIN_RATIO, MAX_RATIO));
                    tiles.touch();
                }
                Msg::StripWheel(pane, delta) => {
                    let x = match delta {
                        mouse::ScrollDelta::Lines { y, .. } => -y * WHEEL_LINE,
                        mouse::ScrollDelta::Pixels { y, .. } => -y,
                    };
                    return if x == 0.0 { Task::none() } else { operation::scroll_by(strip_id(pane), AbsoluteOffset { x, y: 0.0 }) };
                }
                Msg::Drag(_) => unreachable!(),
                Msg::ToggleLock => {
                    let locked = !app.shell.layout_locked;
                    if app.edit_config("tile layout lock", |config| config.layout_locked = locked).is_some() {
                        app.shell.set_layout_locked(locked);
                    }
                }
            }
        }
    }
    Task::none()
}

fn strip_id(pane: Pane) -> String { format!("omgui-tiles-strip-{pane:?}") }

pub(crate) fn kinds(app: &App) -> impl Iterator<Item = (Cow<'_, str>, &str, Option<Icon>)> + '_ {
    KINDS.iter().map(|&(id, title, icon, _)| (Cow::Borrowed(id), title, icon)).chain(
        button_bars::tile_bars(app).map(|bar| (Cow::Owned(format!("{}{}", button_bars::TILE_PREFIX, bar.id)), bar.id.as_str(), Some(Icon::Play))),
    ).chain(app.profiles().profile.tiles.iter().map(|def| (Cow::Owned(profile_tile_tab(app, def)), def.title.as_str(), def.icon.as_deref().and_then(Icon::parse))))
}

/// The tab a profile tile opens in: its only one, or the first free numbered instance.
fn profile_tile_tab(app: &App, def: &TileDef) -> String {
    match def.instances {
        Instances::Single => tile_tab(&def.id),
        Instances::Multi => (1u32..).map(|n| format!("{}#{n}", tile_tab(&def.id)))
            .find(|tab| !app.shell.tiles.holds(tab) && !app.shell.windows.is_detached(tab)).expect("a free instance number"),
    }
}

fn profile_tile<'a>(app: &'a App, id: &str) -> Option<&'a TileDef> {
    let (id, n) = parse_tile_tab(id)?;
    app.profiles().profile.tiles.iter().find(|def| def.id == id && n.is_some() == (def.instances == Instances::Multi))
}

/// The title of a kind, if it is catalogued.
pub(crate) fn title<'a>(app: &'a App, id: &str) -> Option<&'a str> {
    kind_label(app, id).map(|(title, _)| title)
}

fn kind_label<'a>(app: &'a App, id: &str) -> Option<(&'a str, Option<Icon>)> {
    KINDS.iter().find(|(kind, ..)| *kind == id).map(|&(_, title, icon, _)| (title, icon))
        .or_else(|| button_bars::tile_bar(app, id).map(|bar| (bar.id.as_str(), Some(Icon::Play))))
        .or_else(|| profile_tile(app, id).map(|def| (def.title.as_str(), def.icon.as_deref().and_then(Icon::parse))))
        .or_else(|| omgui_ui_surfaces::editor::tab_label(app, id))
}

/// Renders a tile by catalog id; unknown ids draw a removable placeholder.
pub(crate) fn view_kind<'a>(app: &'a App, id: &str) -> Element<'a, Message> {
    if let Some(bar) = button_bars::tile_bar(app, id) { return button_bars::tile(app, bar) }
    if let Some(editor) = omgui_ui_surfaces::editor::view(app, id) { return editor }
    if profile_tile(app, id).is_some() && let Some(tile) = omgui_ui_profiles::tiles::view(app, id) { return tile }
    KINDS.iter().find(|(kind, ..)| *kind == id).map_or_else(
        || unknown_kind(id, app.shell.tiles.find(id).filter(|(pane, _)| app.shell.tiles.can_close(*pane)).map(|(pane, index)| msg(Msg::Close(pane, index))), app.shell.layout_locked),
        |(_, _, _, view)| view(app),
    )
}

pub(crate) fn unknown_kind<'a>(id: &str, on_remove: Option<Message>, locked: bool) -> Element<'a, Message> {
    let remove = (!locked).then(|| text_button("Remove", ButtonKind::Secondary, on_remove));
    container(column![label(format!("Unknown tile `{id}`"), T::Body, Tone::Muted), remove].spacing(sp(Sp::S)).align_x(Alignment::Center)).center(Fill).into()
}

pub(crate) fn view<'a>(app: &'a App) -> Element<'a, Message> {
    let tiles = &app.shell.tiles;
    let locked = app.shell.layout_locked;
    let grid = pane_grid::PaneGrid::new(&tiles.grid, |pane: Pane, stack: &Stack, _maximized: bool| {
        let content = pane_grid::Content::new(stack_body(app, pane, stack)).style(style::container(Surface::Ground));
        if locked && stack.tabs.len() == 1 {
            content
        } else {
            content.title_bar(title_bar(app, pane, stack))
        }
    })
    .on_click(|pane| msg(Msg::Focus(pane)))
    .spacing(sp(Sp::Xs));
    let grid = if locked {
        grid
    } else {
        grid.on_drag(|event| msg(Msg::Drag(omgui_ui_core::shell::tiles::drag::Msg::Grid(event))))
            .on_resize(sp(Sp::S), |event| msg(Msg::Resize(event.split, event.ratio)))
    };
    if locked { grid.into() } else { drag::root(app, grid) }
}

fn stack_body<'a>(app: &'a App, pane: Pane, stack: &'a Stack) -> Element<'a, Message> {
    let body = match stack.tabs.get(stack.active) {
        Some(id) if app.shell.windows.is_detached(id) => {
            let show = text_button("Show window", ButtonKind::Secondary, Some(windows_msg(omgui_ui_core::shell::windows::Msg::Show(id.clone()))));
            let actions = if app.shell.layout_locked {
                row![show].spacing(sp(Sp::S))
            } else {
                row![show, text_button("Reattach here", ButtonKind::Primary, Some(windows_msg(omgui_ui_core::shell::windows::Msg::ReattachTab(id.clone()))))].spacing(sp(Sp::S))
            };
            let note = column![tinted(Icon::ExternalLink, T::Title, Tone::Muted), label(format!("{} is in its own window", title(app, id).unwrap_or(id)), T::Body, Tone::Normal), actions];
            container(note.spacing(sp(Sp::M)).align_x(Alignment::Center)).center(Fill).into()
        }
        Some(id) => view_kind(app, id),
        None => space().into(),
    };
    let body: Element<'a, Message> = container(body).width(Fill).height(Fill).clip(true).into();
    let body = crate::kit::ground::tile(app, pane, body);
    if app.shell.layout_locked { body } else { drag::body(app, pane, body) }
}

fn title_bar<'a>(app: &'a App, pane: Pane, stack: &'a Stack) -> pane_grid::TitleBar<'a, Message> {
    if app.shell.layout_locked {
        return locked_title_bar(app, pane, stack);
    }
    let tiles = &app.shell.tiles;
    let maximized = tiles.grid.maximized() == Some(pane);
    let can_close = tiles.can_close(pane);
    let grip_width = sp(Sp::Xl);
    let controls = width_responsive(move |available| {
        let tabs = stack.tabs.iter().enumerate().map(|(index, id)| {
            let (label, icon) = kind_label(app, id).unwrap_or((id, None));
            Tab {
                label,
                icon,
                active: index == stack.active,
                on: msg(Msg::Select(pane, index)),
                id: None,
                trailing: Some(icon_button(Icon::X, "Close tile", can_close.then(|| msg(Msg::Close(pane, index))))),
            }
        });
        let strip = drag::tab_strip(app, pane, tabs);
        let strip = mouse_area(tab_scroll(strip).id(strip_id(pane)))
            .on_scroll(move |delta| msg(Msg::StripWheel(pane, delta)));
        let plus = icon_button(Icon::Plus, "Add tile", Some(msg(Msg::Menu(pane, None))));
        let menu = app.shell.tiles.menu.filter(|(target, _)| *target == pane).map(|_| menu_view(app, pane));
        let plus = omgui_ui_kit::widgets::popover(plus, menu).own_width().on_dismiss(msg(Msg::DismissMenu(pane)));
        let full = icon_button(if maximized { Icon::Minimize } else { Icon::Maximize }, if maximized { "Restore pane" } else { "Maximize pane" }, Some(msg(Msg::Maximize(pane))));
        let detach = stack.tabs.get(stack.active).filter(|id| !app.shell.windows.is_detached(id))
            .map(|id| icon_button(Icon::ExternalLink, "Open in a window", Some(windows_msg(omgui_ui_core::shell::windows::Msg::Detach(id.clone())))));
        container(row![strip, plus, detach, full].spacing(sp(Sp::Xs)).align_y(Alignment::Center))
            .width((available - grip_width).max(0.0)).center_y(width(LayoutRole::BarHeight)).into()
    });
    pane_grid::TitleBar::new(Element::new(Grip(grip_width)))
        .controls(controls)
        .always_show_controls()
        .style(style::container(Surface::Side))
}

/// The compact, horizontally scrollable tab switcher shown instead of the full
/// pane chrome while the layout is locked: selection only, no grip, add, close,
/// detach, or maximize controls.
fn locked_title_bar<'a>(app: &'a App, pane: Pane, stack: &'a Stack) -> pane_grid::TitleBar<'a, Message> {
    let tabs = stack.tabs.iter().enumerate().map(|(index, id)| {
        let (label, icon) = kind_label(app, id).unwrap_or((id, None));
        Tab {
            label,
            icon,
            active: index == stack.active,
            on: msg(Msg::Select(pane, index)),
            id: None,
            trailing: None,
        }
    });
    let strip = mouse_area(tab_scroll(tab_strip(tabs)).id(strip_id(pane)))
        .on_scroll(move |delta| msg(Msg::StripWheel(pane, delta)));
    let controls: Element<'a, Message> = container(strip).width(Fill).padding([sp(Sp::Xs), sp(Sp::S)]).into();
    pane_grid::TitleBar::new(space())
        .controls(controls)
        .always_show_controls()
        .style(style::container(Surface::Side))
}
// Paint the grip in the gap left by the right-aligned controls.
struct Grip(f32);

impl Widget<Message, Theme, Renderer> for Grip {
    fn size(&self) -> Size<Length> { Size::new(0.0.into(), width(LayoutRole::BarHeight).into()) }

    fn layout(&mut self, _: &mut Tree, _: &Renderer, limits: &layout::Limits) -> layout::Node {
        layout::Node::new(Size::new(0.0, width(LayoutRole::BarHeight).min(limits.max().height)))
    }

    fn draw(&self, _: &Tree, renderer: &mut Renderer, theme: &Theme, _: &renderer::Style, layout: WidgetLayout<'_>, _: mouse::Cursor, _: &Rectangle) {
        let bounds = layout.bounds();
        let dot = sp(Sp::Xs) / 2.0;
        let color = Tone::Muted.color(theme);
        for y in [-1.0, 0.0, 1.0] {
            for x in [-0.5, 0.5] {
                renderer.fill_quad(renderer::Quad {
                    bounds: Rectangle { x: bounds.x + self.0 / 2.0 + (2.0 * x - 0.5) * dot, y: bounds.center_y() + (2.0 * y - 0.5) * dot, width: dot, height: dot },
                    border: iced::border::rounded(dot),
                    ..renderer::Quad::default()
                }, color);
            }
        }
    }
}

fn available(app: &App, id: &str) -> bool {
    !app.shell.tiles.contains(id) && !app.shell.windows.is_detached(id)
}

fn menu_view<'a>(app: &'a App, pane: Pane) -> Element<'a, Message> {
    let tiles = &app.shell.tiles;
    let side = tiles.menu.as_ref().and_then(|(p, side)| (*p == pane).then_some(*side)).flatten();
    let heading = label(match side {
        Some(pane_grid::Direction::Left) => "Split left",
        Some(pane_grid::Direction::Right) => "Split right",
        Some(pane_grid::Direction::Up) => "Split up",
        Some(pane_grid::Direction::Down) => "Split down",
        None => "Add tile",
    }, T::Caption, Tone::Muted);
    let mut rows = kinds(app).filter(|(id, ..)| available(app, id)).map(|(id, title, icon)| {
        menu_row(icon, title, false, msg(Msg::AddKind(pane, id.into_owned())))
    }).peekable();
    let mut list = column![heading].spacing(sp(Sp::Xs));
    if rows.peek().is_none() {
        list = list.push(label("No more tiles", T::Caption, Tone::Faint));
    } else {
        for row in rows { list = list.push(row); }
    }
    container(scrollable(list).height(Length::Shrink).width(Fill)).style(style::container(Surface::Popup))
        .width(width(LayoutRole::NavWidth)).max_height(width(LayoutRole::BarHeight) * 7.0).padding(sp(Sp::S)).into()
}

pub(super) fn cancel_drag(app: &mut App) -> bool {
    omgui_ui_core::shell::tiles::drag::cancel(&mut app.shell.tiles.drag)
}

/// Focuses an existing tab: selects it in the grid, or focuses its detached
/// window when it lives there. Tabs in neither place are ignored.
pub fn focus_tab(app: &mut App, id: &str) -> Task<Message> {
    if let Some((pane, index)) = app.shell.tiles.find(id) {
        app.shell.tiles.select(pane, index);
        Task::none()
    } else if app.shell.windows.is_detached(id) {
        windows::update(app, omgui_ui_core::shell::windows::Msg::Show(id.to_owned()))
    } else {
        Task::none()
    }
}

/// Closes an existing tab the same way its Remove action does: it is removed
/// from the grid (unless it is the last remaining tile) and a detached
/// window hosting it is dismissed. Tabs in neither place are ignored.
pub fn close_tab(app: &mut App, id: &str) -> Task<Message> {
    windows::update(app, omgui_ui_core::shell::windows::Msg::Remove(id.to_owned()))
}
#[cfg(test)]
mod tests {
    use super::*;
    use crate::app::tests::TestApp;
    use omgui_settings::app::{Axis as LayoutAxis, Layout, Tile};

    fn stack(tabs: &[&str], active: usize) -> Tile {
        Tile::Stack { tabs: tabs.iter().map(|&tab| tab.into()).collect(), active }
    }

    fn split(axis: LayoutAxis, ratio: f32, a: Tile, b: Tile) -> Tile {
        Tile::Split { split: axis, ratio, a: Box::new(a), b: Box::new(b) }
    }

    fn fixture(main: Tile) -> TestApp {
        let mut test = crate::app::tests::TestApp::test("lock");
        test.app.shell.tiles = Tiles::from_layout(&Layout { main, hidden: vec![], windows: vec![] });
        test
    }

    fn tile_message(msg: Msg) -> Message {
        Message::Shell(omgui_ui_core::shell::Msg::Tiles(msg))
    }

    #[test]
    fn lock_blocks_layout_editing_messages_and_stale_gestures() {
        let mut test = fixture(split(LayoutAxis::Row, 0.7, stack(&["chat"], 0), stack(&["files", "diff"], 0)));

        let (files, _) = test.app.shell.tiles.find("files").unwrap();
        let (chat, _) = test.app.shell.tiles.find("chat").unwrap();
        let (_, split) = test.app.shell.tiles.grid.split(pane_grid::Axis::Vertical, chat, Stack { tabs: vec!["agents".into()], active: 0 }).expect("a split");
        let before = test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab);
        test.app.shell.layout_locked = true;
        test.send(tile_message(Msg::Close(files, 1)));
        test.send(tile_message(Msg::Menu(files, Some(pane_grid::Direction::Right))));
        test.send(tile_message(Msg::AddKind(files, "terminal".into())));
        test.send(tile_message(Msg::Maximize(files)));
        test.send(tile_message(Msg::Reset));
        test.send(tile_message(Msg::ToggleDock));
        test.send(tile_message(Msg::Resize(split, 0.3)));
        test.send(tile_message(Msg::Drag(omgui_ui_core::shell::tiles::drag::Msg::Grid(pane_grid::DragEvent::Dropped {
            pane: files,
            target: pane_grid::Target::Edge(iced::widget::pane_grid::Edge::Top),
        }))));
        assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab), before, "locked layout ignores every edit message");
        assert!(test.app.shell.tiles.menu.is_none(), "locked layout doesn't open the edit menu");
        assert!(test.app.shell.tiles.grid.maximized().is_none(), "locked layout doesn't maximize a pane");
    }

    #[test]
    fn locked_selection_and_focus_still_work() {
        let mut test = fixture(stack(&["chat", "files"], 0));
        test.app.shell.layout_locked = true;
        let (pane, _) = test.app.shell.tiles.find("files").unwrap();
        test.send(tile_message(Msg::Select(pane, 1)));
        assert!(test.app.shell.tiles.rendered("files"), "selecting a tab still works while locked");
        test.send(tile_message(Msg::Focus(pane)));
        assert_eq!(test.app.shell.tiles.focus, Some(pane));
    }

    #[test]
    fn locking_hides_single_tile_headers_but_keeps_multi_tab_navigation() {
        let mut test = fixture(split(LayoutAxis::Row, 0.7, stack(&["chat"], 0), stack(&["files", "diff"], 0)));
        fn render(app: &App) -> iced_test::Simulator<'_, Message> {
            iced_test::Simulator::with_size(iced::Settings::default(), Size::new(1280.0, 800.0), view(app))
        }
        {
            let mut ui = render(&test.app);
            assert!(ui.find("Chat").is_ok(), "unlocked single-tile header");
        }
        test.app.shell.set_layout_locked(true);
        let messages = {
            let mut ui = render(&test.app);
            assert!(ui.find("Chat").is_err(), "locked single-tile header is gone");
            ui.click("Diff").expect("the multi-tab switcher still accepts clicks");
            ui.into_messages().collect::<Vec<_>>()
        };
        for message in messages { test.send(message); }
        assert!(test.app.shell.tiles.rendered("diff"));
    }
}
