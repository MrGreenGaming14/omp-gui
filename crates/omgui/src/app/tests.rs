use omgui_ui_profiles::profiles::StateAccess as _;
use std::sync::Arc;
use std::time::{Duration, Instant};

use iced::futures::channel::mpsc;
use iced::futures::{FutureExt, StreamExt};
use iced::keyboard::key::{Named, NativeCode, Physical};
use iced::keyboard::{self, Key, Modifiers};
use iced::widget::text_editor::{Action, Edit};
use iced::{Size, Task};
use iced_futures::subscription::{Tracker, into_recipes};
use iced_runtime::Action as RuntimeAction;
use omgui_contracts::harness::{Adapter, Answer, HarnessSession, Prompt, SessionEvent, SessionState};
use omgui_harness::omp::account::OmpLaunch;
use omgui_harness::testing::ScriptedAdapter;
use omgui_models::service::FilesSource;
use omgui_settings::app::{Axis, Layout, Profile, ProfileStore, Tile};
use omgui_settings::models::files::OmpFiles;
use omgui_settings::models::login::UrlOpener;
use omgui_trust::NodeIdentity;
use omgui_util::error::{Errc, Result, fail};
use tempfile::TempDir;
use tokio::runtime::Runtime;

use super::*;
use omgui_ui_core::services::{Dirs, Harnesses, NodeServices, Parts, models_parts};
use omgui_ui_chat::chat::composer;
use omgui_ui_core::shell::keymap::Platform;
use omgui_ui_core::shell::palette::CommandId;
use crate::shell::windows;
use omgui_ui_core::shell::windows::{Overlay, SettingsTab};

const PATIENCE: Duration = Duration::from_secs(10);

fn key_event(key: Key, modifiers: Modifiers) -> keyboard::Event {
    let physical_key = Physical::Unidentified(NativeCode::Unidentified);
    keyboard::Event::KeyPressed { modified_key: key.clone(), key, physical_key, location: keyboard::Location::Standard, modifiers, repeat: false, text: None }
}

pub(crate) struct TestApp {
    pub app: App,
    pub harness: ScriptedAdapter,
    pub(crate) dir: TempDir,
    pub(crate) runtime: Arc<Runtime>,
    tracker: Tracker,
    feed: (mpsc::Sender<Message>, mpsc::Receiver<Message>),
}

impl TestApp {
    pub(crate) fn test(id: &'static str) -> Self {
        Self::test_with_opener(id, Arc::new(NoBrowser))
    }

    pub(crate) fn test_with_opener(id: &'static str, opener: Arc<dyn UrlOpener>) -> Self {
        let capabilities = omgui_contracts::harness::Capabilities::builder().host_tools().mcp_servers().build();
        let runtime = tokio::runtime::Builder::new_current_thread().enable_all().build().expect("a runtime");
        Self::open(Arc::new(runtime), ScriptedAdapter::new(id).capabilities(capabilities), "testhost", tempfile::tempdir().expect("a temp dir"), opener)
    }

    /// An omp session double that lists two models with different thinking levels and accepts effort switches.
    pub(crate) fn model_test() -> Self {
        let capabilities = omgui_contracts::harness::Capabilities::builder().host_tools().mcp_servers().build();
        let runtime = tokio::runtime::Builder::new_current_thread().enable_all().build().expect("a runtime");
        let harness = ScriptedAdapter::new("omp").capabilities(capabilities).models(&[("anthropic/sonnet", &["low", "high"]), ("anthropic/opus", &["low"])]).effort();
        Self::open(Arc::new(runtime), harness, "testhost", tempfile::tempdir().expect("a temp dir"), Arc::new(NoBrowser))
    }
}

impl TestApp {
    fn open(runtime: Arc<Runtime>, harness: ScriptedAdapter, name: &str, dir: TempDir, opener: Arc<dyn UrlOpener>) -> Self {
        Self::open_with_boot(runtime, harness, name, dir, opener, false)
    }

