pub mod button_bars;
pub mod picker;
pub mod sidebar;
pub mod tiles;
pub mod windows;
pub mod quit;
#[cfg(windows)]
pub mod tray;
pub mod workspace;

use omgui_ui_core::shell::*;
use omgui_ui_session::sessions::StateAccess as _;
use omgui_ui_profiles::screens::appearance::StateAccess as _;
use iced::keyboard::{self, key::Named};
use iced::widget::operation::{self, AbsoluteOffset};
use iced::widget::{button, column, container, mouse_area, row, rule, scrollable, space, stack, text, tooltip};
use iced::{Alignment, Element, Fill, Length, Subscription, Task, mouse};
use omgui_settings::app::Place;
use omgui_util::time::{ago, now_ms};

use omgui_ui_core::app::{App, Message};
use omgui_ui_kit::icons::{Icon, tinted};
use omgui_ui_kit::style::{self, ButtonKind, Surface, Tone};
use omgui_ui_kit::text::{EllipsisMode, ellipsize_text, measure_text_width};
use omgui_ui_kit::theme::{LayoutRole, SpaceRole as Sp, TextRole as T, pad_x, sp, text_size as ts, tokens, width};
use omgui_ui_kit::widgets::{icon_button, label, tab_scroll, width_responsive};
use omgui_ui_chat::chat;
use omgui_ui_decisions::decisions;
use omgui_ui_panels::panels;
use omgui_ui_profiles::profiles;
use omgui_ui_session::sessions;
use omgui_ui_profiles::screens;
use omgui_ui_settings::settings;
use omgui_ui_core::shell::windows::Overlay;

const WHEEL_LINE: f32 = 40.0;
const TICK: std::time::Duration = std::time::Duration::from_secs(1);
const PROFILE_CHECK: std::time::Duration = std::time::Duration::from_millis(500);
const RECENTS: usize = 4;

pub fn boot(app: &mut App) {
    let cwd = app.shell.workspace.cwd.clone();
    workspace::remember(app, &cwd);
}

pub fn open_tab(app: &mut App, id: &str) -> Task<Message> {
    if app.shell.windows.is_detached(id) {
        return windows::update(app, omgui_ui_core::shell::windows::Msg::Show(id.to_owned()));
    }
    if tiles::title(app, id).is_none() && !app.shell.tiles.contains(id) {
        app.notify(format!("There is no {id} tab"));
        return Task::none();
    }
    if app.shell.layout_locked && !app.shell.tiles.contains(id) {
        app.notify(format!("Unlock the tile layout to add the {id} tab"));
        return Task::none();
    }
    app.shell.tiles.open(id, true);
    Task::none()
}

pub fn reveal_tab(app: &mut App, id: &str) -> Task<Message> {
    if app.shell.windows.is_detached(id) {
        return Task::none();
    }
    if tiles::title(app, id).is_none() && !app.shell.tiles.contains(id) {
        app.notify(format!("There is no {id} tab"));
        return Task::none();
    }
    if app.shell.layout_locked && !app.shell.tiles.contains(id) {
        return Task::none();
    }
    if app.shell.tiles.dock().is_some() {
        app.shell.tiles.open(id, false);
        return Task::none();
    }
    open_tab(app, id)
}

pub fn show_screen(app: &mut App, screen: &'static str) -> Task<Message> {
    let id = format!("screen.{screen}");
    if app.shell.windows.is_detached(&id) {
        app.shell.screen = None;
        return windows::update(app, omgui_ui_core::shell::windows::Msg::Show(id));
    }
    if let Some((pane, index)) = app.shell.tiles.find(&id) {
        app.shell.tiles.select(pane, index);
        app.shell.screen = None;
        return Task::none();
    }
    app.shell.screen = Some(screen);
    open_tab(app, "chat")
}

