use omgui_ui_decisions::decisions::StateAccess as _;
use omgui_ui_session::sessions::StateAccess as _;
use omgui_ui_session::harness::StateAccess as _;
use iced::keyboard::key::Named;
use iced::keyboard::Modifiers;
use iced::widget::operation;
use iced::widget::pane_grid;
use iced::{Element, Subscription, Task, Theme, window};

use omgui_ui_core::commands::{Command, unknown};
use omgui_ui_core::hooks::Hooks;
use omgui_ui_core::app::{App, Message, Routed};
use omgui_ui_core::services::Services;
use omgui_ui_core::shell::keymap::{ChordKey::{Char as C, Named as N}, PRIMARY};
use crate::shell::tiles;
use crate::shell;
use omgui_ui_core::shell::Shell;
use omgui_ui_chat::chat;
use omgui_ui_decisions::decisions;
use omgui_ui_panels::panels;
use omgui_ui_profiles::profiles;
use omgui_ui_sandbox::sandbox;
use omgui_ui_profiles::script;
use omgui_ui_profiles::tiles as profile_tiles;
use omgui_ui_session::sessions;
use omgui_ui_profiles::screens;
use omgui_ui_settings::settings;
use omgui_ui_surfaces::surfaces;
use omgui_ui_terminal::terminal;
use omgui_ui_tools::tools;
use omgui_ui_usage::usage;

pub fn sync_config(app: &mut App) {
    let stamp = app.services.config.stamp();
    if stamp == app.config_stamp { return }
    app.config_stamp = stamp;
    let Some(config) = app.read_config("settings") else { return };
    app.shell.apply_config(&config);
    shell::sidebar::reorder(app);
    app.harness_mut().access = config.harness.approval_modes;
    app.decisions_mut().policy = config.unattended;
    profiles::configured(app, &config.profile);
    chat::set_line_length(app, config.chat_line_length);
    chat::set_prompt_predictions(app, config.prompt_predictions, config.prediction_alternatives);
}

pub fn boot() -> (App, Task<Message>) {
    let (services, warnings) = Services::load().unwrap_or_else(|error| panic!("{error}"));
    let (mut app, task) = build(services);
    if !warnings.is_empty() {
        let mut notices = warnings;
        notices.extend(app.shell.notice.take());
        app.notify(notices.join("; "));
    }
    let open = shell::windows::open_main(&mut app);
    // Iced processes font loads only once the window compositor exists.
    (app, open.chain(task))
}

fn core_hooks() -> Hooks {
    Hooks {
        sync_config,
        commands: crate::commands::ALL,
        reorder: shell::sidebar::reorder,
        set_folder: shell::workspace::set_folder,
        folder_chip: shell::workspace::chip,
        open_tab: shell::open_tab,
        reveal_tab: shell::reveal_tab,
        close_tab: tiles::close_tab,
        focus_tab: tiles::focus_tab,
        tile_title: tiles::title,
        apply_layout: shell::windows::apply_layout,
        detach_transcript: shell::windows::detach_transcript,
        show_screen: shell::show_screen,
        close_screen: shell::close_screen,
        picker: shell::picker::picker,
        picker_with: shell::picker::picker_with,
        check_profile: shell::check_profile,
        open_session: shell::sidebar::open_session,
        activate_project: shell::workspace::activate_project,
        clear_project: shell::workspace::clear_project,
        forget_project: shell::workspace::forget_project,
        rename_project: shell::workspace::rename_project,
        button_controls: |app, place| shell::button_bars::controls(app, place).collect(),
        open_remote: terminal::open_remote,
        close_overlay: script::close_overlay,
    }
}