    fn open_with_boot(runtime: Arc<Runtime>, harness: ScriptedAdapter, name: &str, dir: TempDir, opener: Arc<dyn UrlOpener>, boot: bool) -> Self {
        let dirs = Dirs::new(dir.path().join("omgui"));
        let config = omgui_settings::app::ConfigStore::in_dir(&dirs.data);
        let mut settings = config.load().expect("the default config");
        settings.network.discovery.mdns = false;
        settings.network.discovery.tailscale = false;
        config.save(&settings).expect("config saved");
        let mut harnesses = Harnesses::default();
        let id = harness.harness();
        harnesses.add_adapter(Arc::new(harness.clone()), id, true, None, Some(dir.path().join("omp-usage")));
        let identity = NodeIdentity::from_secret_bytes(&[name.len() as u8; 32]);
        let node = NodeServices::open(identity, name.to_owned(), omgui_trust::KeySource::Memory { reason: "test".into() }, &dirs.data).expect("the node");
        let omp_program = omgui_harness::omp::OmpProgram::from(dir.path().join("no-omp"));
        let launch = OmpLaunch { executable: omp_program.clone(), cwd: None, env: Vec::new() };
        let models = omgui_models::service::Parts { files: FilesSource::Fixed(OmpFiles::new(dir.path().join("omp"))), validator: Arc::new(NoOmp), ..models_parts(launch, &Harnesses::default()) };
        let summarize: omgui_contracts::Summarize = Arc::new(|_: String, _: String| -> futures::future::BoxFuture<'static, Result<String>> { Box::pin(async { fail::<String>(Errc::Unsupported, "no model calls in tests") }) });
        let parts = Parts { harnesses, models, omp_program, summarizer: Arc::new(move |_: Option<&str>| (Arc::clone(&summarize), None::<String>)), home: dir.path().join("home"), opener };
        let services = Services::assemble(node, dirs, dir.path().to_owned(), parts).expect("services");
        let entered = runtime.enter();
        let (app, startup) = build(services);
        let startup = boot.then_some(startup);
        drop(entered);
        let mut test = Self { app, harness, dir, runtime, tracker: Tracker::new(), feed: mpsc::channel(256) };
        if let Some(startup) = startup {
            test.run(startup);
        } else {
            let (rows, problems, empty) = omgui_ui_session::sessions::scan(&test.app.services.library);
            test.send(Message::from(sessions::Msg::Stored { rows, problems, empty }));
        }
        test
    }

    pub(crate) fn reopen(self) -> Self {
        self.reopen_with_boot(false)
    }

    pub(crate) fn reopen_booted(self) -> Self {
        self.reopen_with_boot(true)
    }

    fn reopen_with_boot(self, boot: bool) -> Self {
        let Self { app, harness, dir, runtime, tracker, .. } = self;
        let name = app.services.node.label.clone();
        {
            let _entered = runtime.enter();
            drop((app, tracker));
        }
        // The old runtime owns subscription tasks that can still hold journal handles.
        drop(runtime);
        let runtime = tokio::runtime::Builder::new_current_thread().enable_all().build().expect("a runtime");
        Self::open_with_boot(Arc::new(runtime), harness, &name, dir, Arc::new(NoBrowser), boot)
    }

    pub(crate) fn send(&mut self, message: Message) {
        let task = {
            let _entered = self.runtime.enter();
            self.app.update(message)
        };
        self.run(task);
    }

    pub(crate) fn run(&mut self, task: Task<Message>) {
        let mut pending = vec![task];
        while let Some(task) = pending.pop() {
            let Some(stream) = iced_runtime::task::into_stream(task) else { continue };
            let outputs = self.runtime.block_on(async {
                let outputs = stream.filter_map(|action| async move {
                    match action {
                        RuntimeAction::Output(message) => Some(message),
                        RuntimeAction::LoadFont { bytes, channel } => {
                            iced_graphics::text::font_system().write().unwrap().load_font(bytes);
                            let _ = channel.send(Ok(()));
                            None
                        }
                        _ => None,
                    }
                });
                tokio::time::timeout(PATIENCE, outputs.collect::<Vec<_>>()).await.expect("the task finished")
            });
            let _entered = self.runtime.enter();
            pending.extend(outputs.into_iter().map(|message| self.app.update(message)));
        }
    }

    pub(crate) fn command(&mut self, id: &str) { self.send(Message::Run(id.to_owned())) }

    fn flush_profile(&mut self) {
        self.app.profiles_mut().dirty = self.app.profiles_mut().dirty.map(|_| Instant::now() - Duration::from_secs(1));
        self.send(Message::Shell(omgui_ui_core::shell::Msg::CheckProfile));
    }

    fn type_text(&mut self, text: &str) {
        for c in text.chars() {
            self.send(Message::from(chat::Msg::Composer(self.app.sessions().active.clone(), composer::Message::Edit(Action::Edit(Edit::Insert(c))))));
        }
    }

    pub(crate) fn prompt(&mut self, text: &str) {
        self.type_text(text);
        self.send(Message::from(chat::Msg::Composer(self.app.sessions().active.clone(), composer::Message::Submit)));
    }

    fn key(&mut self, key: Key, modifiers: Modifiers) { self.send(Message::Key(key_event(key, modifiers))) }

    fn pump_feeds(&mut self) {
        let _entered = self.runtime.enter();
        let futures = self.tracker.update(into_recipes(self.app.subscription()).into_iter(), self.feed.0.clone());
        for future in futures {
            self.runtime.spawn(future);
        }
        let messages = self.runtime.block_on(async {
            tokio::time::sleep(Duration::from_millis(5)).await;
            let mut messages = Vec::new();
            while let Some(Some(message)) = self.feed.1.next().now_or_never() {
                messages.push(message);
            }
            messages
        });
        messages.into_iter().for_each(|message| self.send(message));
    }

    pub(crate) fn until(&mut self, what: &str, done: impl Fn(&App) -> bool) {
        let deadline = Instant::now() + PATIENCE;
        while !done(&self.app) {
            assert!(Instant::now() < deadline, "timed out waiting until {what}");
            self.pump_feeds();
        }
    }

    pub(crate) fn session(&mut self, text: &str) -> String {
        if let Some(prev) = self.active().map(str::to_owned) {
            self.command("session.new");
            self.until("a new session is active", |app| app.sessions().active.as_ref().is_some_and(|id| id.as_str() != prev));
        }
        self.prompt(text);
        self.until("the session ran", |app| app.sessions().active().is_some_and(|s| s.harness.is_some() && omgui_ui_session::sessions::turns(&s.dom).next().is_some() && !s.busy()));
        self.active().expect("an active session").to_owned()
    }

    fn active(&self) -> Option<&str> { self.app.sessions().active.as_ref().map(|id| id.as_str()) }
    fn notice(&self) -> &str { self.app.shell.notice.as_deref().unwrap_or_default() }
    fn composer(&self) -> String { chat::draft_text(&self.app, self.app.sessions().active.as_ref()) }
}

struct NoBrowser;

impl UrlOpener for NoBrowser {
    fn open_url(&self, url: &str) -> Result<()> { fail(Errc::Unsupported, format!("no browser in tests: {url}")) }
}

struct NoOmp;

#[async_trait::async_trait]
impl omgui_settings::models::files::SettingsValidator for NoOmp {
    async fn check_config(&self, _: &str, _: &[(String, serde_json::Value)]) -> Result<()> { Ok(()) }
    async fn check_models(&self, _: &str) -> Result<()> { Ok(()) }
}

pub(crate) struct TestBinding {
    state: SessionState,
    cancelled: std::sync::Mutex<Vec<String>>,
}

impl TestBinding {
    pub(crate) fn new(state: SessionState) -> Self { Self { state, cancelled: Default::default() } }
    pub(crate) fn cancelled(&self) -> Vec<String> { self.cancelled.lock().unwrap().clone() }
}

#[async_trait::async_trait]
impl HarnessSession for TestBinding {
    async fn send(&self, _: Prompt) -> Result<()> { panic!("the test binding must never receive a prompt") }
    async fn interrupt(&self) -> Result<()> { fail(Errc::Closed, "the transport has exited") }
    async fn answer(&self, _: omgui_core::NodeId, _: Answer) -> Result<()> { fail(Errc::Closed, "the transport has exited") }
    fn harness(&self) -> &'static str { "fake" }
    fn state(&self) -> SessionState { self.state }
    async fn cancel_subagent(&self, id: &str) -> Result<bool> {
        self.cancelled.lock().unwrap().push(id.to_owned());
        Ok(id == "coordinator")
    }
    async fn wait_idle(&self) -> Result<()> { Ok(()) }
    async fn shutdown(&self) -> Result<()> { Ok(()) }
}

#[test]
fn a_stale_running_snapshot_does_not_hold_the_queue_after_the_final_dom_patch() {
    use omgui_core::{DomWriter, TurnStatus, attr};

    let mut test = TestApp::test("fake");
    let id = test.session("first");
    test.prompt("ask");
    test.until("the approval is pending", |app| sessions::turn_status(&app.sessions().get(&id).unwrap().dom) == Some("Waiting"));
    test.prompt("/rename");
    let notice = "Name the session: /rename <name>";
    assert_ne!(test.notice(), notice);

    let session = test.app.sessions_mut().get_mut(&id).unwrap();
    session.harness = Some(Arc::new(TestBinding::new(SessionState::Running)));
    let turn = sessions::turns(&session.dom).last().unwrap().id;
    DomWriter::new(session.writer.as_ref().unwrap().as_ref()).set(turn, attr::STATUS, TurnStatus::Done).unwrap();
    test.until("the final patch releases the queued slash", |app| app.shell.notice.as_deref() == Some(notice));
    assert!(!test.app.sessions().get(&id).unwrap().busy());
}

#[test]
fn stopping_a_workflow_cancels_only_its_coordinator() {
    use omgui_contracts::harness::{Capabilities, Feature};
    use omgui_core::{DomWriter, ElementKind, TurnStatus, attr};

    let mut test = TestApp::test("fake");
    let id = omgui_bus::SessionId::from(test.session("workflow"));
    let caps = Capabilities::builder().features(&[Feature::CancelSubagent]).build();
    test.app.services.harnesses.add_adapter(Arc::new(test.harness.clone().capabilities(caps)), "fake", true, None, None);
    let binding = Arc::new(TestBinding::new(SessionState::Idle));
    let session = test.app.sessions_mut().get_mut(id.as_str()).unwrap();
    session.harness = Some(binding.clone());
    let turn = sessions::turns(&session.dom).next().unwrap().id;
    let writer = session.writer.clone().unwrap();
    let w = DomWriter::new(&*writer);
    for job in ["coordinator", "task#1", "task#2"] {
        let node = w.insert(turn, ElementKind::Job, [(attr::ID, job), (attr::KIND, "subagent"), (attr::STATUS, "running")], "").unwrap();
        if job != "coordinator" { w.set(node, attr::CANCELLABLE, false).unwrap(); }
    }
    w.insert(turn, ElementKind::Job, [(attr::ID, "unknown"), (attr::KIND, "subagent")], "").unwrap();
    session.dom = writer.with_dom(Clone::clone);
    session.stop = true;
    let task = sessions::react(&mut test.app, &sessions::Change::TurnEnded { session: id.clone(), turn, status: TurnStatus::Cancelled });
    test.run(task);
    let ask = test.app.shell.ask.take().unwrap();
    assert_eq!(ask.text, "1 agent is still running. Stop them too?");
    let notice = test.notice().to_owned();
    test.send(ask.yes);
    assert_eq!(binding.cancelled.lock().unwrap().as_slice(), ["coordinator"]);
    assert_eq!(test.notice(), notice);
}

#[test]
fn a_closed_harness_resumes_in_the_same_tab_and_ignores_old_replies() {
    let mut test = TestApp::test("fake");
    let id = omgui_bus::SessionId::from(test.session("before timeout"));
    let old: Arc<dyn HarnessSession> = Arc::new(TestBinding::new(SessionState::Closed));
    let session = test.app.sessions_mut().get_mut(id.as_str()).unwrap();
    session.harness = Some(old.clone());
    session.sent = true; // The old process exited before reporting the send.
    let (_event_tx, event_rx) = tokio::sync::mpsc::unbounded_channel();
    session.events = Some(sessions::Events::new(event_rx));
    let old_events = session.events_id().unwrap();
    let writer = session.writer.clone().unwrap();
    let original_turn = sessions::turns(&session.dom).next().unwrap().id;

    test.prompt("after timeout");
    test.until("the resumed session settles its second turn", |app| app.sessions().get(id.as_str()).is_some_and(|session| {
        sessions::turns(&session.dom).count() == 2 && !session.busy()
    }));
    let session = test.app.sessions().get(id.as_str()).unwrap();
    assert_eq!(test.active(), Some(id.as_str()));
    assert!(Arc::ptr_eq(session.writer.as_ref().unwrap(), &writer));
    assert_eq!(sessions::turns(&session.dom).next().unwrap().id, original_turn);
    assert_eq!(test.harness.seen().configs.len(), 2);
    assert_eq!(test.harness.seen().prompts, ["before timeout", "after timeout"]);

    test.send(Message::from(sessions::Msg::Event(old_events, id.clone(), SessionEvent::QueueUpdate {
        steering: vec!["stale".into()], follow_up: Vec::new(),
    })));
    test.send(Message::from(sessions::Msg::Sent(id.clone(), Arc::downgrade(&old), Prompt { text: "old draft".into(), ..Default::default() }, Err("old send failed".into()))));
    assert!(test.app.sessions().get(id.as_str()).unwrap().queue.is_empty());
    assert!(test.composer().is_empty());
    assert_ne!(test.notice(), "old send failed");
}

#[test]
fn a_rejected_stop_leaves_followups_queued_until_the_turn_settles() {
    let mut test = TestApp::test("fake");
    let id = omgui_bus::SessionId::from(test.session("first"));
    test.prompt("ask");
    test.until("the approval is pending", |app| app.sessions().get(id.as_str())
        .and_then(|session| sessions::turn_status(&session.dom)) == Some("Waiting"));
    test.prompt("followup");

    let session = test.app.sessions().get(id.as_str()).unwrap();
    let binding = Arc::downgrade(session.harness.as_ref().unwrap());
    let decision = session.dom.iter().find(|node| node.is_waiting_decision()).unwrap().id;
    test.send(Message::from(sessions::Msg::Interrupted(id.clone(), binding, Err("Stop was rejected".into()))));
    assert_eq!(test.notice(), "Stop was rejected");
    assert_eq!(test.harness.seen().prompts, ["first", "ask"]);

    let answer = Answer { values: vec![omgui_core::answer::ALLOW_ONCE.into()], by: "user".into(), ..Default::default() };
    let complete = omgui_ui_decisions::decisions::answer(&mut test.app, id.clone(), decision, answer);
    test.run(complete);
    test.until("the queued prompt ran after the pending turn finished", |app| app.sessions().get(id.as_str())
        .is_some_and(|session| sessions::turns(&session.dom).count() == 3 && !session.busy()));
    assert_eq!(test.harness.seen().prompts, ["first", "ask", "followup"]);
}

#[test]
fn keymap_chords_run_app_commands() {
    let (keymap, _) = crate::commands::keymap(Platform::Other, &[]);
    let char = |c: &str, m| key_event(Key::Character(c.into()), m);
    let named = |n, m| key_event(Key::Named(n), m);
    let table = [
        (char("k", Modifiers::CTRL), "palette.toggle"),
        (char("b", Modifiers::CTRL), "panel.toggle"),
        (char("a", Modifiers::ALT), "panel.agents"),
        (char("n", Modifiers::CTRL), "session.new"),
        (char("l", Modifiers::CTRL), "composer.focus"),
        (char("/", Modifiers::CTRL), "keymap.show"),
        (char("f", Modifiers::CTRL | Modifiers::SHIFT), "sidebar.search"),
        (char("3", Modifiers::CTRL), "session.goto.3"),
        (char("2", Modifiers::CTRL | Modifiers::ALT), "panel.tab.2"),
        (named(Named::Tab, Modifiers::CTRL), "session.next"),
        (named(Named::PageDown, Modifiers::CTRL), "project.tab.next"),
        (named(Named::Escape, Modifiers::empty()), "session.interrupt"),
        (named(Named::ArrowLeft, Modifiers::CTRL | Modifiers::ALT), "tile.focus.left"),
        (named(Named::ArrowRight, Modifiers::CTRL | Modifiers::ALT), "tile.focus.right"),
        (named(Named::ArrowUp, Modifiers::CTRL | Modifiers::ALT), "tile.focus.up"),
        (named(Named::ArrowDown, Modifiers::CTRL | Modifiers::ALT), "tile.focus.down"),
        (char("l", Modifiers::CTRL | Modifiers::SHIFT), "layout.lock.toggle"),
    ];
    for (event, id) in table {
        assert_eq!(keymap.resolve(&event).map(CommandId::as_str), Some(id));
        assert!(crate::commands::find(id).is_some(), "{id} has no command");
    }
}

#[test]
fn layout_lock_shortcut_uses_cmd_on_macos() {
    let (keymap, _) = crate::commands::keymap(Platform::MacOs, &[]);
    let char = |c: &str, m| key_event(Key::Character(c.into()), m);
    assert_eq!(keymap.resolve(&char("l", Modifiers::LOGO | Modifiers::SHIFT)).map(CommandId::as_str), Some("layout.lock.toggle"));
    assert!(keymap.resolve(&char("l", Modifiers::CTRL | Modifiers::SHIFT)).is_none(), "Ctrl+Shift+L is not bound on macOS");
}

#[test]
fn commands_slash_names_and_windows_route() {
    // Usage resolves the OMP executable by harness ID; keep it off the host PATH.
    let mut test = TestApp::test(omgui_harness::omp::HARNESS);
    for id in ["panel.toggle", "tab.files", "theme.dark", "session.goto.x"] {
        test.app.shell.notice = None;
        test.command(id);
        assert!(!test.notice().starts_with("Unknown command") || id == "session.goto.x", "{id}: {}", test.notice());
    }
    assert_eq!(test.notice(), "Unknown command session.goto.x");
    test.command("nobody.here");
    assert_eq!(test.notice(), "Unknown command nobody.here");
    for (text, id) in [("/new", Some("session.new")), ("/model a/b", Some("sessions.model")), ("/nope", None)] {
        assert_eq!(omgui_ui_core::commands::find_slash(&test.app, text).map(|(c, _)| c.id), id, "{text}");
    }
    let cases = [
        (omgui_ui_core::shell::windows::Msg::OpenSettings(SettingsTab::General), Some(Overlay::Settings(SettingsTab::General))),
        (omgui_ui_core::shell::windows::Msg::OpenUsage, Some(Overlay::Usage)),
        (omgui_ui_core::shell::windows::Msg::CloseOverlay, None),
    ];
    for (msg, overlay) in cases {
        test.send(Message::Shell(omgui_ui_core::shell::Msg::Window(msg)));
        assert_eq!(test.app.shell.windows.overlay, overlay);
    }
    test.send(Message::Shell(omgui_ui_core::shell::Msg::Sidebar(omgui_ui_core::shell::sidebar::Msg::OpenPeers)));
    assert_eq!(test.app.shell.windows.overlay, Some(Overlay::Settings(SettingsTab::Peers)));
    test.key(Key::Named(Named::Escape), Modifiers::empty());
    assert_eq!(test.app.shell.windows.overlay, None, "Esc closes the window");
    test.send(Message::Shell(omgui_ui_core::shell::Msg::Sidebar(omgui_ui_core::shell::sidebar::Msg::Delete("peer:node/session".into()))));
    assert!(test.notice().starts_with("A peer's session is deleted on its own node"));
}

#[test]
fn btw_runs_immediately_instead_of_queueing_back_a_busy_turn() {
    let capabilities = omgui_contracts::harness::Capabilities::builder().features(&[omgui_contracts::harness::Feature::SessionExtras]).build();
    let runtime = tokio::runtime::Builder::new_current_thread().enable_all().build().expect("a runtime");
    let mut test = TestApp::open(Arc::new(runtime), ScriptedAdapter::new("omp").capabilities(capabilities), "testhost", tempfile::tempdir().expect("a temp dir"), Arc::new(NoBrowser));
    test.prompt("ask");
    test.until("the turn waits", |app| app.sessions().active().is_some_and(omgui_ui_session::sessions::Session::busy));
    test.type_text("/btw why");
    test.send(Message::from(chat::Msg::Composer(test.app.sessions().active.clone(), composer::Message::Submit)));
    assert!(test.notice().contains("side questions"), "the command ran instead of queueing: {}", test.notice());
    assert!(omgui_ui_core::shell::tiles::shown_ids(&test.app).iter().any(|id| id == "btw"), "the tile opened");
    assert_eq!(test.composer(), "");
}

#[test]
fn prompt_round_trip_renders_the_reply() {
    let mut test = TestApp::test("omp");
    test.session("hi");
    assert_eq!(test.harness.seen().prompts, ["hi"]);
    let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), Size::new(1280.0, 800.0), shell::view(&test.app));
    assert!(ui.find("ok").is_ok(), "the transcript shows the reply");
}

#[test]
fn composer_attachment_picker_routes_rendered_clicks() {
    fn render(app: &App) -> iced_test::Simulator<'_, Message> {
        iced_test::Simulator::with_size(iced::Settings::default(), Size::new(1280.0, 800.0), shell::view(app))
    }

    fn open(test: &mut TestApp) {
        let mut ui = render(&test.app);
        assert!(ui.find("Upload File").is_err());
        ui.click(iced::widget::Id::new("composer.attach")).expect("the attachment button");
        let messages: Vec<_> = ui.into_messages().collect();
        for message in messages { test.send(message); }
    }

    let mut test = TestApp::test("omp");
    test.session("hi");
    test.type_text("review");
    open(&mut test);
    let mut ui = render(&test.app);
    let mention = ui.find("@ mention").unwrap().bounds();
    let upload = ui.find("Upload File").unwrap().bounds();
    assert!(mention.y + mention.height <= upload.y);
    ui.click("@ mention").unwrap();
    let messages: Vec<_> = ui.into_messages().collect();
    for message in messages { test.send(message); }
    assert_eq!(test.composer(), "review @");
    assert!(test.app.shell.picker.is_none());

    open(&mut test);
    let mut ui = render(&test.app);
    ui.click("Upload File").unwrap();
    let mut messages = ui.into_messages();
    assert!(messages.any(|message| matches!(message, Message::Shell(omgui_ui_core::shell::Msg::Picked(action))
        if matches!(action.feature::<chat::Msg>(), Some(chat::Msg::Composer(key, composer::Message::UploadFile)) if key == &test.app.sessions().active))));
}

fn predicting_test() -> TestApp {
    let capabilities = omgui_contracts::harness::Capabilities::builder().features(&[omgui_contracts::harness::Feature::SessionExtras]).build();
    let harness = ScriptedAdapter::new("predictive").capabilities(capabilities).predict(" there");
    let runtime = tokio::runtime::Builder::new_current_thread().enable_all().build().expect("a runtime");
    TestApp::open(Arc::new(runtime), harness, "testhost", tempfile::tempdir().expect("a temp dir"), Arc::new(NoBrowser))
}

#[test]
fn ghost_text_is_never_sent_and_tab_accepts_it() {
    let mut test = predicting_test();
    test.session("hi");
    let key = test.app.sessions().active.clone();
    test.type_text("hello");
    assert_eq!(test.composer(), "hello", "the prediction is painted, not part of the draft");
    test.send(Message::from(chat::Msg::Composer(key.clone(), composer::Message::Submit)));
    assert_eq!(test.harness.seen().prompts, ["hi", "hello"], "Submit never sends the ghost");
    test.type_text("well");
    assert_eq!(test.composer(), "well");
    test.send(Message::from(chat::Msg::Composer(key, composer::Message::GhostAccept)));
    assert_eq!(test.composer(), "well there", "Tab turns the ghost into text");
}