pub fn close_screen(app: &mut App, screen: &str) -> Task<Message> {
    let id = format!("screen.{screen}");
    if app.shell.screen == Some(screen) {
        app.shell.screen = None;
    }
    // Locked layouts can't change: only the non-layout screen overlay may close.
    if app.shell.layout_locked {
        return Task::none();
    }
    if let Some((pane, index)) = app.shell.tiles.find(&id) {
        app.shell.tiles.close(pane, index);
    }
    if app.shell.windows.is_detached(&id) {
        return windows::update(app, omgui_ui_core::shell::windows::Msg::Dismiss(id));
    }
    Task::none()
}

pub fn chat_hidden(app: &App) -> bool {
    let shell = &app.shell;
    shell.screen.is_some()
        || omgui_ui_session::sessions::subagents::showing_child(app)
        || (!shell.windows.is_detached("chat") && !shell.tiles.rendered("chat"))
}

fn refresh_theme(app: &mut App) {
    let errors = app.shell.refresh_theme();
    if !errors.is_empty() { app.notify(theme_notices(errors)); }
}

pub fn check_profile(app: &mut App, rescan: bool) -> Task<Message> {
    let fonts = if rescan || omgui_ui_kit::theme::themes_stamp(&themes_dir(app)) != app.shell.themes_stamp {
        app.appearance_mut().clear_drafts();
        rescan_themes(app)
    } else {
        Task::none()
    };
    Task::batch([fonts, profiles::check(app), crate::kit::ground::sync(app), windows::sync_effects(app), omgui_ui_surfaces::editor::check(app), omgui_ui_surfaces::surfaces::check(app)])
}


pub fn update(app: &mut App, msg: Msg) -> Task<Message> {
    let shell = &mut app.shell;
    match msg {
        Msg::Sidebar(msg) => return sidebar::update(app, msg),
        Msg::Palette(msg) => return palette_update(app, msg),
        Msg::Window(msg) => return windows::update(app, msg),
        Msg::CancelScript => {
            if confirming_script(app) { omgui_ui_profiles::script::close_overlay(app); }
        }
        Msg::Tiles(msg) => return tiles::update(app, msg),
        Msg::TabsWheel(id, delta) => {
            let x = match delta {
                mouse::ScrollDelta::Lines { y, .. } => -y * WHEEL_LINE,
                mouse::ScrollDelta::Pixels { y, .. } => -y,
            };
            return if x == 0.0 { Task::none() } else { operation::scroll_by(id, AbsoluteOffset { x, y: 0.0 }) };
        }
        Msg::SetTheme(theme) => omgui_ui_profiles::profiles::edit_appearance(app, |appearance| appearance.theme = theme),
        Msg::SystemTheme(mode) => {
            shell.system = mode;
            if shell.appearance.theme.as_str() == "system" { refresh_theme(app); }
        }
        Msg::Ask(yes) => return shell.ask.take().filter(|_| yes).map_or_else(Task::none, |ask| Task::done(ask.yes)),
        Msg::CheckProfile => return check_profile(app, false),
        Msg::DismissNotice => shell.notice = None,
        Msg::Modifiers(modifiers) => shell.modifiers = modifiers,
        Msg::DismissFontNotice => shell.font_notice_dismissed = shell.font_notice.take(),
        Msg::ProfileFontsLoaded(warning) => {
            return profiles::fonts_loaded(app, warning);
        }
        Msg::CloseProjectTab(project) => workspace::close_tab(app, &project),
        Msg::FolderChosen(Some(path)) => return workspace::switch_folder(app, path),
        Msg::FolderChosen(None) => {}
        Msg::OpenRecent(id) => return sessions::open(app, omgui_bus::SessionId::from(id)),
        Msg::TogglePicker(id) => shell.picker = (shell.picker != Some(id)).then_some(id),
        Msg::Picked(message) => {
            shell.picker = None;
            return crate::app::update(app, *message);
        }
        Msg::PickerClosed => shell.picker = None,
        Msg::Folder(path) => return workspace::switch_folder(app, path),
        Msg::Browse => return workspace::browse(app),
    }
    Task::none()
}

