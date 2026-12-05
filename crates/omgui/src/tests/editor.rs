//! Full-app tests of the editor (`omgui_ui_surfaces::editor`).

use std::sync::{Arc, Mutex};

use iced::widget::text_editor::Edit;
use omgui_contracts::harness::UrlOpener;
use omgui_util::error::{Errc, Result, fail};

use std::path::{Path, PathBuf};

use iced::widget::text_editor::{Action, Position};

use omgui_ui_core::app::Message;
use omgui_ui_surfaces::editor::*;
use omgui_ui_session::hooks::FileRef;
use crate::app::tests::TestApp;
use crate::shell::tiles;

struct Recorder(Arc<Mutex<Vec<PathBuf>>>);

impl UrlOpener for Recorder {
    fn open_url(&self, _url: &str) -> Result<()> { fail(Errc::Unsupported, "no web opening in tests") }
    fn open_path(&self, path: &Path) -> Result<()> {
        self.0.lock().unwrap().push(path.to_path_buf());
        Ok(())
    }
}

fn file(test: &TestApp, name: &str, text: &str) -> PathBuf {
    let path = test.dir.path().join(name);
    std::fs::write(&path, text).unwrap();
    omgui_util::fs::canonicalize(path).unwrap()
}

fn open(test: &mut TestApp, path: &Path, line: Option<usize>, column: Option<usize>, os: bool) {
    let task = { let _e = test.runtime.enter(); open_ref(&mut test.app, FileRef { path: path.to_owned(), line, column }, os) };
    test.run(task);
}

fn buffer(test: &TestApp, id: &str) -> String {
    match &test.app.editor().docs[id].body { Body::Text { content, .. } => content.text(), _ => panic!("not text") }
}

fn banner(test: &TestApp, id: &str) -> Option<Banner> { test.app.editor().docs[id].banner }
fn send(test: &mut TestApp, msg: Msg) { test.send(Message::from(msg)) }
fn type_x(test: &mut TestApp, id: &str) { send(test, Msg::Edit(id.into(), Action::Edit(Edit::Insert('x')))) }
fn tick(test: &mut TestApp) { test.send(Message::Shell(omgui_ui_core::shell::Msg::CheckProfile)) }
fn tile_close(test: &mut TestApp, id: &str) {
    let (pane, index) = test.app.shell.tiles.find(id).expect("the tab is open");
    test.send(Message::Shell(omgui_ui_core::shell::Msg::Tiles(omgui_ui_core::shell::tiles::Msg::Close(pane, index))));
}

#[test]
fn open_ref_routes_to_editor_surfaces_os_or_notice() {
    let opened = Arc::new(Mutex::new(Vec::new()));
    let mut test = crate::app::tests::TestApp::test_with_opener("fake", Arc::new(Recorder(Arc::clone(&opened))));
    let rs = file(&test, "main.rs", "fn main() {\n    let a = 1;\n}\n");
    let id = tab_id(&rs);
    open(&mut test, &rs, Some(2), Some(5), false);
    assert!(test.app.shell.tiles.holds(&id));
    let Body::Text { content, editable: true } = &test.app.editor().docs[&id].body else { panic!("an editable buffer") };
    assert_eq!(content.cursor().position, Position { line: 1, column: 4 });

    let png = file(&test, "x.png", "not really a png");
    open(&mut test, &png, None, None, false);
    assert!(!test.app.editor().docs.contains_key(&tab_id(&png)));
    assert!(!test.app.shell.tiles.holds(&tab_id(&png)));

    let other = file(&test, "notes.txt", "hi");
    open(&mut test, &other, None, None, true);
    assert_eq!(*opened.lock().unwrap(), vec![other.clone()]);
    assert!(!test.app.editor().docs.contains_key(&tab_id(&other)));
    assert!(!test.app.shell.tiles.holds(&tab_id(&other)));

    let missing = test.dir.path().join("missing.rs");
    open(&mut test, &missing, None, None, false);
    assert!(test.app.shell.notice.as_deref().unwrap_or_default().contains("missing.rs"));
    assert!(!test.app.shell.tiles.holds(&tab_id(&missing)));
    let dir = test.dir.path().to_owned();
    open(&mut test, &dir, None, None, false);
    assert!(test.app.shell.notice.as_deref().unwrap_or_default().contains("not a file"));
    assert_eq!(test.app.editor().docs.len(), 1);
}