#[test]
fn sessions_keep_their_drafts_interrupt_and_survive_a_restart() {
    let mut test = TestApp::test("fake");
    let first = test.session("hello");
    assert_eq!(test.harness.seen().prompts, ["hello"]);
    test.prompt("ask");
    test.until("the approval waits", |app| app.sessions().active().and_then(|s| omgui_ui_session::sessions::turn_status(&s.dom)) == Some("Waiting"));
    test.prompt("queued");
    test.type_text("typed");

    test.command("session.new");
    test.until("the new session is active", |app| app.sessions().active.as_ref().is_some_and(|id| id.as_str() != first));
    let second = test.active().unwrap().to_owned();
    assert_eq!(test.composer(), "", "a new session starts empty");
    test.type_text("second");
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(first.clone())));
    assert_eq!(test.composer(), "typed", "the queue remains separate in the first session");
    test.key(Key::Named(Named::Escape), Modifiers::empty());
    test.key(Key::Named(Named::Escape), Modifiers::empty());
    assert_eq!(test.harness.seen().interrupts, 1, "Esc interrupts the harness");
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(second.clone())));
    assert_eq!(test.composer(), "second");
    let delete = omgui_ui_session::sessions::delete(&mut test.app, &second);
    test.run(delete);
    assert!(chat::draft_text(&test.app, Some(&omgui_bus::SessionId::from(second.clone()))).is_empty(), "a deleted session's draft is dropped");

    let test = test.reopen();
    let recents: Vec<_> = shell::sidebar::recents(&test.app).iter().map(|s| s.id.clone()).collect();
    assert!(recents.contains(&first), "Recents reload the session: {recents:?} {}", test.notice());
    assert!(!omgui_ui_session::sessions::busy(&test.app, Some(&omgui_bus::SessionId::from(first.as_str()))), "disk recents are never marked running");
}

#[test]
fn prompts_queued_during_center_start_are_sent_in_order() {
    let mut test = TestApp::test("fake");
    test.type_text("first");
    let submit = Message::from(chat::Msg::Composer(None, composer::Message::Submit));
    let start = test.app.update(submit.clone());
    test.type_text("second");
    test.send(submit);
    test.run(start);
    test.until("both prompts finish", |app| app.sessions().active().is_some_and(|session| {
        session.dom.iter().filter(|node| node.kind == omgui_core::ElementKind::Turn && !node.is_open_turn()).count() == 2
    }));
    assert_eq!(test.harness.seen().prompts, ["first", "second"]);
}

#[test]
fn switching_away_from_a_resuming_session_preserves_its_queue_and_selection() {
    let mut test = TestApp::test("fake");
    let first = test.session("first");
    let second = test.session("second");
    let mut test = test.reopen();
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(first.clone())));
    let key = test.app.sessions().active.clone();
    test.type_text("resume");
    let submit = Message::from(chat::Msg::Composer(key, composer::Message::Submit));
    let resume = test.app.update(submit.clone());
    test.type_text("queued");
    test.send(submit);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(second.clone())));
    assert_eq!(test.active(), Some(second.as_str()));
    assert!(!omgui_ui_session::sessions::busy(&test.app, test.app.sessions().active.as_ref()));
    assert!(test.composer().is_empty());
    test.run(resume);
    test.until("queued prompt finishes in the original session", |app| app.sessions().get(&first).is_some_and(|session| {
        session.dom.iter().any(|node| node.text == "queued")
    }));
    assert_eq!(test.active(), Some(second.as_str()));
}

#[test]
fn reopening_a_crashed_session_journals_the_cancelled_turn() {
    use omgui_core::{DomWriter, ElementKind, TurnStatus, attr};
    let mut test = TestApp::test("fake");
    let id = "crashed-session";
    let library = &test.app.services.library;
    let live = library.create(id).unwrap();
    let writer = DomWriter::new(&*live.writer);
    let root = writer.insert(omgui_core::NodeId::DOCUMENT, ElementKind::Session, [
        (attr::ID, omgui_core::Value::from(id)),
        (attr::HARNESS, "fake".into()),
        (attr::NODE, test.app.services.node.key.as_str().into()),
        (attr::CREATED, omgui_util::time::now_ms().into()),
    ], "").unwrap();
    let turn = writer.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Waiting.as_str())], "").unwrap();
    drop(live);
    library.close(id).unwrap();

    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.into())));
    let dom = test.app.services.library.live(id).unwrap().journal.load().unwrap();
    let turn = dom.get(turn).unwrap();
    assert_eq!(turn.str_attr(attr::STATUS), Some(TurnStatus::Cancelled.as_str()));
    assert!(turn.int_attr(attr::ENDED).is_some());
}

fn claude_rewind_fixture(ack: &str) -> TestApp {
    use omgui_harness::claude::HARNESS;

    let mut test = TestApp::test(HARNESS);
    let executable = test.dir.path().join("claude");
    std::fs::create_dir(test.dir.path().join("claude-transcripts")).unwrap();
    let fixture = include_str!("../../../omgui-harness/fixtures/claude/fake-cli.sh").replacen(
        "#!/bin/sh\n",
        &format!("#!/bin/sh\nARGS_FILE=/dev/null\nENV_FILE=/dev/null\nLOG_FILE=\"$(dirname \"$0\")/claude-frames\"\nRECOVERY_TRANSCRIPTS=\"$(dirname \"$0\")/claude-transcripts\"\nREWIND_ACK={ack}\n"),
        1,
    );
    omgui_util::exec::write_executable(&executable, &fixture).unwrap();
    install_claude_fixture(&mut test);
    test
}

pub(crate) fn install_claude_fixture(test: &mut TestApp) {
    use omgui_harness::claude::{ClaudeAdapter, HARNESS};
    let executable = omgui_util::exec::resolve(&test.dir.path().join("claude"));
    test.app.services.harnesses.add_adapter(Arc::new(ClaudeAdapter::with_executable(&executable)), HARNESS, true, None, Some(executable));
}

#[test]
fn queued_slash_waits_for_claudes_submitted_steers_to_finish() {
    let mut test = claude_rewind_fixture("");
    test.prompt("open queue boundary");
    test.until("the opening turn starts", |app| app.sessions().active().is_some_and(|session| session.turn_busy()));
    test.prompt("/rename");
    test.prompt("hold queued command");
    test.until("the opening result arrives", |app| app.sessions().active().is_some_and(|session| {
        sessions::turns(&session.dom).count() == 1 && !session.turn_busy()
    }));
    let rename_notice = "Name the session: /rename <name>";
    assert_ne!(test.notice(), rename_notice);
    assert!(test.app.sessions().active().unwrap().running());

    test.prompt("send during drain one");
    test.prompt("send during drain two");
    test.until("the queued slash runs after the final result", |app| {
        app.shell.notice.as_deref() == Some(rename_notice) && app.sessions().active().is_some_and(|session| {
            sessions::turns(&session.dom).count() == 4 && !session.busy()
        })
    });
}

#[test]
fn file_chip_prompts_wait_in_the_local_queue_while_claude_accepts_steering() {
    let mut test = claude_rewind_fixture("");
    test.prompt("rollback fixture hang");
    test.until("Claude can accept steering", |app| sessions::steerable(app, app.sessions().active.as_ref()));
    let file = test.dir.path().join("notes.txt");
    std::fs::write(&file, "notes").unwrap();
    let drop_file = chat::file_dropped(&mut test.app, file.clone());
    test.run(drop_file);
    test.prompt("read these notes");
    let key = test.app.sessions().active.clone();
    let item = &composer::composer(&mut test.app, &key).unwrap().queue.items[0];
    assert_eq!(item.files, [file]);
    assert_eq!(item.text, "read these notes");
}

#[test]
fn rewinding_a_reopened_claude_session_preserves_the_cancelled_turn_and_restores_the_draft() {
    use omgui_core::{TurnStatus, attr};

    let mut test = claude_rewind_fixture("");
    let id = omgui_bus::SessionId::from(test.session("rollback fixture first"));
    test.prompt("rollback fixture hang");
    test.until("Claude is running", |app| app.sessions().active().is_some_and(|session| session.turn_busy()));
    test.command("session.interrupt");
    test.until("the interrupted turn is settled", |app| app.sessions().active().is_some_and(|session| !session.busy()));
    let target_text = "rollback fixture target";
    test.prompt(target_text);
    test.until("the target turn is settled", |app| app.sessions().active().is_some_and(|session| {
        sessions::turns(&session.dom).count() == 3 && !session.busy()
    }));

    let old = test.app.sessions().active().unwrap();
    let stale = Message::from(sessions::Msg::Feed(id.clone(), old.feed_generation, sessions::Feed::Synced(Arc::new(old.dom.clone()))));
    let close = sessions::close(&mut test.app, id.as_str(), false);
    test.run(close);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    test.type_text("existing unsent input ");
    let session = test.app.sessions().active().unwrap();
    assert!(session.harness.is_none());
    let native = session.dom.root().unwrap().str_attr(attr::NATIVE_ID).unwrap().to_owned();
    let target_turn = sessions::turns(&session.dom).nth(2).unwrap().id;
    let rewind = sessions::rewind(&mut test.app, &id, target_turn);
    assert!(sessions::can_send(&test.app, Some(&id)).is_err());
    test.run(rewind);
    let live = test.app.services.library.live(id.as_str()).unwrap();
    assert_eq!(sessions::turns(&live.journal.load().unwrap()).count(), 2, "native rewind did not commit: {}, {:?}", test.notice(), omgui_session::rewind::recover(&live));
    test.until("the acknowledged rewind reaches the feed", |app| app.sessions().active().is_some_and(|session| {
        sessions::turns(&session.dom).count() == 2
    }));
    test.send(stale);
    assert_eq!(sessions::turns(&test.app.sessions().active().unwrap().dom).count(), 2);
    assert_eq!(test.active(), Some(id.as_str()));
    assert_eq!(test.composer(), format!("{target_text}\n\nexisting unsent input "));

    let persisted = test.app.services.library.live(id.as_str()).unwrap().journal.load().unwrap();
    assert_eq!(persisted.root().unwrap().str_attr(attr::NATIVE_ID), Some(native.as_str()));
    assert!(persisted.get(target_turn).is_none());
    let retained = sessions::turns(&persisted).nth(1).unwrap();
    assert_eq!(retained.str_attr(attr::STATUS), Some(TurnStatus::Cancelled.as_str()));
    assert_eq!(persisted.root().unwrap().str_attr("x-claude-resume-at"), retained.str_attr(attr::ID));

    test.type_text(" edited");
    let edited = test.composer();
    assert!(edited.contains("edited"));
    let saved = omgui_session::rewind::recover(&test.app.services.library.live(id.as_str()).unwrap()).unwrap();
    assert!(matches!(saved, Some(omgui_session::rewind::Recovery::Completed { draft, .. }) if draft == edited));
    drop(live);
    let mut restarted = test.reopen();
    restarted.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    assert_eq!(restarted.active(), Some(id.as_str()), "{}", restarted.notice());
    assert_eq!(restarted.composer(), edited);
}

fn settled_rewind_target(test: &mut TestApp) -> (omgui_bus::SessionId, omgui_core::NodeId) {
    let id = omgui_bus::SessionId::from(test.session("rollback fixture first"));
    test.prompt("rollback fixture target");
    test.until("both turns settle", |app| app.sessions().active().is_some_and(|session| {
        sessions::turns(&session.dom).count() == 2 && !session.busy()
    }));
    let target = sessions::turns(&test.app.sessions().active().unwrap().dom).nth(1).unwrap().id;
    (id, target)
}

#[test]
fn a_rejected_rewind_keeps_the_original_sendable_and_can_fork_with_an_unsent_draft() {
    let mut test = claude_rewind_fixture("declined");
    test.send(Message::from(omgui_ui_session::harness::Msg::Access("plan".into())));
    let (id, target) = settled_rewind_target(&mut test);
    let rewind = sessions::rewind(&mut test.app, &id, target);
    assert!(sessions::can_send(&test.app, Some(&id)).is_err());
    test.run(rewind);
    assert!(sessions::can_send(&test.app, Some(&id)).is_ok());
    assert!(test.app.services.library.load(id.as_str()).unwrap().contains(target));
    assert!(test.composer().is_empty());

    test.prompt("rollback fixture after rejection");
    test.until("the original accepts another prompt", |app| app.sessions().active().is_some_and(|session| {
        sessions::turns(&session.dom).count() == 3 && !session.busy()
    }));
    test.send(Message::from(sessions::Msg::RecoverRewind { session: id.clone(), fork: true }));
    test.until("the verified fork is active", |app| app.sessions().active.as_ref().is_some_and(|active| active != &id));
    assert_eq!(test.composer(), "rollback fixture target");
    let fork = test.app.sessions().active().unwrap();
    assert_eq!(fork.harness.as_ref().unwrap().effective_approval_mode().as_deref(), Some("plan"));
    assert_eq!(sessions::turns(&fork.dom).count(), 1);
    assert!(test.app.services.library.load(id.as_str()).unwrap().contains(target));
}

#[test]
fn a_lost_rewind_reply_preserves_history_across_reopen_and_offers_a_fresh_unsent_draft() {
    let mut test = claude_rewind_fixture("lost");
    let (id, target) = settled_rewind_target(&mut test);
    let rewind = sessions::rewind(&mut test.app, &id, target);
    test.run(rewind);
    assert!(sessions::can_send(&test.app, Some(&id)).is_err());
    let live = test.app.services.library.live(id.as_str()).unwrap();
    assert!(live.journal.load().unwrap().contains(target));

    let close = sessions::close(&mut test.app, id.as_str(), false);
    test.run(close);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    assert!(sessions::can_send(&test.app, Some(&id)).is_err());

    test.send(Message::from(sessions::Msg::RecoverRewind { session: id.clone(), fork: false }));
    test.until("a fresh session starts", |app| app.sessions().active.as_ref().is_some_and(|active| active != &id));
    assert_eq!(test.composer(), "rollback fixture target");
    assert_eq!(sessions::turns(&test.app.sessions().active().unwrap().dom).count(), 0);
    assert!(test.app.services.library.load(id.as_str()).unwrap().contains(target));
    let destination = test.active().unwrap().to_owned();
    drop(live);
    let mut restarted = test.reopen();
    restarted.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(destination.clone())));
    assert_eq!(restarted.active(), Some(destination.as_str()));
    assert_eq!(restarted.composer(), "rollback fixture target");
    install_claude_fixture(&mut restarted);
    restarted.send(Message::from(chat::Msg::Composer(Some(destination.as_str().into()), composer::Message::Submit)));
    restarted.until("the recovered prompt completes in the destination", |app| app.sessions().active().is_some_and(|s| {
        sessions::turns(&s.dom).count() == 1 && !s.busy()
    }));
    assert!(sessions::can_send(&restarted.app, Some(&destination.as_str().into())).is_ok());
    assert_eq!(restarted.composer(), "");
}