/// The session feature's upcalls; the fan-out slices keep the order the features ran in before the split.
fn session_hooks() -> omgui_ui_session::hooks::Hooks {
    omgui_ui_session::hooks::Hooks {
        lifecycle: omgui_ui_lifecycle::sessions::lifecycle(),
        jam_root: tools::jam::root_of,
        jam_control: tools::jam::runner::user_control,
        jam_graph_apply: |app, root, run, toml, paused| tools::jam::runner::apply_graph(app, root, run, toml, paused).map(|(_, task)| task),
        jam_graph_validate: tools::jam::runner::validate_graph,
        jam_start_config: tools::jam::runner::start_config,
        jam_start_source: tools::jam::runner::start_source,
        jam_configs: tools::jam::runner::configs,
        jam_save_config: tools::jam::runner::save_config,
        jam_approve: tools::jam::exec::approve,
        jam_permissions: tools::jam::set_permissions,
        jam_chip: omgui_ui_jam::chip,
        changed_chat: &[chat::changed],
        changed_decisions: &[decisions::changed],
        changed_appended: &[panels::subagents::changed],
        changed_panels: &[panels::agents::changed, panels::subagents::changed, panels::tree::changed],
        changed: &[settings::projects::changed, tools::changed, surfaces::changed, settings::models::changed, settings::peers::changed, settings::updates::changed, sandbox::changed],
        contribute: &[tools::contribute, surfaces::contribute, settings::models::contribute, settings::projects::contribute, settings::workflows::contribute],
        host_tools: &[tools::host_tools, surfaces::host_tools, settings::projects::host_tools, sandbox::host_tools],
        before_send: &[tools::jam::before_send, settings::updates::before_send],
        contribute_delegated: tools::contribute_delegated,
        finish_delegation: tools::finish_delegation,
        release_delegation_results: tools::release_delegation_results,
        forget_session: tools::forget_session,
        cancel_delegation: tools::cancel_delegation,
        detach_delegation: tools::detach_delegation,
        close_delegations: tools::close_delegations,
        reserve_delegated_turn: tools::reserve_delegated_turn,
        starting_delegation: tools::starting_delegation,
        is_active_child: tools::is_active_child,
        answer_card: tools::answer_card,
        answer_delegated_question: tools::answer_delegated_question,
        begin_delegated_send: tools::begin_delegated_send,
        opens_current_turn: tools::opens_current_turn,
        hosts: |app| tools::hosts(app).cloned().collect(),
        omp_tool_names: tools::omp_tool_names,
        relist_omp_tools: tools::relist_omp_tools,
        tool_specs: surfaces::tool_specs,
        sandbox_tool: sandbox::tool_info,
        delegation_models: settings::models::delegation_models,
        remote_service: |app| tools::StateAccess::tools(app).remote_service(),
        transition_failed: script::transition_failed,
        in_transition: script::in_transition,
        session_starting: script::session_starting,
        current_session_attempt: script::current_session_attempt,
        session_started: |app, id, commit| {
            let started = id.clone();
            script::session_started(app, id, move |app| {
                let (task, result) = commit(app);
                (Task::batch([task, tools::jam::runner::launch_settled(app, &started, result.is_ok())]), result)
            })
        },
        session_cancelled: script::session_cancelled,
        context_changed: script::context_changed,
        installation: settings::updates::installation,
        set_model: settings::models::set_model,
        model_completions: settings::models::completions,
        model_chip: settings::models::model_chip,
        effort_chip: settings::models::effort_chip,
        workflow_chip: settings::workflows::chip,
        workflow_rules: settings::workflows::rules,
        project_chip: settings::projects::chip,
        fork_remote: |app, peer, session| settings::peers::update(app, settings::peers::Msg::ForkRemote { peer, session }),
        btw_ask: panels::btw::ask,
        files_paths: panels::files::paths,
        files_refresh: panels::files::refresh,
        diff_refresh: panels::diff::refresh,
        tree_refresh: panels::tree::refresh,
        tree_turns_read: panels::tree::turns_read,
        subagents_send: panels::subagents::send,
        subagents_can_send: panels::subagents::can_send,
        open_mcp_app: |app, session, node| surfaces::update(app, surfaces::Msg::McpApp(surfaces::mcp_app::Msg::Open(session, node))),
        open_ref: omgui_ui_surfaces::editor::open_ref,
        follow: terminal::follow,
        answer: decisions::answer,
        answered: |message| match message.feature::<decisions::Msg>() { Some(decisions::Msg::Answered { result, .. }) => Some(result), _ => None },
        decision_open: decisions::is_open,
        answer_failed: decisions::answer_failed,
        card: decisions::card,
        unsent_prompt: chat::unsent_prompt,
        unsent: chat::unsent,
        release: chat::release,
        starting: chat::starting,
        started: chat::started,
        succeeded: chat::succeeded,
        start_failed: chat::start_failed,
        audio_start_failed: chat::audio_start_failed,
        pending_center_send: chat::pending_center_send,
        finish_image_delivery: chat::finish_image_delivery,
        has_editor_history: chat::has_editor_history,
        recovered_editor: chat::recovered_editor,
        replace_recovered_draft: chat::replace_recovered_draft,
        rewind_draft: chat::rewind_draft,
        script_prompt: chat::composer::script_prompt,
        script_insert: chat::composer::script_insert,
        draft_text: chat::draft_text,
        dictation_closing: chat::audio::dictation_closing,
        audio_owns: chat::audio::owns,
        audio_released: chat::audio::released,
        chat_view: chat::view,
        #[cfg(windows)]
        open_notification: |app, session| {
            let restored = shell::tray::restore(app);
            let opened = shell::sidebar::open_session(app, session.to_string());
            Task::batch([restored, opened])
        },
    }
}