#[test]
fn dirty_tabs_ask_before_closing() {
    let mut test = crate::app::tests::TestApp::test("fake");
    let path = file(&test, "a.rs", "abc");
    let id = tab_id(&path);
    open(&mut test, &path, None, None, false);
    type_x(&mut test, &id);
    tile_close(&mut test, &id);
    assert!(test.app.shell.tiles.holds(&id));
    assert_eq!(banner(&test, &id), Some(Banner::Closing));
    send(&mut test, Msg::KeepEditing(id.clone()));
    assert_eq!(banner(&test, &id), None);
    let task = { let _e = test.runtime.enter(); tiles::close_tab(&mut test.app, &id) };
    test.run(task);
    assert!(test.app.shell.tiles.holds(&id));
    assert_eq!(banner(&test, &id), Some(Banner::Closing));
    send(&mut test, Msg::DiscardAndClose(id.clone()));
    assert!(!test.app.shell.tiles.holds(&id) && !test.app.editor().docs.contains_key(&id));
    assert_eq!(std::fs::read_to_string(&path).unwrap(), "abc");

    open(&mut test, &path, None, None, false);
    type_x(&mut test, &id);
    tile_close(&mut test, &id);
    send(&mut test, Msg::SaveAndClose(id.clone()));
    assert!(!test.app.shell.tiles.holds(&id) && !test.app.editor().docs.contains_key(&id));
    assert_eq!(std::fs::read_to_string(&path).unwrap(), "xabc");

    open(&mut test, &path, None, None, false);
    tile_close(&mut test, &id);
    assert!(!test.app.shell.tiles.holds(&id) && !test.app.editor().docs.contains_key(&id));
}

#[test]
fn disk_changes_reload_or_flag_and_saves_write() {
    let mut test = crate::app::tests::TestApp::test("fake");
    let path = file(&test, "a.rs", "one");
    let id = tab_id(&path);
    open(&mut test, &path, None, None, false);
    std::fs::write(&path, "two two").unwrap();
    tick(&mut test);
    assert_eq!(buffer(&test, &id), "two two");

    type_x(&mut test, &id);
    std::fs::write(&path, "three three three").unwrap();
    tick(&mut test);
    assert_eq!(buffer(&test, &id), "xtwo two");
    assert_eq!(banner(&test, &id), Some(Banner::Changed));
    send(&mut test, Msg::Reload(id.clone()));
    assert_eq!(buffer(&test, &id), "three three three");
    assert!(!test.app.editor().docs[&id].dirty && banner(&test, &id).is_none());

    type_x(&mut test, &id);
    send(&mut test, Msg::Save(id.clone()));
    assert_eq!(std::fs::read_to_string(&path).unwrap(), "xthree three three");
    assert!(!test.app.editor().docs[&id].dirty);
    tick(&mut test);
    assert!(banner(&test, &id).is_none(), "our own save is not a disk change");

    std::fs::remove_file(&path).unwrap();
    tick(&mut test);
    assert_eq!(banner(&test, &id), Some(Banner::Gone));

    let big = file(&test, "big.txt", &"a".repeat((EDITABLE_MAX + 1) as usize));
    let big_id = tab_id(&big);
    open(&mut test, &big, None, None, false);
    type_x(&mut test, &big_id);
    assert!(!test.app.editor().docs[&big_id].dirty);
    assert!(matches!(test.app.editor().docs[&big_id].body, Body::Text { editable: false, .. }));
    assert_eq!(buffer(&test, &big_id).len(), (EDITABLE_MAX + 1) as usize);
}