#[test]
fn a_child_without_a_live_feed_is_read_only() {
    let mut test = TestApp::test("fake");
    let parent = omgui_bus::SessionId::from(test.session("hello"));
    let child = omgui_bus::SessionId::from(format!("subagent:{parent}:disconnected"));
    let load = omgui_ui_session::sessions::load_child(&mut test.app, &child, &parent, omgui_core::Dom::new());
    test.run(load);
    assert!(omgui_ui_session::sessions::can_send(&test.app, Some(&child)).is_err());
}

#[test]
fn interrupting_an_idle_harness_releases_a_send_that_never_started_a_turn() {
    let mut test = TestApp::test("fake");
    let id = test.session("hello");
    test.app.sessions_mut().get_mut(id.as_str()).expect("the session").sent = true;
    test.command("session.interrupt");
    test.until("the stuck send is released", |app| !omgui_ui_session::sessions::busy(app, Some(&omgui_bus::SessionId::from(id.as_str()))));
}

#[test]
fn outside_config_edits_reach_the_app_and_survive_its_saves() {
    let mut test = TestApp::test("omp");
    let config = test.app.services.config.clone();
    config.edit(|c| (c.pinned.insert("outside".into()), c.project_tabs = true)).unwrap();
    test.send(Message::Shell(omgui_ui_core::shell::Msg::CheckProfile));
    assert!(test.app.shell.sidebar.pins.contains("outside") && test.app.shell.workspace.project_tabs, "the check applies the edit");
    config.edit(|c| c.pinned_projects.insert("outside".into())).unwrap();
    test.send(Message::Shell(omgui_ui_core::shell::Msg::Sidebar(omgui_ui_core::shell::sidebar::Msg::TogglePin("mine".into()))));
    let saved = config.load().unwrap();
    assert!(saved.pinned.contains("mine") && saved.pinned.contains("outside") && saved.pinned_projects.contains("outside"), "{saved:?}");
    assert!(test.app.shell.sidebar.pinned_projects.contains("outside"), "the app's save picks up the edit before it");
}

#[test]
fn delegation_limits_save_together_and_reject_invalid_values() {
    use omgui_ui_core::shell::windows::InteropLimit::{Children, Depth, Live};

    let mut test = TestApp::test("omp");
    let config = test.app.services.config.clone();
    let window = |msg| Message::Shell(omgui_ui_core::shell::Msg::Window(msg));
    test.send(window(omgui_ui_core::shell::windows::Msg::OpenSettings(SettingsTab::Interop)));
    test.send(window(omgui_ui_core::shell::windows::Msg::EditInteropLimit(Depth, "0".into())));
    test.send(window(omgui_ui_core::shell::windows::Msg::EditInteropLimit(Children, "-1".into())));
    test.send(window(omgui_ui_core::shell::windows::Msg::SaveInteropLimits));
    assert_eq!(config.load().unwrap().interop, Default::default());

    config.edit(|config| config.interop.max_live = 16).unwrap();
    test.send(window(omgui_ui_core::shell::windows::Msg::EditInteropLimit(Children, "5".into())));
    test.send(window(omgui_ui_core::shell::windows::Msg::SaveInteropLimits));
    let saved = config.load().unwrap().interop;
    assert_eq!((saved.max_depth, saved.max_children, saved.max_live), (0, 5, 16));

    test.send(window(omgui_ui_core::shell::windows::Msg::EditInteropLimit(Live, "12".into())));
    test.send(window(omgui_ui_core::shell::windows::Msg::CloseOverlay));
    test.send(window(omgui_ui_core::shell::windows::Msg::OpenSettings(SettingsTab::Interop)));
    test.send(window(omgui_ui_core::shell::windows::Msg::SaveInteropLimits));
    assert_eq!(config.load().unwrap().interop, saved);
}

fn stack(tabs: &[&str]) -> Tile {
    Tile::Stack { tabs: tabs.iter().map(|tab| tab.to_string()).collect(), active: 0 }
}

fn split_row(ratio: f32, a: Tile, b: Tile) -> Tile {
    Tile::Split { split: Axis::Row, ratio, a: Box::new(a), b: Box::new(b) }
}

fn tile_message(msg: omgui_ui_core::shell::tiles::Msg) -> Message { Message::Shell(omgui_ui_core::shell::Msg::Tiles(msg)) }
fn detached_window_id(app: &App, tab: &str) -> iced::window::Id {
    app.shell.windows.detached.iter().find_map(|(id, what)| matches!(what, omgui_ui_core::shell::windows::Detached::Tab(t) if t == tab).then_some(*id)).expect("the detached window")
}

#[test]
fn dock_commands_open_tabs_in_the_dock_and_toggle_it() {
    let mut test = TestApp::test("fake");

    // tab.terminal joins the focused dock stack or splits right of chat.
    let with_dock = Layout { main: split_row(0.63, stack(&["diff"]), split_row(0.7, stack(&["chat"]), stack(&["files"]))), ..Layout::default() };
    test.app.shell.tiles = omgui_ui_core::shell::tiles::Tiles::from_layout(&with_dock);
    let (dock, _) = test.app.shell.tiles.find("files").expect("files pane");
    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::Focus(dock)));
    test.command("tab.terminal");
    let (pane, index) = test.app.shell.tiles.find("terminal").expect("tab.terminal opens terminal");
    assert_eq!(pane, dock, "terminal joins the focused dock stack");
    assert_eq!(test.app.shell.tiles.grid.get(pane).unwrap().active, index);
    assert_eq!(test.app.shell.tiles.focus, Some(pane));

    let no_dock = Layout { main: split_row(0.19, stack(&["sidebar"]), stack(&["chat"])), hidden: Vec::new(), windows: Vec::new() };
    test.app.shell.tiles = omgui_ui_core::shell::tiles::Tiles::from_layout(&no_dock);
    assert!(test.app.shell.tiles.dock().is_none(), "there is no dock");
    let (chat, _) = test.app.shell.tiles.find("chat").expect("chat pane");
    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::Focus(chat)));
    test.command("tab.terminal");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).main, split_row(0.19, stack(&["sidebar"]), split_row(0.70, stack(&["chat"]), stack(&["terminal"]))));

    // panel.toggle hides the dock stack and restores it exactly.
    let before = Layout { main: split_row(0.3125, stack(&["files", "diff"]), stack(&["chat"])), ..Layout::default() };
    test.app.shell.tiles = omgui_ui_core::shell::tiles::Tiles::from_layout(&before);
    test.command("panel.toggle");
    let hidden = test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab);
    assert_eq!(hidden.main, stack(&["chat"]));
    assert_eq!(hidden.hidden.len(), 1, "the dock stack is recorded as hidden");
    assert_eq!(hidden.hidden[0].tabs, ["files", "diff"]);
    test.command("panel.toggle");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab), before, "the dock returns to the same side and ratio");
}

#[test]
fn detaching_and_reattaching_a_tab_tracks_its_saved_window_entry() {
    let mut test = TestApp::test("fake");
    assert!(!test.app.shell.windows.is_detached("files"));

    test.send(Message::Shell(omgui_ui_core::shell::Msg::Window(omgui_ui_core::shell::windows::Msg::Detach("files".into()))));
    assert!(test.app.shell.windows.is_detached("files"), "detach records the tab's window");
    assert!(test.app.shell.tiles.contains("files"), "the inline placeholder remains");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).windows.len(), 1);
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).windows[0].tab, "files");

    let id = detached_window_id(&test.app, "files");
    test.send(Message::Window(id, iced::window::Event::Resized(Size::new(900.0, 700.0))));
    let layout = test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab);
    assert_eq!((layout.windows[0].width, layout.windows[0].height), (900.0, 700.0));
    test.flush_profile();
    let mut test = test.reopen();
    let id = detached_window_id(&test.app, "files");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).windows, layout.windows);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::Window(omgui_ui_core::shell::windows::Msg::Reattach(id))));
    assert!(!test.app.shell.windows.is_detached("files"), "reattach forgets the window");
    assert!(test.app.shell.tiles.contains("files"), "the tab is visible again");
    assert!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).windows.is_empty());
}

#[test]
fn ctrl_alt_arrows_focus_adjacent_panes() {
    let mut test = TestApp::test("fake");
    let (chat, _) = test.app.shell.tiles.find("chat").expect("chat pane");
    let (dock, _) = test.app.shell.tiles.find("files").expect("dock pane");

    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::Focus(chat)));
    test.key(Key::Named(Named::ArrowRight), Modifiers::CTRL | Modifiers::ALT);
    assert_eq!(test.app.shell.tiles.focus, Some(dock), "Ctrl+Alt+Right focuses the pane right of chat");

    test.key(Key::Named(Named::ArrowLeft), Modifiers::CTRL | Modifiers::ALT);
    assert_eq!(test.app.shell.tiles.focus, Some(chat), "Ctrl+Alt+Left focuses the pane left of the dock");
}

#[test]
fn screens_route_to_tiles_or_detached_windows() {
    let mut test = TestApp::test("fake");
    // An inactive screen tile is selected without the chat fallback.
    let layout = Layout { main: split_row(0.19, stack(&["sidebar"]), stack(&["chat", "screen.projects"])), ..Layout::default() };
    test.app.shell.tiles = omgui_ui_core::shell::tiles::Tiles::from_layout(&layout);
    let (pane, _) = test.app.shell.tiles.find("screen.projects").expect("the screen tile");
    assert_eq!(test.app.shell.tiles.grid.get(pane).unwrap().active, 0, "the screen starts inactive");
    let task = shell::show_screen(&mut test.app, "projects");
    test.run(task);
    assert_eq!(test.app.shell.tiles.grid.get(pane).unwrap().active, 1, "the screen tile is selected");
    assert_eq!(test.app.shell.tiles.focus, Some(pane), "its pane is focused");
    assert!(test.app.shell.screen.is_none(), "no chat fallback while the tile exists");

    // A detached screen shows only while its window is focused; closing it
    // dismisses the window without reattaching.
    test.app.shell.tiles.open("screen.projects", true);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::Window(omgui_ui_core::shell::windows::Msg::Detach("screen.projects".into()))));
    assert!(!omgui_ui_core::shell::screen_is(&test.app, "projects"), "a detached screen is inert until its window is focused");
    let id = detached_window_id(&test.app, "screen.projects");
    test.send(Message::Window(id, iced::window::Event::Focused));
    assert!(omgui_ui_core::shell::screen_is(&test.app, "projects"), "the detached screen shows while its window is focused");
    test.send(Message::Window(id, iced::window::Event::Unfocused));
    assert!(!omgui_ui_core::shell::screen_is(&test.app, "projects"), "inert once unfocused, even though the inline placeholder remains");
    let task = shell::show_screen(&mut test.app, "projects");
    test.run(task);
    assert!(test.app.shell.screen.is_none(), "and never sets the chat fallback");
    let task = shell::close_screen(&mut test.app, "projects");
    test.run(task);
    assert!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).windows.is_empty());

    // The last remaining tile cannot be closed; only the fallback clears.
    test.app.shell.tiles = omgui_ui_core::shell::tiles::Tiles::from_layout(&Layout { main: stack(&["screen.projects"]), ..Layout::default() });
    let task = shell::close_screen(&mut test.app, "projects");
    test.run(task);
    assert!(test.app.shell.screen.is_none(), "but the fallback is cleared");
}

#[test]
fn detached_unknown_tile_removal_dismisses_without_reattach() {
    fn detach(test: &mut TestApp, layout: &Layout) {
        test.app.shell.tiles = omgui_ui_core::shell::tiles::Tiles::from_layout(layout);
        test.send(Message::Shell(omgui_ui_core::shell::Msg::Window(omgui_ui_core::shell::windows::Msg::Detach("mystery".into()))));
    }
    fn remove(test: &mut TestApp) {
        let id = detached_window_id(&test.app, "mystery");
        let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), Size::new(1280.0, 800.0), windows::view(&test.app, id));
        assert!(ui.find("Unknown tile `mystery`").is_ok(), "the detached window shows the placeholder");
        ui.click("Remove").expect("the placeholder's Remove button");
        for message in ui.into_messages() { test.send(message); }
    }

    // Remove drops the inline placeholder and dismisses the window.
    let mut test = TestApp::test("fake");
    let with_mystery = Layout { main: split_row(0.5, stack(&["chat"]), stack(&["mystery"])), ..Layout::default() };
    detach(&mut test, &with_mystery);
    assert!(test.app.shell.tiles.contains("mystery"), "the unknown tile stays inline");
    remove(&mut test);
    let layout = test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab);
    assert!(!test.app.shell.tiles.contains("mystery"), "the inline placeholder is removed");
    assert!(!test.app.shell.windows.is_detached("mystery"), "the detached window is dismissed");
    assert!(layout.windows.is_empty(), "no window entry remains");
    assert_eq!(layout.main, stack(&["chat"]), "only chat remains in the grid");

    // With no inline placeholder left, Remove just dismisses without reattach.
    detach(&mut test, &with_mystery);
    let (pane, index) = test.app.shell.tiles.find("mystery").expect("inline placeholder");
    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::Close(pane, index)));
    assert!(!test.app.shell.tiles.contains("mystery"), "inline placeholder closed first");
    assert!(test.app.shell.windows.is_detached("mystery"), "the window stays open");
    remove(&mut test);
    assert!(!test.app.shell.windows.is_detached("mystery"), "window dismissed");
    assert!(!test.app.shell.tiles.contains("mystery"), "nothing reattached");
    assert!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).windows.is_empty());

    // Last remaining pane holding only the inline placeholder: removal is disabled.
    detach(&mut test, &Layout { main: stack(&["mystery"]), ..Layout::default() });
    let id = detached_window_id(&test.app, "mystery");
    let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), Size::new(1280.0, 800.0), windows::view(&test.app, id));
    ui.click("Remove").expect("the placeholder still renders");
    assert!(ui.into_messages().next().is_none(), "removal is disabled for the last remaining tile");
    assert!(test.app.shell.tiles.contains("mystery"), "the grid is not emptied");
    assert!(test.app.shell.windows.is_detached("mystery"), "the window is kept");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).main, stack(&["mystery"]));
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).windows.len(), 1);

    // The unknown tab persists in a hidden dock: Remove drops it from the hidden
    // stack without touching the sibling tabs.
    let mut test = TestApp::test("fake");
    let with_sibling = Layout { main: split_row(0.5, stack(&["chat"]), stack(&["mystery", "other"])), ..Layout::default() };
    detach(&mut test, &with_sibling);
    assert!(test.app.shell.tiles.contains("mystery"), "the unknown tile stays inline");
    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::ToggleDock));
    assert!(!test.app.shell.tiles.contains("mystery"), "the dock is hidden");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).main, stack(&["chat"]), "the dock is hidden");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).hidden.len(), 1);
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).windows.len(), 1, "the detached tab has a serialized window before removal");
    remove(&mut test);
    let layout = test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab);
    assert!(!test.app.shell.windows.is_detached("mystery"), "the detached window is dismissed");
    assert!(layout.windows.is_empty(), "no window entry remains");
    assert_eq!(layout.hidden.len(), 1, "the sibling stack stays hidden");
    assert_eq!(layout.hidden[0].tabs, ["other"], "only the unknown tab is dropped from the hidden stack");
    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::ToggleDock));
    let restored = test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab);
    assert!(restored.hidden.is_empty(), "the restored dock is no longer hidden");
    assert_eq!(restored.main, split_row(0.5, stack(&["chat"]), stack(&["other"])), "the sibling returns, the unknown tab stays gone");
    assert!(!test.app.shell.tiles.contains("mystery"), "the unknown tab does not reappear");
}