fn palette_update(app: &mut App, msg: palette::Message) -> Task<Message> {
    if confirming_script(app) { return Task::none() }
    let opening = matches!(msg, palette::Message::Open | palette::Message::OpenShortcuts) || matches!(msg, palette::Message::Toggle) && !app.shell.palette.is_open();
    if opening {
        let commands = omgui_ui_core::commands::palette(app);
        if app.shell.palette.commands() != commands.as_slice() {
            app.shell.palette.set_commands(commands);
        }
    }
    let (task, event) = app.shell.palette.update(msg);
    let run = match event {
        Some(palette::Event::Run(id)) => omgui_ui_core::commands::run(app, id.as_str()),
        _ => Task::none(),
    };
    Task::batch([task.map(|m| Message::Shell(Msg::Palette(m))), run])
}

fn is_escape(event: &keyboard::Event) -> bool {
    matches!(event, keyboard::Event::KeyPressed { key: keyboard::Key::Named(Named::Escape), modifiers, .. }
        if !modifiers.control() && !modifiers.alt() && !modifiers.logo())
}

pub fn key(app: &mut App, event: keyboard::Event) -> Task<Message> {
    if confirming_script(app) {
        if is_escape(&event) { omgui_ui_profiles::script::close_overlay(app); }
        return Task::none();
    }
    if is_escape(&event) {
        return escape(app, &event);
    }
    if let Some(task) = omgui_ui_jam::key(app, &event) { return task; }
    match app.shell.keymap.resolve(&event).cloned() {
        Some(id) if !app.shell.palette.is_open() || id.as_str() == "palette.toggle" => omgui_ui_core::commands::run(app, id.as_str()),
        _ => Task::none(),
    }
}

fn escape(app: &mut App, event: &keyboard::Event) -> Task<Message> {
    if tiles::cancel_drag(app) {
        return Task::none();
    }
    if app.shell.palette.is_open() {
        return palette_update(app, palette::Message::Close);
    }
    if app.shell.picker.take().is_some() {
        return Task::none();
    }
    if app.shell.tiles.menu.take().is_some() {
        return Task::none();
    }
    let windows = &mut app.shell.windows;
    if windows.docs.full && matches!(windows.overlay, Some(Overlay::Configs(_))) {
        windows.docs.full = false;
        return Task::none();
    }
    if windows.overlay.take().is_some() {
        return Task::none();
    }
    if let Some(task) = omgui_ui_jam::key(app, event) { return task; }
    if !app.shell.layout_locked && app.shell.tiles.restore() {
        return Task::none();
    }
    if decisions::focused(app) {
        return decisions::dismiss(app);
    }
    if app.shell.screen.take().is_some() {
        return Task::none();
    }
    chat::interrupt(app)
}

pub fn subscription(app: &App) -> Subscription<Message> {
    let busy = app.sessions().active().is_some_and(sessions::Session::busy);
    Subscription::batch([
        iced::system::theme_changes().map(|mode| Message::Shell(Msg::SystemTheme(mode))),
        iced::event::listen_with(|event, _, window| match event {
            iced::Event::Window(event @ (iced::window::Event::FileDropped(_) | iced::window::Event::Focused | iced::window::Event::Unfocused | iced::window::Event::Resized(_) | iced::window::Event::Opened { .. } | iced::window::Event::Rescaled(_))) => Some(Message::Window(window, event)),
            iced::Event::Keyboard(keyboard::Event::ModifiersChanged(modifiers)) => Some(Message::Shell(Msg::Modifiers(modifiers))),
            _ => None,
        }),
        if confirming_script(app) {
            iced::event::listen_with(|event, _, _| match event {
                iced::Event::Keyboard(event) if is_escape(&event) => Some(Message::Shell(Msg::CancelScript)),
                _ => None,
            })
        } else {
            iced::event::listen_with(|event, status, _| match (event, status) {
                (iced::Event::Keyboard(event @ keyboard::Event::KeyPressed { .. }), iced::event::Status::Ignored) => Some(Message::Key(event)),
                _ => None,
            })
        },
        #[cfg(windows)]
        tray::subscription(),
        iced::window::close_requests().map(|id| Message::Window(id, iced::window::Event::CloseRequested)),
        iced::window::close_events().map(|id| Message::Window(id, iced::window::Event::Closed)),
        if busy { iced::time::every(TICK).map(|_| Message::Tick) } else { Subscription::none() },
        iced::time::every(PROFILE_CHECK).map(|_| Message::Shell(Msg::CheckProfile)),
        app.shell.palette.subscription().map(|m| Message::Shell(Msg::Palette(m))),
    ])
}