pub fn build(services: Services) -> (App, Task<Message>) {
    let config_stamp = services.config.stamp();
    let (saved, config_error) = match services.config.load() {
        Ok(config) => (config, None),
        Err(error) => (Default::default(), Some(error)),
    };
    let themes = services.dirs.data.join("themes");
    let mut theme_notices = omgui_ui_kit::theme::scan_themes(&themes);
    let active = saved.active_project.clone().filter(|active| active.cwd.is_dir());
    let (project, cwd) = active.map_or_else(|| (None, services.workspace.clone()), |active| (Some(active.name), active.cwd));
    let (profiles, profile_notice) = profiles::State::load(&services.dirs.data, &saved);
    let (mut shell, setup) = Shell::new(&saved, crate::commands::ALL);
    shell.themes_stamp = omgui_ui_kit::theme::themes_stamp(&themes);
    (shell.workspace.project, shell.workspace.cwd) = (project, cwd);
    let harness = omgui_ui_session::harness::State::new(services.harnesses.default_id());
    let mut app = App::new(services, shell, config_stamp);
    app.insert_state(core_hooks());
    app.insert_state(session_hooks());
    app.insert_state(crate::kit::ground::State::default());
    app.insert_state(profiles);
    app.insert_state(screens::profiles::State::default());
    app.insert_state(screens::buttons::State::default());
    app.insert_state(script::State::default());
    app.insert_state(profile_tiles::State::default());
    app.insert_state(sessions::State::default());
    app.insert_state(chat::State::default());
    app.insert_state(panels::agents::State::default());
    app.insert_state(panels::subagents::State::default());
    app.insert_state(panels::tree::State::default());
    app.insert_state(decisions::State::default());
    app.insert_state(omgui_ui_jam::State::default());
    app.insert_state(harness);
    app.insert_state(settings::models::State::default());
    app.insert_state(settings::agents::State::default());
    app.insert_state(settings::workflows::State::default());
    app.insert_state(settings::projects::State::default());
    app.insert_state(settings::peers::State::default());
    app.insert_state(settings::updates::State::default());
    app.insert_state(tools::State::default());
    app.insert_state(sandbox::State::default());
    app.insert_state(surfaces::State::default());
    app.insert_state(terminal::State::default());
    app.insert_state(panels::files::State::default());
    app.insert_state(omgui_ui_surfaces::editor::State::default());
    app.insert_state(panels::diff::State::default());
    app.insert_state(usage::State::default());
    app.insert_state(screens::appearance::State::default());
    app.harness_mut().access = saved.harness.approval_modes;
    app.decisions_mut().policy = saved.unattended;
    chat::set_line_length(&mut app, saved.chat_line_length);
    chat::set_prompt_predictions(&mut app, saved.prompt_predictions, saved.prediction_alternatives);
    if let Some(error) = config_error { app.notify(format!("Can't read the settings: {error}")) }
    chat::boot(&mut app);
    let boots = [
        settings::updates::boot(&mut app),
        omgui_ui_lifecycle::harness::boot(&mut app),
        omgui_ui_lifecycle::sessions::boot(&mut app),
        panels::agents::boot(&mut app),
        tools::boot(&mut app),
        tools::jam::runner::boot(&mut app),
        surfaces::boot(&mut app),
        settings::models::boot(&mut app),
        settings::projects::boot(&mut app),
        settings::peers::boot(&mut app),
        sandbox::boot(&mut app),
        settings::agents::boot(&mut app),
        settings::workflows::boot(&mut app),
        terminal::boot(&mut app),
        panels::files::boot(&mut app),
        panels::diff::boot(&mut app),
        usage::boot(&mut app),
        // Before the profile boots so its theme refresh sees the theme fonts as loading.
        omgui_ui_core::shell::load_theme_fonts(&mut app, &mut theme_notices),
        profiles::boot(&mut app),
    ];
    shell::boot(&mut app);
    shell::sidebar::reorder(&mut app);
    theme_notices.extend(app.shell.notice.take());
    theme_notices.extend(profile_notice);
    if !theme_notices.is_empty() { app.notify(theme_notices.join("; ")); }
    (app, Task::batch(boots.into_iter().chain([setup])))
}