#[test]
fn appearance_settings_and_user_themes_apply_live_and_persist() {
    let mut test = TestApp::test("appearance_theme");
    let scale = |app: &App| app.shell.appearance.overrides.get("scale.text").and_then(toml::Value::as_float);

    // Primary +/-/0 rescale text immediately.
    test.key(Key::Character("=".into()), Modifiers::CTRL);
    assert_eq!(scale(&test.app), Some(1.1));
    test.key(Key::Character("-".into()), Modifiers::CTRL);
    assert_eq!(scale(&test.app), Some(1.0));
    test.key(Key::Character("0".into()), Modifiers::CTRL);
    assert_eq!(scale(&test.app), None);

    // Profile saves are debounced to the 500 ms poll.
    let store = ProfileStore::new(test.app.services.dirs.data.join("profiles"));
    omgui_ui_profiles::profiles::edit_appearance(&mut test.app, |appearance| {
        appearance.overrides.insert("scale.text".to_owned(), toml::Value::Float(1.1));
    });
    test.send(Message::Shell(omgui_ui_core::shell::Msg::CheckProfile));
    assert_eq!(store.load("default").expect("profile loads").appearance.overrides.get("scale.text"), None);
    test.flush_profile();
    assert_eq!(store.load("default").expect("profile loads").appearance.overrides.get("scale.text").and_then(toml::Value::as_float), Some(1.1));

    // A user theme applies on command and rescans when the poll sees it change.
    let themes = test.app.services.dirs.data.join("themes");
    std::fs::create_dir_all(&themes).expect("themes dir");
    let file = themes.join("moon.toml");
    std::fs::write(&file, "name = \"Moon\"\nbase = \"dark\"\ncolor.accent = \"#ff0000\"\n").expect("theme written");
    let fonts = omgui_ui_core::shell::rescan_themes(&mut test.app);
    test.run(fonts);
    test.command("theme.moon");
    assert_eq!(test.app.shell.theme.palette().primary, iced::color!(0xff0000));
    std::fs::write(&file, concat!(
        "name = \"Moon\"\nbase = \"dark\"\ncolor.accent = \"#00ff00\"\n",
        "line.height.prose = 2.0\ncolor.mention = \"#af55cf\"\nstyle.input.base.bg = \"#124578\"\n",
    )).expect("theme rewritten");
    std::fs::File::options().write(true).open(&file).expect("theme opened")
        .set_times(std::fs::FileTimes::new().set_modified(std::time::SystemTime::now() + Duration::from_secs(60)))
        .expect("theme mtime bumped");
    test.send(Message::Shell(omgui_ui_core::shell::Msg::CheckProfile));
    assert_eq!(test.app.shell.theme.palette().primary, iced::color!(0x00ff00));
    use omgui_ui_kit::{style, theme::{self, ColorRole, LineRole}};
    assert_eq!(theme::line(LineRole::Prose), 2.0);
    assert_eq!(theme::hex_string(theme::tokens().color(ColorRole::Mention)), "#af55cf");
    let input = style::input(&test.app.shell.theme, iced::widget::text_input::Status::Active);
    let editor = style::editor(&test.app.shell.theme, iced::widget::text_editor::Status::Active);
    assert_eq!(input.background, iced::Color::from_rgb8(0x12, 0x45, 0x78).into());
    assert_eq!(editor.background, input.background);

    // Boot reloads the saved theme with no notice.
    test.flush_profile();
    let reopened = test.reopen();
    assert_eq!(reopened.notice(), "");
    assert_eq!(reopened.app.shell.appearance.theme.as_str(), "moon");
    assert_eq!(reopened.app.shell.theme.palette().primary, iced::color!(0x00ff00));
}