pub fn view(app: &App) -> Element<'_, Message> {
    let font_notice = app.shell.font_notice.as_deref().map(|notice| {
        let body = row![
            label(notice, T::Caption, Tone::Muted).width(Fill),
            icon_button(Icon::X, "Dismiss notice", Some(shell(Msg::DismissFontNotice))),
        ].align_y(Alignment::Center);
        container(body).padding([sp(Sp::Xs), sp(Sp::Xl)])
    });
    // Optional rows share one fixed slot so the tiles keep their tree position (and widget state) when a notice appears.
    let frame = column![column![screens::profiles::import_notice(app), font_notice], tiles::view(app)].height(Fill);
    // Overlays and the palette are extra layers of one stack, so the frame keeps its widget state (scroll offsets) while they open and close.
    let mut layers = stack![frame].width(Fill).height(Fill);
    if let Some(overlay) = app.shell.windows.overlay {
        let scrim = mouse_area(container(space()).style(style::container(Surface::Scrim)).width(Fill).height(Fill)).on_press(Message::Shell(Msg::Window(omgui_ui_core::shell::windows::Msg::CloseOverlay)));
        layers = layers.push(scrim).push(windows::overlay_view(app, overlay));
    }
    if app.shell.palette.is_open() { layers = layers.push(app.shell.palette.view().map(|m| Message::Shell(Msg::Palette(m)))) }
    crate::kit::ground::layer(app, layers)
}

pub fn chat_tile(app: &App) -> Element<'_, Message> {
    let s = &app.shell;
    let strip = s.workspace.project_tabs.then(|| column![workspace::strip(app), rule::horizontal(1).style(style::rule)]);
    let split = s.tiles.find("composer").is_some() || s.windows.is_detached("composer");
    let ground = match (s.screen, app.sessions().active.as_ref()) {
        (Some(screen), _) => view_screen(app, screen),
        (None, Some(active)) => {
            let conversation = if split { chat::view_transcript(app, Some(active), 0.0) } else { chat::view(app, Some(active)) };
            panels::subagents::view_center(app, conversation)
        }
        (None, None) => start_view(app, split),
    };
    let ask = s.ask.as_ref().filter(|ask| app.sessions().active.as_ref() == Some(&ask.session)).map(ask_view);
    let notice = s.notice.as_ref().map(|notice| {
        let body = row![
            label(notice.as_str(), T::Caption, Tone::Muted).width(Fill),
            icon_button(Icon::X, "Dismiss notice", Some(shell(Msg::DismissNotice))),
        ].align_y(Alignment::Center);
        container(body).padding([sp(Sp::Xs), sp(Sp::Xl)])
    });
    // `ground` stays the first child whatever appears around it, so the conversation keeps its scroll position.
    let ground = column![ground, ask, notice].height(Fill);
    column![column![strip, topbar(app)], container(ground).style(style::container(Surface::Ground)).width(Fill).height(Fill)].into()
}

fn ask_view(ask: &Ask) -> Element<'_, Message> {
    let confirm = omgui_ui_kit::widgets::confirm(ask.text.as_str(), "Stop all", "Keep running", Some(Message::Shell(Msg::Ask(true))), Message::Shell(Msg::Ask(false)));
    container(confirm).padding([sp(Sp::Xs), sp(Sp::Xl)]).into()
}

fn view_screen<'a>(app: &'a App, screen: &str) -> Element<'a, Message> {
    match screen {
        "sessions" => sessions::transfer::view_screen(app),
        "decisions" => decisions::view_screen(app),
        "models" => settings::models::view_screen(app),
        "agents" => settings::agents::view_screen(app),
        "workflows" => settings::workflows::view_screen(app),
        "projects" => settings::projects::view_screen(app),
        "peers" => settings::peers::view_screen(app),
        "updates" => settings::updates::view_screen(app),
        _ => label("Unknown screen", T::Body, Tone::Normal).into(),
    }
}