pub fn update(app: &mut App, message: Message) -> Task<Message> {
    let was_hidden = shell::chat_hidden(app);
    let task = match message {
        Message::Shell(msg) => shell::update(app, msg),
        Message::Feature(Routed { payload, route, .. }) => route(payload, app),
        Message::Key(event) => shell::key(app, event),
        Message::Window(id, event) => shell::windows::event(app, id, event),
        Message::Tick => Task::none(),
        Message::Run(id) => omgui_ui_core::commands::run(app, &id),
        Message::Notice(notice) => {
            app.notify(notice);
            Task::none()
        }
    };
    profiles::observe_layout(app);
    let task = Task::batch([task, profile_tiles::observe(app)]);
    if was_hidden && !shell::chat_hidden(app) { Task::batch([task, chat::restore_scroll(app)]) } else { task }
}

pub fn view_window(app: &App, id: window::Id) -> Element<'_, Message> { shell::windows::view(app, id) }

pub fn title(app: &App, id: window::Id) -> String { shell::windows::title(app, id) }

pub fn theme(app: &App) -> Theme { app.shell.theme.clone() }

pub fn subscription(app: &App) -> Subscription<Message> {
    Subscription::batch([
        shell::subscription(app),
        omgui_ui_lifecycle::sessions::subscription(app),
        chat::subscription(app),
        panels::agents::subscription(app),
        panels::subagents::subscription(app),
        decisions::subscription(app),
        omgui_ui_jam::subscription(app),
        settings::models::subscription(app),
        settings::peers::subscription(app),
        settings::updates::subscription(app),
        settings::projects::subscription(app),
        tools::subscription(app),
        sandbox::subscription(app),
        surfaces::subscription(app),
        usage::subscription(app),
        profile_tiles::subscription(app),
    ])
}

/// The iced entry points on [`App`], so `app.update(message)` and friends read as before.
pub trait Lifecycle {
    fn update(&mut self, message: Message) -> Task<Message>;
    fn view_window(&self, id: window::Id) -> Element<'_, Message>;
    fn title(&self, id: window::Id) -> String;
    fn theme(&self) -> Theme;
    fn subscription(&self) -> Subscription<Message>;
}

impl Lifecycle for App {
    fn update(&mut self, message: Message) -> Task<Message> { update(self, message) }
    fn view_window(&self, id: window::Id) -> Element<'_, Message> { view_window(self, id) }
    fn title(&self, id: window::Id) -> String { title(self, id) }
    fn theme(&self) -> Theme { theme(self) }
    fn subscription(&self) -> Subscription<Message> { subscription(self) }
}

const NONE: Modifiers = Modifiers::empty();
const SHIFT: Modifiers = Modifiers::SHIFT;
const CTRL: Modifiers = Modifiers::CTRL;
const FOCUS_MODS: Modifiers = CTRL.union(Modifiers::ALT);

fn tile_menu(app: &mut App, side: Option<pane_grid::Direction>) -> Task<Message> {
    let Some(pane) = app.shell.tiles.focus else { return Task::none() };
    tiles::update(app, omgui_ui_core::shell::tiles::Msg::Menu(pane, side))
}

fn tile_focus(app: &mut App, direction: pane_grid::Direction) -> Task<Message> {
    let Some(pane) = app.shell.tiles.focus.and_then(|pane| app.shell.tiles.grid.adjacent(pane, direction)) else { return Task::none() };
    tiles::update(app, omgui_ui_core::shell::tiles::Msg::Focus(pane))
}