fn staged_omp_draft(prompt_reply: &str) -> (TestApp, omgui_bus::SessionId, omgui_harness::testing::FakeProcess) {
    use omgui_harness::omp::{OmpAdapter, OmpAdapterConfig};
    use omgui_harness::testing::{FakeProcess, handshake_v2};

    let mut test = TestApp::test("omp");
    let mut script = handshake_v2();
    let mut reply = |command: &str, data: &str| {
        script.push_str(&format!("< {command} reply\n> {{\"type\":\"response\",\"id\":\"{{{{reply}}}}\",\"command\":\"{command}\",\"success\":true,\"data\":{data}}}\n"));
    };
    for command in ["set_event_filter", "set_subagent_subscription", "set_ask_dialog"] { reply(command, "{}"); }
    reply("get_state", r#"{"sessionId":"native-test","sessionFile":"/tmp/native-test.jsonl","isStreaming":false}"#);
    reply("live_stop", "null");
    reply("prompt", r#"{"agentInvoked":false}"#);
    reply("get_model_picker", r#"{"rows":[]}"#);
    script.push_str("< prompt draft\n");
    script.push_str(prompt_reply);

    let fake = FakeProcess::install(test.dir.path(), &script).unwrap();
    let adapter = Arc::new(OmpAdapter::new(OmpAdapterConfig {
        executable: fake.executable().to_owned(),
        ..OmpAdapterConfig::new(test.app.services.node.key.as_str(), test.dir.path().join("state"))
    }));
    let id = omgui_bus::SessionId::from(sessions::new_session_id());
    let library = Arc::clone(&test.app.services.library);
    let start: sessions::SpawnStart = Arc::new(move |mut config| {
        config.executable = None;
        config.host_tools.clear();
        let (adapter, library) = (adapter.clone(), library.clone());
        Box::pin(async move {
            let live = library.create(&config.session_id).map_err(|error| error.msg)?;
            let running = adapter.start(config, live.writer.clone()).await.map_err(|error| error.msg)?;
            running.send(Prompt { text: "prior turn".into(), ..Prompt::default() }).await.map_err(|error| error.msg)?;
            omgui_session::rewind::stage_draft(&live, "recovered prompt").map_err(|error| error.msg)?;
            Ok(Arc::from(running))
        })
    });
    let spawn = {
        let _entered = test.runtime.enter();
        sessions::spawn(&mut test.app, sessions::Spawn { id: id.clone(), harness: "omp".into(), start, prompt: None, delegated: None })
    };
    test.run(spawn);
    assert_eq!(test.active(), Some(id.as_str()), "{}", test.notice());
    assert_eq!(test.composer(), "recovered prompt");
    let running = test.app.sessions().active().and_then(|session| session.harness.as_ref()).unwrap();
    assert_eq!(running.state(), SessionState::Idle, "{:?}", fake.received());
    (test, id, fake)
}

fn submit_recovered_draft(test: &mut TestApp) -> Task<Message> {
    let _entered = test.runtime.enter();
    let message = Message::from(chat::Msg::Composer(test.app.sessions().active.clone(), composer::Message::Submit));
    let send = test.app.update(message);
    assert!(test.composer().is_empty(), "{}", test.notice());
    send
}

fn edit_draft_during_send(test: &mut TestApp) {
    let _entered = test.runtime.enter();
    let edit = composer::Message::Edit(Action::Edit(Edit::Paste(Arc::new("newer draft".into()))));
    let message = Message::from(chat::Msg::Composer(test.app.sessions().active.clone(), edit));
    // Keep the editor edit but do not ask the fixture for an autocomplete prediction.
    drop(test.app.update(message));
}

fn draft_send_result(test: &TestApp, send: Task<Message>) -> Message {
    test.runtime.block_on(async {
        let mut messages = iced_runtime::task::into_stream(send).expect("a send task");
        tokio::time::timeout(PATIENCE, async {
            while let Some(action) = messages.next().await {
                if let RuntimeAction::Output(message) = action {
                    match message.feature::<sessions::Msg>() {
                        Some(sessions::Msg::DraftSent { .. }) => return message,
                        Some(sessions::Msg::Started { result, .. }) => {
                            panic!("the open harness did not receive the draft: {:?}", result.as_ref().err());
                        }
                        _ => {}
                    }
                }
            }
            panic!("the send task produced no draft delivery result");
        }).await.expect("the send task finished")
    })
}

#[test]
fn rejected_recovered_prompt_and_newer_draft_survive_closing_the_tab() {
    let (mut test, id, fake) = staged_omp_draft(
        r#"> {"type":"response","id":"{{draft}}","command":"prompt","success":false,"error":"Rejected test prompt"}
"#,
    );
    let send = submit_recovered_draft(&mut test);
    edit_draft_during_send(&mut test);
    let completion = draft_send_result(&test, send);
    assert!(matches!(completion.feature::<sessions::Msg>(), Some(sessions::Msg::DraftSent { result: Err(error), .. }) if error.contains("Rejected test prompt")));
    test.send(completion);
    let restored = "recovered prompt\n\nnewer draft";
    assert_eq!(test.composer(), restored);
    assert!(fake.received().iter().any(|frame| frame["message"] == "recovered prompt"));

    let close = sessions::close(&mut test.app, id.as_str(), false);
    test.run(close);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    assert_eq!(test.composer(), restored);
}

#[test]
fn accepted_recovered_prompt_stays_sent_if_desktop_exits_before_processing_the_reply() {
    let (mut test, id, fake) = staged_omp_draft(
        r#"> {"type":"response","id":"{{draft}}","command":"prompt","success":true,"data":{"agentInvoked":false}}
"#,
    );
    let send = submit_recovered_draft(&mut test);
    edit_draft_during_send(&mut test);
    let completion = draft_send_result(&test, send);
    assert!(matches!(completion.feature::<sessions::Msg>(), Some(sessions::Msg::DraftSent { result: Ok(()), .. })));
    assert_eq!(fake.received().iter().filter(|frame| frame["message"] == "recovered prompt").count(), 1);
    drop(completion);

    let mut restarted = test.reopen();
    restarted.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    assert_eq!(restarted.active(), Some(id.as_str()), "{}", restarted.notice());
    assert_eq!(restarted.composer(), "newer draft");
    let dom = restarted.app.services.library.load(id.as_str()).unwrap();
    assert_eq!(dom.iter().filter(|node| node.is_user_message() && node.text == "recovered prompt").count(), 1);
}

#[test]
fn lost_prompt_reply_keeps_uncertain_text_separate_until_the_user_resolves_it() {
    let (mut test, id, fake) = staged_omp_draft("exit 0\n");
    let send = submit_recovered_draft(&mut test);
    edit_draft_during_send(&mut test);
    let completion = draft_send_result(&test, send);
    assert!(matches!(completion.feature::<sessions::Msg>(), Some(sessions::Msg::DraftSent { result: Err(_), .. })));
    assert_eq!(fake.received().iter().filter(|frame| frame["message"] == "recovered prompt").count(), 1);
    drop(completion);

    let mut restarted = test.reopen();
    restarted.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    assert_eq!(restarted.active(), Some(id.as_str()), "{}", restarted.notice());
    assert_eq!(restarted.composer(), "newer draft");
    assert!(sessions::can_send(&restarted.app, Some(&id)).is_err());
    restarted.send(Message::from(sessions::Msg::ResolveDraftDelivery { session: id.clone(), restore: true }));
    assert_eq!(restarted.composer(), "recovered prompt\n\nnewer draft");
    assert!(sessions::can_send(&restarted.app, Some(&id)).is_ok());
    assert_eq!(fake.received().iter().filter(|frame| frame["message"] == "recovered prompt").count(), 1);
}

fn live_claude_draft() -> (TestApp, omgui_bus::SessionId) {
    let mut test = claude_rewind_fixture("");
    let (id, target) = settled_rewind_target(&mut test);
    let rewind = sessions::rewind(&mut test.app, &id, target);
    test.run(rewind);
    assert_eq!(test.composer(), "rollback fixture target", "{}", test.notice());
    (test, id)
}

#[test]
fn claude_recovered_delivery_requires_a_native_receipt_for_this_prompt_and_destination() {
    for evidence in ["replay", "wrong prompt", "wrong session", "wrong session then correct", "lost"] {
        let (mut test, id) = live_claude_draft();
        test.type_text(&format!(" delivery fixture {evidence}"));
        let submitted = test.composer();
        let send = submit_recovered_draft(&mut test);
        edit_draft_during_send(&mut test);
        let completion = draft_send_result(&test, send);
        let accepted = matches!(evidence, "replay" | "wrong session then correct");
        assert!(matches!(completion.feature::<sessions::Msg>(), Some(sessions::Msg::DraftSent { result, .. }) if result.is_ok() == accepted), "{evidence}");
        drop(completion);
        let frames = std::fs::read_to_string(test.dir.path().join("claude-frames")).unwrap();
        assert_eq!(frames.lines().filter(|line| line.contains(&submitted)).count(), 1);
        let mut restarted = test.reopen();
        restarted.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
        assert_eq!(restarted.composer(), "newer draft");
        assert_eq!(sessions::can_send(&restarted.app, Some(&id)).is_ok(), accepted);
        if !accepted {
            restarted.send(Message::from(sessions::Msg::ResolveDraftDelivery { session: id, restore: true }));
            assert_eq!(restarted.composer(), format!("{submitted}\n\nnewer draft"));
        }
    }
}

#[test]
fn recovered_file_drop_and_newer_image_survive_a_local_attachment_rejection_and_restart() {
    use std::io::Write;
    let (mut test, id) = live_claude_draft();
    let pdf = test.dir.path().join("large report.pdf");
    let mut file = std::fs::File::create(&pdf).unwrap();
    file.write_all(b"%PDF-1.7").unwrap();
    file.set_len(20_000_001).unwrap();
    drop(file);
    let png = test.dir.path().join("first.png");
    std::fs::write(&png, b"\x89PNG\r\n\x1a\nimage").unwrap();
    let task = chat::file_dropped(&mut test.app, pdf.clone());
    test.run(task);
    let task = chat::file_dropped(&mut test.app, png.clone());
    test.run(task);
    let submitted = test.composer().trim().to_owned();
    assert!(submitted.contains("[Image #1]") && !submitted.contains("large report.pdf"));
    let send = submit_recovered_draft(&mut test);
    edit_draft_during_send(&mut test);
    let newer = test.dir.path().join("second.png");
    let task = chat::file_dropped(&mut test.app, newer.clone());
    test.run(task);
    let draft = test.composer();
    assert!(draft.contains("newer draft") && draft.contains("[Image #2]"));
    let completion = draft_send_result(&test, send);
    assert!(matches!(completion.feature::<sessions::Msg>(), Some(sessions::Msg::DraftSent { result: Err(error), .. }) if error.contains("20 MB")));
    drop(completion);
    let mut restarted = test.reopen();
    restarted.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    assert!(sessions::can_send(&restarted.app, Some(&id)).is_ok());
    let (text, files) = chat::recovered_editor(&restarted.app, &id).unwrap();
    assert_eq!(text, format!("{submitted}\n\n{draft}"));
    assert_eq!(files.files, [pdf.to_string_lossy()]);
    assert_eq!(files.images.into_iter().collect::<Vec<_>>(), [(1, png), (2, newer)]);

    let key = Some(id.clone());
    restarted.send(composer::own(&key, composer::Message::Edit(Action::SelectAll)));
    restarted.send(composer::own(&key, composer::Message::Edit(Action::Edit(Edit::Delete))));
    let mut restarted = restarted.reopen();
    restarted.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    let (text, files) = chat::recovered_editor(&restarted.app, &id).unwrap();
    assert!(text.is_empty());
    assert_eq!(files.files, [pdf.to_string_lossy()]);
    assert!(sessions::rewind::has_draft(&restarted.app, &id));
}

#[test]
fn startup_retains_a_rewound_first_turn_and_an_unresolved_zero_turn_delivery() {
    use omgui_core::{Dom, Draft, ElementKind, NodeId, PatchSink, Value, attr};
    use omgui_session::rewind as journal;

    let mut test = claude_rewind_fixture("");
    let id = omgui_bus::SessionId::from(test.session("rollback fixture first"));
    let target = sessions::turns(&test.app.sessions().active().unwrap().dom).next().unwrap().id;
    let rewind = sessions::rewind(&mut test.app, &id, target);
    test.run(rewind);
    test.type_text(" edited");
    let text = test.composer();
    assert_eq!(text, "rollback fixture first edited");
    let empty = test.app.services.library.create("empty").unwrap();
    let attrs = [(attr::ID, Value::from("empty")), (attr::HARNESS, "claude-code".into()), (attr::NODE, "testhost".into()), (attr::CREATED, Value::Int(1))];
    empty.writer.commit(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, attrs, "")).unwrap();
    test.app.services.library.close("empty").unwrap();
    drop(empty);

    let mut test = test.reopen();
    assert!(test.app.services.library.open("empty").is_err());
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    assert_eq!(test.composer(), text);
    let live = test.app.services.library.live(id.as_str()).unwrap();
    assert_eq!(sessions::turns(&live.writer.with_dom(Dom::clone)).count(), 0);
    let Some(journal::Recovery::Completed { operation, .. }) = journal::recover(&live).unwrap() else { panic!("missing editor") };
    let attempt = journal::submit_draft(&live, operation, &text).unwrap();
    journal::dispatch_draft(&live, operation, attempt).unwrap();
    drop(live);

    let mut test = test.reopen();
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    assert_eq!(test.active(), Some(id.as_str()));
    assert!(sessions::can_send(&test.app, Some(&id)).is_err());
    assert_eq!(test.composer(), "");
    test.send(Message::from(sessions::Msg::ResolveDraftDelivery { session: id, restore: true }));
    assert_eq!(test.composer(), text);
}

#[test]
fn rewinding_an_image_prompt_preserves_the_original_file_across_recovery_choices_and_restart() {
    for (ack, fork) in [("", false), ("declined", true), ("lost", false)] {
        let mut test = claude_rewind_fixture(ack);
        let source = omgui_bus::SessionId::from(test.session("rollback fixture first"));
        #[cfg(unix)]
        let original_name = {
            use std::os::unix::ffi::OsStrExt;
            std::ffi::OsStr::from_bytes(b"original-\xff.png")
        };
        #[cfg(not(unix))]
        let original_name = std::ffi::OsStr::new("original.png");
        let first = test.dir.path().join(original_name);
        let second = test.dir.path().join("new.png");
        std::fs::write(&first, b"\x89PNG\r\n\x1a\nfirst").unwrap();
        std::fs::write(&second, b"\x89PNG\r\n\x1a\nsecond").unwrap();
        test.type_text("rollback fixture target");
        let drop_image = chat::file_dropped(&mut test.app, first.clone());
        test.run(drop_image);
        let original = test.composer().trim().to_owned();
        test.prompt("");
        assert!(test.composer().is_empty(), "original image send failed: {}", test.notice());
        test.until("the image prompt settles", |app| app.sessions().active().is_some_and(|s| sessions::turns(&s.dom).count() == 2 && !s.busy()));

        let target = sessions::turns(&test.app.sessions().active().unwrap().dom).last().unwrap().id;
        let rewind = sessions::rewind(&mut test.app, &source, target);
        test.run(rewind);
        if !ack.is_empty() {
            test.send(Message::from(sessions::Msg::RecoverRewind { session: source.clone(), fork }));
            test.until("the recovery destination opens", |app| app.sessions().active.as_ref().is_some_and(|id| id != &source));
        }
        assert_eq!(test.composer(), original, "ack={ack}");
        let id = test.app.sessions().active.clone().unwrap();
        let mut test = test.reopen();
        test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
        let drop_image = chat::file_dropped(&mut test.app, second.clone());
        test.run(drop_image);
        let (text, files) = chat::recovered_editor(&test.app, &id).unwrap();
        assert!(text.starts_with(&original) && text.trim_end().ends_with("[Image #2]"), "{text:?}");
        assert_eq!(files.images.into_iter().collect::<Vec<_>>(), [(1, first), (2, second)]);

        install_claude_fixture(&mut test);
        test.prompt("");
        assert!(test.composer().is_empty(), "recovered image send failed: {}", test.notice());
        test.until("the recovered images reach the harness", |app| app.sessions().active().is_some_and(|s| {
            s.dom.iter().any(|n| n.is_user_message() && n.text == text.trim()) && !s.busy()
        }));
        test.until("the recovered image delivery settles", |app| !sessions::rewind::has_draft(app, &id));
        let ordinary = "rollback fixture literal [Image #1] and [Image #2]";
        test.prompt(ordinary);
        test.until("the ordinary prompt settles", |app| app.sessions().active().is_some_and(|s| {
            s.dom.iter().any(|n| n.is_user_message() && n.text == ordinary) && !s.busy()
        }));
        let frames = std::fs::read_to_string(test.dir.path().join("claude-frames")).unwrap();
        let frames: Vec<serde_json::Value> = frames.lines().filter_map(|line| serde_json::from_str(line).ok()).collect();
        let ordinary_content = frames.iter().filter_map(|frame| frame.get("message")?.get("content"))
            .find(|content| content.as_str() == Some(ordinary) || content[0]["text"].as_str() == Some(ordinary)).expect("ordinary prompt");
        if let Some(blocks) = ordinary_content.as_array() { assert_eq!(blocks.len(), 1, "{ordinary_content}"); }
        let sent = frames.iter().filter_map(|f| f["message"]["content"].as_array())
            .find(|blocks| blocks[0]["text"].as_str() == Some(original.as_str())).expect("original multimodal prompt");
        assert_eq!(sent[1]["source"]["data"], "iVBORw0KGgpmaXJzdA==");
        let content = frames.iter().filter_map(|f| f["message"]["content"].as_array())
            .find(|blocks| blocks[0]["text"].as_str() == Some(text.trim())).expect("resubmitted multimodal prompt");
        let data: Vec<_> = content.iter().filter(|block| block["type"] == "image").map(|block| block["source"]["data"].as_str().unwrap()).collect();
        assert_eq!(data, ["iVBORw0KGgpmaXJzdA==", "iVBORw0KGgpzZWNvbmQ="], "ack={ack}");
    }
}

#[test]
fn resolving_an_uncertain_image_delivery_keeps_only_the_chosen_draft_bindings() {
    use omgui_session::rewind as journal;
    for restore in [false, true] {
        let (mut test, id) = live_claude_draft();
        let file = test.dir.path().join("pending.png");
        let drop_image = chat::file_dropped(&mut test.app, file.clone());
        test.run(drop_image);
        let pending = test.dir.path().join("pending.txt");
        std::fs::write(&pending, "pending").unwrap();
        let drop_file = chat::file_dropped(&mut test.app, pending.clone());
        test.run(drop_file);
        let text = test.composer();
        let live = test.app.services.library.live(id.as_str()).unwrap();
        let Some(journal::Recovery::Completed { operation, .. }) = journal::recover(&live).unwrap() else { panic!("missing editor") };
        let attempt = journal::submit_draft(&live, operation, text.trim()).unwrap();
        journal::dispatch_draft(&live, operation, attempt).unwrap();
        drop(live);

        let mut test = test.reopen();
        test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
        assert!(test.composer().is_empty());
        assert!(chat::recovered_editor(&test.app, &id).unwrap().1.files.is_empty());
        test.send(Message::from(sessions::Msg::ResolveDraftDelivery { session: id.clone(), restore }));
        if restore {
            assert_eq!(chat::recovered_editor(&test.app, &id).unwrap().1.images, [(1, file)].into());
            assert_eq!(chat::recovered_editor(&test.app, &id).unwrap().1.files, [pending.to_string_lossy()]);
        } else {
            test.type_text("literal [Image #1]");
            assert!(chat::recovered_editor(&test.app, &id).unwrap().1.images.is_empty());
            assert!(chat::recovered_editor(&test.app, &id).unwrap().1.files.is_empty());
        }
    }
}

#[test]
fn legacy_rewind_tokens_do_not_claim_the_next_dropped_image() {
    let mut test = claude_rewind_fixture("");
    let id = omgui_bus::SessionId::from(test.session("rollback fixture first [Image #1]"));
    let target = sessions::turns(&test.app.sessions().active().unwrap().dom).next().unwrap().id;
    let rewind = sessions::rewind(&mut test.app, &id, target);
    test.run(rewind);
    let mut test = test.reopen();
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    let file = test.dir.path().join("only-new.png");
    let drop_image = chat::file_dropped(&mut test.app, file.clone());
    test.run(drop_image);
    let (text, files) = chat::recovered_editor(&test.app, &id).unwrap();
    assert!(text.contains("[Image #1]") && text.contains("[Image #2]"), "{text:?}");
    assert_eq!(files.images.into_iter().collect::<Vec<_>>(), [(2, file)]);
}

#[test]
fn redoing_an_empty_recovered_editor_persists_the_text_and_image_across_reopen() {
    let mut test = claude_rewind_fixture("");
    let id = omgui_bus::SessionId::from(test.session("rollback fixture first"));
    let saved = test.dir.path().join("redone.png");
    std::fs::write(&saved, b"\x89PNG\r\n\x1a\nfixture").unwrap();
    test.type_text("rollback fixture target");
    let drop = chat::file_dropped(&mut test.app, saved.clone());
    test.run(drop);
    test.prompt("");
    test.until("image prompt settles", |app| app.sessions().active().is_some_and(|s| sessions::turns(&s.dom).count() == 2 && !s.busy()));
    let target = sessions::turns(&test.app.sessions().active().unwrap().dom).last().unwrap().id;
    let rewind = sessions::rewind(&mut test.app, &id, target);
    test.run(rewind);
    let text = test.composer();
    let ui = |msg| Message::from(chat::Msg::Composer(Some(id.clone()), msg));
    test.send(ui(composer::Message::Undo));
    assert!(test.composer().is_empty());
    {
        let live = test.app.services.library.live(id.as_str()).unwrap();
        let remaining = live.writer.with_dom(|dom| sessions::turns(dom).next().unwrap().id);
        let revision = live.writer.seq();
        test.send(Message::from(chat::Msg::Transcript(Some(id.clone()), chat::transcript::Message::Rewind(remaining))));
        assert_eq!(live.writer.seq(), revision, "a second rewind changed the live draft journal");
        assert!(test.notice().contains("previous rewind draft"), "{}", test.notice());
    }

    test.send(ui(composer::Message::Redo));
    assert_eq!(test.composer(), text);
    test.type_text(" edited");
    let text = test.composer();
    let mut test = test.reopen();
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    let (restored, files) = chat::recovered_editor(&test.app, &id).unwrap();
    assert_eq!(restored, text);
    assert_eq!(files.images.into_values().collect::<Vec<_>>(), [saved]);

    install_claude_fixture(&mut test);
    test.prompt("");
    test.until("the redone image prompt settles", |app| app.sessions().active().is_some_and(|s| {
        s.dom.iter().any(|n| n.is_user_message() && n.text == text.trim()) && !s.busy()
    }));
    let frames = std::fs::read_to_string(test.dir.path().join("claude-frames")).unwrap();
    let frame = frames.lines().filter_map(|line| serde_json::from_str::<serde_json::Value>(line).ok())
        .find(|frame| frame["message"]["content"][0]["text"].as_str() == Some(text.trim())).expect("redone multimodal prompt");
    assert_eq!(frame["message"]["content"][1]["source"]["data"], "iVBORw0KGgpmaXh0dXJl");
}

#[test]
fn undo_and_redo_after_rewind_keep_the_unsent_and_submitted_images_distinct() {
    let mut test = claude_rewind_fixture("");
    let source = omgui_bus::SessionId::from(test.session("rollback fixture first"));
    let saved = test.dir.path().join("sent.png");
    let edited = test.dir.path().join("unsent.png");
    for path in [&saved, &edited] {
        std::fs::write(path, b"\x89PNG\r\n\x1a\nfixture").unwrap();
    }
    test.type_text("rollback fixture target");
    let drop_image = chat::file_dropped(&mut test.app, saved.clone());
    test.run(drop_image);
    test.prompt("");
    test.until("image prompt settles", |app| app.sessions().active().is_some_and(|s| sessions::turns(&s.dom).count() == 2 && !s.busy()));
    let target = sessions::turns(&test.app.sessions().active().unwrap().dom).last().unwrap().id;
    test.type_text("unsent");
    let drop_image = chat::file_dropped(&mut test.app, edited.clone());
    test.run(drop_image);
    let ui = |msg| Message::from(chat::Msg::Composer(Some(source.clone()), msg));
    test.send(ui(composer::Message::RemoveImage(1)));
    assert!(!test.composer().contains("[Image #1]"));
    let rewind = sessions::rewind(&mut test.app, &source, target);
    test.run(rewind);
    assert!(test.composer().contains("rollback fixture target"));
    let merged = test.composer();
    test.send(ui(composer::Message::Undo));
    let removed = test.composer();
    test.send(ui(composer::Message::Undo));
    let (text, files) = chat::recovered_editor(&test.app, &source).unwrap();
    assert!(text.starts_with("unsent") && text.contains("[Image #"));
    assert_eq!(files.images.into_values().collect::<Vec<_>>(), [edited], "restored editor {text:?}");
    test.send(ui(composer::Message::Redo));
    assert_eq!(test.composer(), removed);
    test.send(ui(composer::Message::Redo));
    let (text, files) = chat::recovered_editor(&test.app, &source).unwrap();
    assert_eq!(text, merged);
    assert_eq!(files.images.into_values().collect::<Vec<_>>(), [saved]);
}

#[test]
fn access_picker_follows_native_policy_leaves_plan_and_isolates_other_adapters() {
    use omgui_ui_session::harness::{Msg, access_options};
    use omgui_harness::claude::HARNESS;

    let mut test = TestApp::test(HARNESS);
    let script = include_str!("../../../omgui-harness/fixtures/claude/fake-cli.sh").replacen("#!/bin/sh",
        r#"#!/bin/sh
ARGS_FILE="$0.args"
LOG_FILE="$0.stdin"
FAKE_CLAUDE_POLICY_SOURCE=policySettings"#, 1);
    omgui_util::exec::write_executable(&test.dir.path().join("claude"), script).unwrap();
    install_claude_fixture(&mut test);
    let omp = ScriptedAdapter::new("omp");
    test.app.services.harnesses.add_adapter(Arc::new(omp.clone()), "OMP", true, None, Some(test.dir.path().join("no-omp")));

    test.send(Message::from(Msg::Access("auto".into())));
    let id = test.session("rollback fixture first");
    assert_eq!(access_options(&test.app).1, "default");
    let mut retiring = Vec::with_capacity(2);
    let mut pick_and_resume = |test: &mut TestApp, mode: &str, turns: usize| {
        // The picker detaches the binding immediately. Like Iced, let the old
        // child use its shutdown grace while the resumed turn proceeds.
        let stream = {
            let _entered = test.runtime.enter();
            iced_runtime::task::into_stream(test.app.update(Message::from(Msg::Access(mode.into())))).expect("the old binding is retiring")
        };
        retiring.push(test.runtime.spawn(stream.collect::<Vec<_>>()));
        test.prompt("rollback fixture next");
        test.until("the resumed prompt completed", |app| app.sessions().active().is_some_and(|s|
            s.harness.is_some() && omgui_ui_session::sessions::turns(&s.dom).count() == turns && !s.busy()));
        assert_eq!(access_options(&test.app).1, mode);
    };
    pick_and_resume(&mut test, "plan", 2);
    pick_and_resume(&mut test, "acceptEdits", 3);
    let binding = test.app.sessions().active().unwrap().harness.clone().unwrap();
    test.send(Message::from(Msg::Pick("omp".into())));
    assert_eq!(access_options(&test.app).1, "always-ask");
    assert_eq!(omp.seen().configs.len(), 1);
    assert_eq!(omp.seen().configs[0].approval_mode, None);
    test.send(Message::from(Msg::Access("write".into())));
    let claude = test.app.sessions().get(&id).unwrap();
    assert!(Arc::ptr_eq(claude.harness.as_ref().unwrap(), &binding));
    assert!(!claude.restart_for_access);
    let settings = test.app.services.config.load().unwrap();
    assert_eq!(settings.harness.approval_modes[HARNESS].mode, "acceptEdits");
    assert_eq!(settings.harness.approval_modes["omp"].mode, "write");
    test.runtime.block_on(binding.shutdown()).unwrap();
    for release in retiring {
        for action in test.runtime.block_on(release).expect("the old binding shut down") {
            if let RuntimeAction::Output(message) = action { test.send(message) }
        }
    }
}

#[test]
fn desktop_fork_inherits_plan_and_reopened_picker_can_reselect_it_after_exit() {
    use omgui_ui_session::harness::{Msg, access_options};
    use omgui_core::{DomWriter, SessionMode, attr};

    let mut test = claude_rewind_fixture("");
    test.send(Message::from(Msg::Access("plan".into())));
    let source = test.session("rollback fixture first");
    let session = test.app.sessions().active().unwrap();
    let writer = session.writer.clone().unwrap();
    let root = session.dom.root().unwrap().id;
    DomWriter::new(writer.as_ref()).set(root, attr::MODE, SessionMode::Normal).unwrap();
    drop(writer);
    test.command("sessions.fork");
    assert_ne!(test.active(), Some(source.as_str()), "{}", test.notice());
    assert_eq!(test.app.sessions().active().unwrap().harness.as_ref().unwrap().effective_approval_mode().as_deref(), Some("plan"));

    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(source.clone())));
    test.command("composer.mode.normal");
    assert_eq!(access_options(&test.app).1, "default");
    let source_session = test.app.sessions().active().unwrap();
    DomWriter::new(source_session.writer.as_deref().unwrap()).set(root, attr::MODE, SessionMode::Plan).unwrap();
    let close = sessions::close(&mut test.app, &source, false);
    test.run(close);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(source.clone())));
    test.prompt("rollback fixture resumed normally");
    test.until("the normal mode persists on resume", |app| app.sessions().active().is_some_and(|s|
        s.harness.as_ref().and_then(|h| h.effective_approval_mode()).as_deref() == Some("default") && !s.busy()));
    let close = sessions::close(&mut test.app, &source, false);
    test.run(close);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(source)));
    assert!(test.app.sessions().active().unwrap().harness.is_none());
    assert_eq!(access_options(&test.app).1, "default");
    test.send(Message::from(Msg::Access("plan".into())));
    test.prompt("rollback fixture next");
    test.until("the reopened session runs in Plan", |app| app.sessions().active().is_some_and(|s|
        s.harness.as_ref().and_then(|h| h.effective_approval_mode()).as_deref() == Some("plan") && !s.busy()));
}