fn start_view(app: &App, split: bool) -> Element<'_, Message> {
    let project = app.shell.workspace.project.as_deref();
    let place = project.map_or_else(|| omgui_ui_core::shell::workspace::describe(&app.shell.workspace.cwd).path, str::to_owned);
    let now = now_ms();
    let recents = sidebar::recents(app).into_iter().filter(|s| project.is_none_or(|project| s.project.as_deref() == Some(project)));
    let rows: Vec<Element<'_, Message>> = recents
        .take(RECENTS)
        .map(|s| {
            let content = row![label(s.title.as_str(), T::Body, Tone::Normal).width(Fill).wrapping(text::Wrapping::None), label(ago(now, s.updated), T::Caption, Tone::Muted)];
            let content = content.spacing(sp(Sp::M)).align_y(Alignment::Center);
            button(content).width(Fill).padding([sp(Sp::S), sp(Sp::M)]).style(style::button(ButtonKind::Row { selected: false })).on_press(Message::Shell(Msg::OpenRecent(s.id.clone()))).into()
        })
        .collect();
    let header = if project.is_some() { format!("Recent in {place}") } else { "Recent".to_owned() };
    let recent = (!rows.is_empty()).then(|| {
        let mut list = column![];
        for (index, row) in rows.into_iter().enumerate() {
            list = list.push((index > 0).then(|| rule::horizontal(1).style(style::rule))).push(row);
        }
        column![label(header, T::Caption, Tone::Muted), container(list).style(style::container(Surface::Card)).width(Fill)].spacing(sp(Sp::S))
    });
    let status = if app.sessions().starting.is_some() { format!("Starting a session in {place}…") } else { format!("in {place}") };
    let heading = column![label("What should we work on?", T::Title, Tone::Normal), label(status, T::Body, Tone::Muted)];
    let conversation = if split { chat::view_transcript(app, None, 0.0) } else { chat::view(app, None) };
    let body = column![heading.spacing(sp(Sp::Xs)).width(Fill).align_x(Alignment::Center), conversation];
    let body = body.push(recent).spacing(sp(Sp::L)).width(Fill).max_width(width(LayoutRole::ComposerWidth));
    container(scrollable(container(body).center_x(Fill).padding(pad_x(Sp::Xl))).height(Length::Shrink)).center(Fill).into()
}

fn shell(msg: Msg) -> Message { Message::Shell(msg) }

fn topbar(app: &App) -> Element<'_, Message> {
    let s = &app.shell;
    let status = app.sessions().active().and_then(|session| sessions::turn_status(&session.dom));
    let status = status.map(|status| container(label(status, T::Caption, Tone::Faint).wrapping(text::Wrapping::None)).padding(pad_x(Sp::Xs)));
    let dock_hidden = s.tiles.dock().is_none();
    let toggle = icon_button(Icon::PanelRight, if dock_hidden { "Show dock" } else { "Hide dock" }, Some(shell(Msg::Tiles(omgui_ui_core::shell::tiles::Msg::ToggleDock))));
    let full = s.tiles.find("chat").map(|(pane, _)| icon_button(Icon::Maximize, "Full screen chat", Some(shell(Msg::Tiles(omgui_ui_core::shell::tiles::Msg::Maximize(pane))))));
    let crumbs = width_responsive(move |width| breadcrumb(app, width));
    let bar = row![crumbs].extend(button_bars::controls(app, Place::Topbar)).push(status).push(toggle).push(full).spacing(sp(Sp::S)).align_y(Alignment::Center);
    container(bar.padding(pad_x(Sp::M))).style(style::container(Surface::Ground)).width(Fill).center_y(width(LayoutRole::BarHeight)).clip(true).into()
}