pub const COMMANDS: &[Command] = &[
    Command::new("session.new", "New session", "Commands", |app, _| sessions::start(app, None)).slash("new", "Start a new session").keys(&[(C('n'), PRIMARY)]),
    Command::new("panel.toggle", "Toggle dock", "Commands", |app, _| tiles::update(app, omgui_ui_core::shell::tiles::Msg::ToggleDock)).keys(&[(C('b'), PRIMARY)]),
    Command::new("tile.close", "Close active tile", "Commands", |app, _| {
        let Some(pane) = app.shell.tiles.focus.filter(|&pane| app.shell.tiles.can_close(pane)) else { return Task::none() };
        let Some(stack) = app.shell.tiles.grid.get(pane) else { return Task::none() };
        let active = stack.active;
        tiles::update(app, omgui_ui_core::shell::tiles::Msg::Close(pane, active))
    }),
    Command::new("tile.split.left", "Split pane left", "Commands", |app, _| tile_menu(app, Some(pane_grid::Direction::Left))).keys(&[(N(Named::ArrowLeft), PRIMARY)]),
    Command::new("tile.split.right", "Split pane right", "Commands", |app, _| tile_menu(app, Some(pane_grid::Direction::Right))).keys(&[(N(Named::ArrowRight), PRIMARY)]),
    Command::new("tile.split.up", "Split pane up", "Commands", |app, _| tile_menu(app, Some(pane_grid::Direction::Up))).keys(&[(N(Named::ArrowUp), PRIMARY)]),
    Command::new("tile.split.down", "Split pane down", "Commands", |app, _| tile_menu(app, Some(pane_grid::Direction::Down))).keys(&[(N(Named::ArrowDown), PRIMARY)]),
    Command::new("tile.add", "Add tile", "Commands", |app, _| tile_menu(app, None)),
    Command::new("tile.maximize", "Maximize or restore pane", "Commands", |app, _| {
        let Some(pane) = app.shell.tiles.focus else { return Task::none() };
        tiles::update(app, omgui_ui_core::shell::tiles::Msg::Maximize(pane))
    }),
    Command::new("tile.focus.left", "Focus pane to the left", "Commands", |app, _| tile_focus(app, pane_grid::Direction::Left)).keys(&[(N(Named::ArrowLeft), FOCUS_MODS)]),
    Command::new("tile.focus.right", "Focus pane to the right", "Commands", |app, _| tile_focus(app, pane_grid::Direction::Right)).keys(&[(N(Named::ArrowRight), FOCUS_MODS)]),
    Command::new("tile.focus.up", "Focus pane above", "Commands", |app, _| tile_focus(app, pane_grid::Direction::Up)).keys(&[(N(Named::ArrowUp), FOCUS_MODS)]),
    Command::new("tile.focus.down", "Focus pane below", "Commands", |app, _| tile_focus(app, pane_grid::Direction::Down)).keys(&[(N(Named::ArrowDown), FOCUS_MODS)]),
    Command::new("layout.reset", "Reset layout", "Commands", |app, _| tiles::update(app, omgui_ui_core::shell::tiles::Msg::Reset)),
    Command::new("layout.lock.toggle", "", "Commands", |app, _| tiles::update(app, omgui_ui_core::shell::tiles::Msg::ToggleLock))
        .keys(&[(C('l'), PRIMARY.union(SHIFT))])
        .each(|app| vec![(String::new(), (if app.shell.layout_locked { "Unlock tile layout" } else { "Lock tile layout" }).to_owned())]),
    Command::new("panel.agents", "Open Agents tab", "Commands", |app, _| shell::open_tab(app, "agents")).keys(&[(C('a'), Modifiers::ALT)]),
    Command::new(settings::projects::notes::COMMAND, "Open notes", "Commands", |app, _| settings::projects::notes::open_active(app)),
    Command::new("project.tabs.toggle", "", "Commands", |app, _| shell::workspace::toggle_tabs(app))
    .each(|app| vec![(String::new(), (if app.shell.workspace.project_tabs { "Hide project tabs" } else { "Show project tabs" }).to_owned())]),
    Command::new("palette.toggle", "Command palette", "Commands", |app, _| shell::update(app, omgui_ui_core::shell::Msg::Palette(omgui_ui_core::shell::palette::Message::Toggle))).keys(&[(C('k'), PRIMARY)]),
    Command::new(omgui_ui_core::shell::TAB_COMMAND, "", "Commands", shell::open_tab)
        .each(|app| tiles::kinds(app).filter(|(id, ..)| !matches!(id.as_ref(), "agents" | "jam.board" | "jam.graph" | settings::projects::notes::TAB)).map(|(id, title, ..)| (id.into_owned(), format!("Open {title} tab"))).collect()),
    Command::new("theme.", "", "Theme", |app, theme| {
        if !omgui_ui_kit::theme::theme_choices().iter().any(|(key, _)| key == theme) {
            return unknown(app, "theme.", theme);
        }
        shell::update(app, omgui_ui_core::shell::Msg::SetTheme(omgui_settings::app::ThemeRef(theme.to_owned())))
    })
    .each(|_| omgui_ui_kit::theme::theme_choices().into_iter().map(|(key, name)| (key, format!("Theme: {name}"))).collect()),
    // Internal: the Updates screen sends it once no work is running, to start the installed update.
    Command::new(omgui_ui_settings::settings::updates::RESTART_COMMAND, "", "Commands", |app, _| shell::quit::restart(app)),
    Command::new("appearance.open", "Appearance settings", "Commands", |app, _| screens::appearance::open(app)),
    Command::new("appearance.export", "Export resolved theme", "Theme", |app, _| screens::appearance::update(app, screens::appearance::Msg::Export)),
    Command::new("appearance.text.bigger", "Bigger text", "Commands", |app, _| screens::appearance::step_text(app, 0.1)).keys(&[(C('='), PRIMARY)]),
    Command::new("appearance.text.smaller", "Smaller text", "Commands", |app, _| screens::appearance::step_text(app, -0.1)).keys(&[(C('-'), PRIMARY)]),
    Command::new("appearance.text.reset", "Reset text size", "Commands", |app, _| screens::appearance::reset_text(app)).keys(&[(C('0'), PRIMARY)]),
    Command::new("session.next", "Next session", "Commands", |app, _| shell::sidebar::step(app, true)).keys(&[(N(Named::Tab), CTRL)]),
    Command::new("session.previous", "Previous session", "Commands", |app, _| shell::sidebar::step(app, false)).keys(&[(N(Named::Tab), CTRL.union(SHIFT))]),
    Command::new("project.tab.next", "Next project tab", "Commands", |app, _| shell::workspace::step_project_tab(app, true)).keys(&[(N(Named::PageDown), PRIMARY)]),
    Command::new("project.tab.previous", "Previous project tab", "Commands", |app, _| shell::workspace::step_project_tab(app, false)).keys(&[(N(Named::PageUp), PRIMARY)]),
    Command::new("sidebar.search", "Search sessions", "Commands", |_, _| operation::focus(omgui_ui_core::shell::sidebar::SEARCH_ID)).keys(&[(C('f'), PRIMARY.union(SHIFT))]),
    Command::new("focus.next", "Focus the next field", "Commands", |app, _| settings::models::focus_next(app)).keys(&[(N(Named::Tab), NONE)]),
    Command::new("focus.previous", "Focus the previous field", "Commands", |_, _| operation::focus_previous()).keys(&[(N(Named::Tab), SHIFT)]),
    Command::new("keymap.show", "Keyboard shortcuts", "Commands", |app, _| shell::update(app, omgui_ui_core::shell::Msg::Palette(omgui_ui_core::shell::palette::Message::OpenShortcuts))).keys(&[(C('/'), PRIMARY)]),
    Command::new("sidebar.tools", "Show tools", "Commands", |app, _| tools::open(app)),
    Command::new("sidebar.peers", "Show peers", "Commands", |app, _| settings::peers::open(app)),
    Command::new("session.goto.", "", "Sessions", |app, n| match n.parse::<usize>() {
        Ok(index) => match omgui_ui_core::shell::sidebar::order(app).get(index.wrapping_sub(1)).cloned() {
            Some(session) => shell::sidebar::open_session(app, session),
            None => {
                app.notify(format!("There is no session {n} in the sidebar"));
                Task::none()
            }
        },
        Err(_) => unknown(app, "session.goto.", n),
    })
    .each(|app| {
        let title = |id: &str| app.sessions().summary(id).map_or(id.to_owned(), |s| s.title.clone());
        omgui_ui_core::shell::sidebar::order(app).iter().enumerate().map(|(i, id)| ((i + 1).to_string(), format!("Go to session: {}", title(id)))).collect()
    }),
    Command::new("sidebar.pin", "", "Session", |app, _| match app.sessions().active.clone() {
        Some(id) => shell::sidebar::update(app, omgui_ui_core::shell::sidebar::Msg::TogglePin(id.to_string())),
        None => {
            app.notify("Open a session to pin it");
            Task::none()
        }
    })
    .each(|app| {
        let pinned = app.sessions().active.as_ref().map(|id| app.shell.sidebar.pins.contains(id.as_str()));
        pinned.map(|pinned| (String::new(), (if pinned { "Unpin session" } else { "Pin session" }).to_owned())).into_iter().collect()
    }),
    Command::new("panel.tab.", "", "Commands", |app, n| match n.parse::<usize>() {
        Ok(index) => match app.shell.tiles.dock_tabs().get(index.wrapping_sub(1)).cloned() {
            Some(tab) => shell::open_tab(app, &tab),
            None => {
                app.notify(format!("There is no dock tab {n}"));
                Task::none()
            }
        },
        Err(_) => unknown(app, "panel.tab.", n),
    })
    .hidden(),
];

#[cfg(test)]
pub(crate) mod tests;