#[test]
fn leaving_a_migrated_plan_preference_survives_resume_and_fork() {
    use omgui_ui_session::harness::access_options;
    use omgui_harness::claude::HARNESS;

    let test = claude_rewind_fixture("");
    std::fs::write(test.app.services.config.path(), "version = 1\n[harness]\ndefault = \"claude-code\"\napproval_mode = \"plan\"\n").unwrap();
    let mut test = test.reopen();
    install_claude_fixture(&mut test);
    let preference = &test.app.harness().access[HARNESS];
    assert_eq!(preference.mode, "plan");
    assert!(preference.selection.is_empty());
    let source = test.session("rollback fixture first");
    let native_mode = |app: &App| app.sessions().active().and_then(|s| s.harness.as_ref())?.effective_approval_mode();
    assert_eq!(native_mode(&test.app).as_deref(), Some("plan"));
    test.command("composer.mode.normal");
    assert_eq!(native_mode(&test.app).as_deref(), Some("default"));

    let close = sessions::close(&mut test.app, &source, false);
    test.run(close);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(source.clone())));
    assert_eq!(access_options(&test.app).1, "default");
    test.command("sessions.fork");
    assert_ne!(test.active(), Some(source.as_str()));
    assert_eq!(native_mode(&test.app).as_deref(), Some("default"));
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(source)));
    test.prompt("rollback fixture resumed");
    test.until("the original finishes its resumed turn", |app| app.sessions().active().is_some_and(|s|
        sessions::turns(&s.dom).count() == 2 && !s.busy()));
    assert_eq!(native_mode(&test.app).as_deref(), Some("default"));
}

#[test]
fn claude_app_rename_waits_for_acknowledgement_and_falls_back_for_legacy_cli() {
    use omgui_contracts::harness::SessionConfig;
    use omgui_core::{Dom, Draft, PatchSink, attr};
    use omgui_harness::claude::ClaudeAdapter;

    let mut test = TestApp::test("claude");
    test.session("Initial title");
    let writer = test.app.sessions().active().unwrap().writer.clone().unwrap();
    let root = writer.with_dom(|dom| dom.root().unwrap().id);
    writer.commit(Draft::set(root, attr::NATIVE_ID, "cc-fake")).unwrap();
    writer.commit(Draft::set(root, attr::TITLE, "Initial title")).unwrap();
    let title = || writer.with_dom(|dom| dom.root().unwrap().str_attr(attr::TITLE).unwrap().to_owned());

    let directory = tempfile::tempdir().unwrap();
    let path = directory.path().join("claude");
    omgui_util::exec::write_executable(&path, include_str!("../../../omgui-harness/fixtures/claude/fake-cli.sh")).unwrap();
    let path = omgui_util::exec::resolve(&path);
    let env = [("ARGS_FILE", "args"), ("LOG_FILE", "stdin")].into_iter().map(|(key, file)| {
        (key.to_owned(), directory.path().join(file).to_string_lossy().into_owned())
    }).collect();
    let config = SessionConfig { cwd: directory.path().to_owned(), env, ..Default::default() };
    let dom = writer.with_dom(Dom::clone);
    let session = test.runtime.block_on(async {
        ClaudeAdapter::with_executable(path).resume(config, &dom, Arc::clone(&writer) as Arc<dyn PatchSink>).await.unwrap()
    });
    let session: Arc<dyn HarnessSession> = Arc::from(session);
    test.app.sessions_mut().active_mut().unwrap().harness = Some(Arc::clone(&session));
    let rename = crate::commands::find("sessions.rename").unwrap().0.run;

    let task = rename(&mut test.app, "Rejected title");
    assert_eq!(title(), "Initial title");
    test.run(task);
    assert_eq!(title(), "Initial title");
    assert!(test.notice().contains("rename denied"));

    let task = rename(&mut test.app, "Approved title");
    assert_eq!(title(), "Initial title");
    test.run(task);
    assert_eq!(title(), "Approved title");

    let task = rename(&mut test.app, "Unsupported title");
    assert_eq!(title(), "Approved title");
    test.run(task);
    assert_eq!(title(), "Unsupported title");

    let task = rename(&mut test.app, "Approved title");
    test.run(task);
    assert_eq!(title(), "Approved title");

    test.runtime.block_on(session.shutdown()).unwrap();
    assert_eq!(session.state(), SessionState::Closed);
    test.app.shell.notice = None;
    let task = rename(&mut test.app, "Stopped title");
    test.run(task);
    assert_eq!(title(), "Stopped title");
    assert!(test.app.shell.notice.is_none());
}

#[test]
fn reopening_a_titled_claude_session_does_not_replay_its_title_during_recovery() {
    use omgui_core::{Draft, PatchSink, attr};

    let (test, id) = live_claude_draft();
    let writer = test.app.sessions().active().unwrap().writer.clone().unwrap();
    let root = writer.with_dom(|dom| dom.root().unwrap().id);
    writer.commit(Draft::set(root, attr::TITLE, "Cached title")).unwrap();
    drop(writer);
    let mut test = test.reopen();
    install_claude_fixture(&mut test);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    chat::replace_recovered_draft(&mut test.app, &id, "/rename Recovered title", Default::default());
    sessions::rewind::remember_draft(&mut test.app, &id);
    let send = submit_recovered_draft(&mut test);
    test.run(send);

    // The fixture confirms its destination only after a user turn.
    assert_eq!(test.composer(), "/rename Recovered title");
    let frames = std::fs::read_to_string(test.dir.path().join("claude-frames")).unwrap();
    assert!(!frames.lines().any(|frame| frame.contains("rename_session")), "{frames}");
}