fn breadcrumb(app: &App, budget: f32) -> Element<'_, Message> {
    let (body_size, label_size, gap) = (ts(T::Body), ts(T::Label), sp(Sp::S));
    let body_font = tokens().font(T::Body);
    let bold_font = iced::Font { weight: iced::font::Weight::Bold, ..body_font };
    let chevron = || tinted(Icon::ChevronRight, T::Label, Tone::Muted);
    let strong = |s: String| label(s, T::Body, Tone::Normal).font(bold_font).wrapping(text::Wrapping::None);
    let fit = |s: &str, width: f32, font| ellipsize_text(s, width, body_size, font, EllipsisMode::End);
    let session = app.sessions().active.as_ref().and_then(|id| app.sessions().summary(id.as_str()));
    let mut left = row![].spacing(gap).align_y(Alignment::Center);
    match (settings::projects::shown(app), session) {
        (Some(project), _) => {
            let shown = fit(project, (budget - measure_text_width("Projects", body_size, body_font) - 2.0 * gap - label_size).max(0.0), bold_font);
            let title = tip_if_cut(strong(shown.clone()).into(), &shown, project);
            left = left.push(label("Projects", T::Body, Tone::Muted).wrapping(text::Wrapping::None)).push(chevron()).push(title);
        }
        (None, None) => {
            let shown = fit("New session", budget, body_font);
            left = left.push(tip_if_cut(label(shown.clone(), T::Body, Tone::Muted).wrapping(text::Wrapping::None).into(), &shown, "New session"));
        }
        (None, Some(session)) => {
            let node = omgui_ui_settings::settings::peers::node(app, &session.node);
            let place = match &session.project {
                Some(project) => Some((Some(project.as_str()), if node.local { project.clone() } else { format!("{project} on {}", node.name) })),
                None => (!node.local).then(|| (None, format!("on {}", node.name))),
            };
            let overhead = match &place {
                Some((Some(_), _)) => 2.0 * sp(Sp::Xs) + 2.0 * gap + label_size,
                Some((None, _)) => 2.0 * gap + label_size,
                None => 0.0,
            };
            let waiting = if session.waiting { gap + measure_text_width("· Needs you", label_size, tokens().font(T::Label)) } else { 0.0 };
            let content = (budget - overhead - waiting).max(0.0);
            let title_budget = match place {
                Some((project, full_place)) => {
                    let reserve = measure_text_width(&session.title, body_size, bold_font).min(content * 0.55);
                    let shown = fit(&full_place, (content - reserve).min(measure_text_width(&full_place, body_size, body_font)).max(0.0), body_font);
                    let crumb = label(shown.clone(), T::Body, Tone::Muted).wrapping(text::Wrapping::None);
                    let crumb: Element<'_, Message> = match project {
                        Some(project) => button(crumb).on_press(sidebar::open_project(project)).style(style::button(ButtonKind::Ghost)).padding([sp(Sp::Xs) / 2.0, sp(Sp::Xs)]).into(),
                        None => crumb.into(),
                    };
                    left = left.push(tip_if_cut(crumb, &shown, &full_place)).push(chevron());
                    (content - measure_text_width(&shown, body_size, body_font)).max(0.0)
                }
                None => content,
            };
            let shown = fit(&session.title, title_budget, bold_font);
            let title = tip_if_cut(strong(shown.clone()).into(), &shown, &session.title);
            left = left.push(title).push(session.waiting.then(|| label("· Needs you", T::Label, Tone::Warn).wrapping(text::Wrapping::None)));
        }
    }
    container(left).width(Fill).clip(true).into()
}

fn tip_if_cut<'a>(el: Element<'a, Message>, shown: &str, full: &str) -> Element<'a, Message> {
    if shown == full {
        return el;
    }
    omgui_ui_kit::widgets::tip(el, full.to_owned(), tooltip::Position::Bottom)
}

pub(super) fn scrolling_strip<'a>(id: &'static str, tabs: impl Into<Element<'a, Message>>) -> Element<'a, Message> {
    mouse_area(tab_scroll(tabs).id(id)).on_scroll(move |d| shell(Msg::TabsWheel(id, d))).into()
}

#[cfg(test)]
mod tests;