#[test]
fn layout_reset_keeps_only_dirty_buffers() {
    let mut test = crate::app::tests::TestApp::test("fake");
    let dirty = file(&test, "dirty.rs", "d");
    let clean = file(&test, "clean.rs", "c");
    let (dirty_id, clean_id) = (tab_id(&dirty), tab_id(&clean));
    open(&mut test, &dirty, None, None, false);
    open(&mut test, &clean, None, None, false);
    type_x(&mut test, &dirty_id);
    test.send(Message::Shell(omgui_ui_core::shell::Msg::Tiles(omgui_ui_core::shell::tiles::Msg::Reset)));
    assert!(!test.app.shell.tiles.holds(&dirty_id) && !test.app.shell.tiles.holds(&clean_id));
    tick(&mut test);
    assert!(test.app.shell.tiles.holds(&dirty_id));
    assert_eq!(buffer(&test, &dirty_id), "xd");
    assert!(!test.app.shell.tiles.holds(&clean_id) && !test.app.editor().docs.contains_key(&clean_id));
}

#[test]
fn markdown_opens_rendered_toggles_and_follows_relative_links() {
    let mut test = crate::app::tests::TestApp::test("fake");
    let notes = file(&test, "notes.md", "# Notes\n\nSee [main](main.rs).\n");
    let main = file(&test, "main.rs", "fn main() {}\n");
    let id = tab_id(&notes);
    open(&mut test, &notes, None, None, false);
    assert!(test.app.editor().docs[&id].preview.is_some(), "Markdown opens rendered");
    send(&mut test, Msg::Link(id.clone(), "main.rs".into()));
    assert!(test.app.shell.tiles.holds(&tab_id(&main)), "a relative link opens beside the Markdown file");
    send(&mut test, Msg::TogglePreview(id.clone()));
    assert!(test.app.editor().docs[&id].preview.is_none());
    type_x(&mut test, &id);
    send(&mut test, Msg::TogglePreview(id.clone()));
    assert!(test.app.editor().docs[&id].preview.is_some(), "the preview renders the unsaved buffer");
    let other = file(&test, "other.md", "a\nb\n");
    open(&mut test, &other, Some(2), None, false);
    assert!(test.app.editor().docs[&tab_id(&other)].preview.is_none(), "a line reference opens the editor");
    let logo = file(&test, "logo.svg", "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"4\" height=\"4\"/>\n");
    open(&mut test, &logo, None, None, false);
    assert!(matches!(test.app.editor().docs[&tab_id(&logo)].preview, Some(Preview::Svg(_))), "SVG opens rendered");
}

fn open_long_path(test: &mut TestApp) -> PathBuf {
    let directory = ["a-long-directory-name-for-the-editor-layout-test"; 5].join("/");
    std::fs::create_dir_all(test.dir.path().join(&directory)).unwrap();
    let path = file(test, &format!("{directory}/notes.md"), "# Editor layout\n\nThis document must stay visible.");
    open(test, &path, Some(1), None, false);
    path
}

#[test]
fn long_path_keeps_the_editor_visible_in_the_narrow_dock() {
    let mut test = TestApp::test("omp");
    test.session("hi");
    let path = open_long_path(&mut test);
    let size = iced::Size::new(640.0, 480.0);
    let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), size, crate::shell::view(&test.app));
    let id = tab_id(&path);
    let editor_id = iced::widget::Id::from(format!("omgui-{id}"));
    let editor = ui.find(editor_id.clone()).unwrap().bounds();
    assert!(editor.height > 40.0 && editor.y + editor.height <= size.height, "document area must fit inside the viewport: {editor:?}");
    let saved = ui.find("Saved").unwrap().bounds(); // lint:allow
    assert!(saved.x >= editor.x && saved.x + saved.width <= editor.x + editor.width);
    assert!(editor.y - saved.y <= 30.0, "header must stay on one line: {saved:?}, {editor:?}");
    ui.click(editor_id).unwrap();
    ui.typewrite("z");
    let messages: Vec<_> = ui.into_messages().collect();
    for message in messages { test.send(message) }
    assert!(buffer(&test, &id).contains('z'), "typing in the visible editor changes the document");
}