#[test]
fn stopped_claude_title_edits_sync_once_after_destination_confirmation() {
    use omgui_core::attr;
    for latest in ["Latest title", "Unsupported title"] {
        let mut test = claude_rewind_fixture("");
        let id = omgui_bus::SessionId::from(test.session("rollback fixture first"));
        let close = sessions::close(&mut test.app, id.as_str(), false);
        test.run(close);
        test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
        let rename = crate::commands::find("sessions.rename").unwrap().0.run;
        for name in ["Earlier title", latest] {
            let task = rename(&mut test.app, name);
            test.run(task);
        }

        for _ in 0..2 {
            test = test.reopen();
            install_claude_fixture(&mut test);
            test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
            let resume = sessions::resume(&mut test.app, id.clone(), None);
            test.run(resume);
            let frame_log = test.dir.path().join("claude-frames");
            let previous = std::fs::read_to_string(&frame_log).unwrap();
            test.prompt("rollback fixture confirmed destination");
            test.until("the offline rename settles", |app| app.sessions().active().is_some_and(|session| {
                !session.busy() && session.with_journal(|dom| dom.root().unwrap().attr("x-omgui-host-offline-native-title").is_none())
            }));
            let frames = std::fs::read_to_string(&frame_log).unwrap();
            let edits: Vec<_> = frames.lines().filter(|line| line.contains("rename_session")).collect();
            assert_eq!(edits.len(), 1);
            assert!(edits[0].contains(latest));
            if !previous.contains("rename_session") {
                assert!(frames.find("rollback fixture confirmed destination").unwrap() < frames.find("rename_session").unwrap());
            }
            assert_eq!(test.app.sessions().active().unwrap().with_journal(|dom| dom.root().unwrap().str_attr(attr::TITLE).unwrap().to_owned()), latest);
        }
    }
}

#[test]
fn recovered_rename_settles_before_an_access_change_retires_its_binding() {
    let (mut test, id) = live_claude_draft();
    // The acknowledged rename reuses the current title and creates no turn.
    let rename = crate::commands::find("sessions.rename").unwrap().0.run;
    let seed = rename(&mut test.app, "Gated title");
    let gate = test.dir.path().join("claude-frames.allow-rename");
    std::fs::write(&gate, "").unwrap();
    test.run(seed);
    std::fs::remove_file(&gate).unwrap();
    chat::replace_recovered_draft(&mut test.app, &id, "/rename Gated title", Default::default());
    sessions::rewind::remember_draft(&mut test.app, &id);
    let send = submit_recovered_draft(&mut test);
    let mut messages = iced_runtime::task::into_stream(send).unwrap();
    let completion = async move {
        while let Some(action) = messages.next().await {
            if let RuntimeAction::Output(message) = action && matches!(message.feature::<sessions::Msg>(), Some(sessions::Msg::DraftSent { .. })) { return message }
        }
        panic!("the recovered rename must produce a receipt");
    };
    tokio::pin!(completion);
    let frames = test.dir.path().join("claude-frames");
    test.runtime.block_on(async {
        tokio::select! {
            _ = &mut completion => panic!("rename completed before the native acknowledgement"),
            result = tokio::time::timeout(PATIENCE, async {
                while std::fs::read_to_string(&frames).unwrap().lines().filter(|line| line.contains("rename_session") && line.contains("Gated title")).count() < 2 {
                    tokio::time::sleep(Duration::from_millis(5)).await;
                }
            }) => result.unwrap(),
        }
    });
    let dispatched = test.app.sessions().active().unwrap().writer.as_ref().unwrap().seq();
    test.until("the idle journal feed observes the dispatched rename", |app| app.sessions().active().unwrap().dom.seq() >= dispatched);
    test.send(Message::from(omgui_ui_session::harness::Msg::Access("plan".into())));
    assert!(test.app.sessions().active().unwrap().harness.is_some());
    std::fs::write(&gate, "").unwrap();
    let receipt = test.runtime.block_on(completion);
    assert!(matches!(receipt.feature::<sessions::Msg>(), Some(sessions::Msg::DraftSent { result: Ok(()), .. })));
    test.send(receipt);
    let session = test.app.sessions().active().unwrap();
    assert!(session.harness.is_none());
    assert!(!session.busy());
    assert!(test.composer().is_empty());
}

#[test]
fn a_native_title_durably_supersedes_an_offline_edit_even_when_the_reply_is_lost() {
    use omgui_core::attr;
    let mut test = claude_rewind_fixture("");
    let id = omgui_bus::SessionId::from(test.session("rollback fixture first"));
    let close = sessions::close(&mut test.app, id.as_str(), false);
    test.run(close);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    let rename = crate::commands::find("sessions.rename").unwrap().0.run;
    let edit = rename(&mut test.app, "Offline title with lost reply");
    test.run(edit);
    test.prompt("rollback fixture first resume");
    test.until("Claude publishes the newer title and exits before acknowledging", |app| {
        app.sessions().active().is_some_and(|s| s.harness.as_ref().is_some_and(|h| h.state() == SessionState::Closed)
            && s.with_journal(|dom| dom.root().unwrap().str_attr(attr::TITLE) == Some("Newer native title")))
    });

    let mut test = test.reopen();
    install_claude_fixture(&mut test);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::OpenRecent(id.to_string())));
    test.prompt("rollback fixture second resume");
    test.until("the superseded edit is retired", |app| app.sessions().active().is_some_and(|s| {
        !s.busy() && s.with_journal(|dom| dom.root().unwrap().attr("x-omgui-host-offline-native-title").is_none())
    }));
    let frames = std::fs::read_to_string(test.dir.path().join("claude-frames")).unwrap();
    assert_eq!(frames.lines().filter(|line| line.contains("Offline title with lost reply")).count(), 1);
    assert!(test.app.sessions().active().unwrap().with_journal(|dom| dom.root().unwrap().str_attr(attr::TITLE) == Some("Newer native title")));
}

fn layout_lock_mods() -> Modifiers { Platform::current().primary() | Modifiers::SHIFT }

fn toggle_layout_lock(test: &mut TestApp) {
    test.key(Key::Character("l".into()), layout_lock_mods());
}

fn layout_lock_title(app: &App) -> String {
    omgui_ui_core::commands::palette(app).into_iter()
        .find(|row| row.id.as_str() == "layout.lock.toggle")
        .map(|row| row.title)
        .expect("the layout lock command is listed")
}

#[test]
fn layout_lock_shortcut_toggles_persists_and_survives_restart() {
    let mut test = TestApp::test("layout_lock");
    let before = test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab);
    assert!(!test.app.shell.layout_locked, "layouts start unlocked");
    assert_eq!(layout_lock_title(&test.app), "Lock tile layout");

    toggle_layout_lock(&mut test);
    assert!(test.app.shell.layout_locked, "Ctrl/Cmd+Shift+L locks the layout");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab), before, "locking leaves the tiles alone");
    assert_eq!(layout_lock_title(&test.app), "Unlock tile layout");
    let saved = test.app.services.config.load().expect("config loads");
    assert!(saved.layout_locked, "the lock is saved in the config");

    let mut reopened = test.reopen();
    assert!(reopened.app.shell.layout_locked, "the lock survives a restart");
    assert_eq!(layout_lock_title(&reopened.app), "Unlock tile layout");

    toggle_layout_lock(&mut reopened);
    assert!(!reopened.app.shell.layout_locked, "the shortcut unlocks again");
    let saved = reopened.app.services.config.load().expect("config loads");
    assert!(!saved.layout_locked, "unlocked layouts are not persisted as locked");
    let text = std::fs::read_to_string(reopened.app.services.config.path()).expect("config file reads");
    assert!(!text.contains("layout_locked"), "the false lock is omitted from the config file:\n{text}");
}

#[test]
fn switching_profiles_restores_their_layout_and_keeps_the_lock() {
    let mut test = TestApp::test("layout_lock_profiles");
    let store = ProfileStore::new(test.app.services.dirs.data.join("profiles"));
    let work = Profile {
        name: "Work".to_owned(),
        layout: Layout { main: stack(&["chat", "files"]), ..Layout::default() },
        ..Profile::default()
    };
    store.save("work", &work).expect("work profile saved");

    toggle_layout_lock(&mut test);
    assert!(test.app.shell.layout_locked, "the lock is on");

    // The default profile holds an uncommitted custom layout when we switch.
    test.app.shell.tiles = omgui_ui_core::shell::tiles::Tiles::from_layout(&Layout { main: split_row(0.5, stack(&["chat"]), stack(&["files"])), ..Layout::default() });
    test.app.services.config.edit(|c| c.profile = "work".into()).expect("config switched");
    test.send(Message::Shell(omgui_ui_core::shell::Msg::CheckProfile));

    assert_eq!(test.app.profiles().slug, "work", "the configured profile switch is applied");
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab).main, stack(&["chat", "files"]), "the work profile's own layout is restored");
    assert!(test.app.shell.layout_locked, "the global lock preference survives the profile switch");
}

#[test]
fn locked_layout_keeps_navigation_but_refuses_mutations() {
    let mut test = TestApp::test("layout_lock_nav");
    toggle_layout_lock(&mut test);
    let locked = test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab);

    let (chat, _) = test.app.shell.tiles.find("chat").expect("chat pane");
    let (dock, _) = test.app.shell.tiles.find("files").expect("dock pane");
    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::Focus(chat)));
    test.key(Key::Named(Named::ArrowRight), Modifiers::CTRL | Modifiers::ALT);
    assert_eq!(test.app.shell.tiles.focus, Some(dock), "navigating between existing panes still works while locked");

    let (chat, index) = test.app.shell.tiles.find("chat").expect("chat pane");
    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::Close(chat, index)));
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab), locked, "closing a tile is ignored while locked");

    test.send(tile_message(omgui_ui_core::shell::tiles::Msg::Reset));
    assert_eq!(test.app.shell.tiles.to_layout(omgui_ui_core::shell::tiles::is_editor_tab), locked, "resetting is ignored while locked");
}

#[test]
fn failed_harness_switch_and_center_retry_preserve_draft_files() {
    use omgui_ui_session::harness::Msg::Pick;
    use omgui_contracts::harness::DraftAttachments;

    let mut test = TestApp::test("first");
    let other = ScriptedAdapter::new("second");
    test.app.services.harnesses.add_adapter(Arc::new(other.clone()), "Second", true, None, None);
    test.send(Message::from(Pick("first".into())));
    test.until("first session is open", |app| app.sessions().active().is_some_and(|s| s.dom.root().is_some()));
    let image = test.dir.path().join("submitted.png");
    let outside = tempfile::tempdir().unwrap();
    let mention = outside.path().join("notes.md");
    for path in [&image, &mention] {
        let task = chat::file_dropped(&mut test.app, path.clone());
        test.run(task);
    }
    let draft = test.composer();
    // Use an unopened store so the fixture never moves an active journal or lock.
    let services = &mut test.app.services;
    let blocked = test.dir.path().join("blocked-store");
    let store = services.library.store().with_root(&blocked).unwrap();
    std::fs::remove_dir(&blocked).unwrap();
    std::fs::write(&blocked, "block session creation").unwrap();
    let unavailable = omgui_session::library::Library::new(store, services.node.bus_key(), Arc::new(services.peer.authorizer()));
    let library = std::mem::replace(&mut services.library, Arc::new(unavailable));
    test.send(Message::from(Pick("second".into())));
    assert!(test.app.sessions().active.is_none());
    assert_eq!(test.composer(), draft);
    test.prompt("");
    assert_eq!(test.composer().trim(), draft.trim());
    assert!(test.notice().contains("Can't create session"), "{}", test.notice());
    test.app.services.library = library;

    test.command("session.new");
    let unrelated = test.app.sessions().active.clone().unwrap();
    assert!(test.composer().is_empty());
    assert_eq!(chat::draft_text(&test.app, None).trim(), draft.trim());
    let close = sessions::close(&mut test.app, unrelated.as_str(), false);
    test.run(close);
    assert!(test.app.sessions().active.is_none());
    test.send(Message::from(Pick("second".into())));
    let id = test.app.sessions().active.clone().unwrap();
    let (restored, bindings) = chat::recovered_editor(&test.app, &id).unwrap();
    assert_eq!(restored.trim(), draft.trim());
    assert_eq!(bindings.images.get(&1), Some(&image));
    assert_eq!(bindings.files, [mention.to_string_lossy().into_owned()]);
    test.prompt("");
    test.until("retry is recorded", |app| app.sessions().active().is_some_and(|s| sessions::turns(&s.dom).next().is_some_and(|turn| s.dom.children(turn.id).any(|m| m.text == draft.trim()))));
    let dom = &test.app.sessions().active().unwrap().dom;
    let turn = sessions::turns(dom).next().unwrap();
    let message = dom.children(turn.id).find(|m| m.text == draft.trim()).unwrap();
    assert_eq!(DraftAttachments::from_message(message).unwrap(), bindings);
}

#[test]
fn failed_center_launch_merges_submitted_and_queued_images_before_new_input() {
    let mut test = TestApp::test("first");
    let submitted = test.dir.path().join("submitted.png");
    let queued = test.dir.path().join("queued.png");
    let task = chat::file_dropped(&mut test.app, submitted.clone());
    test.run(task);
    let launch = {
        let _entered = test.runtime.enter();
        test.app.update(Message::from(chat::Msg::Composer(None, composer::Message::Submit)))
    };
    assert!(test.app.sessions().starting.is_some());
    let task = chat::file_dropped(&mut test.app, queued.clone());
    test.run(task);
    test.prompt("");
    test.type_text("still editing");
    test.run(launch.map(|message| {
        match message.into_feature::<sessions::Msg>() {
            Ok(sessions::Msg::Started { id, attempt, how, prompt, events, access, result: _ }) => {
                Message::from(sessions::Msg::Started { id, attempt, how, prompt, events, access, result: fail(Errc::Io, "launch failed") })
            }
            Ok(other) => Message::from(other),
            Err(message) => message,
        }
    }));
    assert_eq!(test.composer().split_whitespace().collect::<Vec<_>>().join(" "), "[Image #1] [Image #2] still editing");
    test.prompt("");
    test.until("merged draft sent", |app| app.sessions().active().is_some_and(|s| sessions::turns(&s.dom).next().is_some_and(|turn| s.dom.children(turn.id).any(|m| m.text.contains("still editing")))));
    let dom = &test.app.sessions().active().unwrap().dom;
    let turn = sessions::turns(dom).next().unwrap();
    let message = dom.children(turn.id).find(|m| m.text.contains("still editing")).unwrap();
    let files = omgui_contracts::harness::DraftAttachments::from_message(message).unwrap();
    assert_eq!(files.images.into_iter().collect::<Vec<_>>(), [(1, submitted), (2, queued)]);
}
