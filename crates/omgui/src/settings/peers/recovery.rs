mod view;

use std::fs::File;
use std::io::{Read, Write};
use std::path::Path;

use iced::Task;
use iced::widget::text_editor;
use omgui_p2p::{FileTreeView, HistoryHash, HistoryRun, MAX_TREE_FILE_BYTES, Node, NodeId};
use omgui_trust::is_file_tree;

use crate::app::{App, Message};
use crate::kit::dialogs;

use super::own;

type Answer<T> = Result<T, String>;

#[derive(Default)]
pub(super) struct State {
    page: Option<Page>,
    tree_key: String,
    tree_id: String,
    workspace: Option<Workspace>,
    repair: Repair,
    busy: bool,
    status: Option<Answer<String>>,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Page { Workspace, Repair }

#[derive(Clone, Copy, Debug)]
pub enum Field { TreeKey, TreeId, Path, Source, RepairAgent, RepairRun, RepairPin, Replica }

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Target {
    tree: HistoryRun,
    head: HistoryHash,
    path: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Change { Delete, Resolve(Option<HistoryHash>) }

#[derive(Clone, Debug)]
pub enum Msg {
    Show(Page),
    Set(Field, String),
    Create,
    Open,
    Reload,
    Sync,
    Import(Target),
    NewText(Target),
    OpenVersion(Target, HistoryHash),
    ExportVersion(Target, HistoryHash),
    EditText(text_editor::Action),
    SaveText,
    CloseEditor,
    Ask(Target, Change),
    Cancel,
    Confirm(Target, Change),
    RepairHead(HistoryRun, HistoryHash),
    Repair,
    Done(u64, Answer<Completion>),
}

#[derive(Clone, Debug)]
pub enum Completion {
    Cancelled,
    Created(HistoryRun, FileTreeView),
    Updated(FileTreeView, &'static str),
    Opened(Target, HistoryHash, Preview),
    Notice(String),
}

#[derive(Clone, Debug)]
pub enum Preview { Text(String), ExportOnly(usize) }

#[derive(Default)]
struct Repair {
    agent: String,
    run_id: String,
    pin: String,
    replica: String,
}

struct Workspace {
    tree: HistoryRun,
    view: Option<FileTreeView>,
    path: String,
    source: String,
    editor: Option<Editor>,
    confirm: Option<(Target, Change)>,
}

struct Editor {
    target: Target,
    version: Option<HistoryHash>,
    content: EditorContent,
    editable: bool,
    dirty: bool,
}

enum EditorContent { Text(text_editor::Content), ExportOnly(usize) }

impl Workspace {
    fn new(tree: HistoryRun, local: NodeId) -> Self {
        let source = if tree.agent == local { String::new() } else { tree.agent.to_string() };
        Self { tree, view: None, path: String::new(), source, editor: None, confirm: None }
    }

    fn target(&self, path: &str) -> Option<Target> {
        Some(Target { tree: self.tree.clone(), head: self.view.as_ref()?.head, path: path.into() })
    }

    fn current(&self, target: &Target) -> bool {
        self.tree == target.tree && self.view.as_ref().is_some_and(|v| target.head == v.head)
    }

    fn versions(&self, target: &Target) -> &[Option<HistoryHash>] {
        self.view.as_ref().and_then(|view| view.files.iter().find(|file| file.path == target.path))
            .map_or(&[], |file| file.versions.as_slice())
    }

    fn can_edit(&self, target: &Target) -> bool { self.current(target) && self.versions(target).len() <= 1 }
    fn dirty(&self) -> bool { self.editor.as_ref().is_some_and(|editor| editor.dirty) }

    fn can_change(&self, target: &Target, change: &Change) -> bool {
        if !self.current(target) || self.dirty() { return false; }
        let versions = self.versions(target);
        match change {
            Change::Delete => matches!(versions, [Some(_)]),
            Change::Resolve(choice) => versions.len() > 1 && versions.contains(choice),
        }
    }

    fn updated(&mut self, view: FileTreeView) {
        if self.view.as_ref().is_none_or(|old| old.head != view.head) { self.editor = None; }
        self.confirm = None;
        self.view = Some(view);
    }
}

impl State {
    fn fill_repair(&mut self, run: &HistoryRun, pin: HistoryHash) {
        self.page = Some(Page::Repair);
        self.repair = Repair { agent: run.agent.to_string(), run_id: run.run_id.clone(), pin: hex(&pin), replica: String::new() };
        self.status = None;
    }

    fn set(&mut self, field: Field, value: String) {
        match field {
            Field::TreeKey => self.tree_key = value,
            Field::TreeId => self.tree_id = value,
            Field::Path => { if let Some(workspace) = &mut self.workspace { workspace.path = value; } }
            Field::Source => { if let Some(workspace) = &mut self.workspace { workspace.source = value; } }
            Field::RepairAgent => self.repair.agent = value,
            Field::RepairRun => self.repair.run_id = value,
            Field::RepairPin => self.repair.pin = value,
            Field::Replica => self.repair.replica = value,
        }
    }

    fn complete(&mut self, local: NodeId, result: Answer<Completion>) {
        self.busy = false;
        let result = match result {
            Ok(result) => result,
            Err(error) => { self.status = Some(Err(error)); return; }
        };
        let status = match result {
            Completion::Cancelled => None,
            Completion::Created(tree, view) => {
                self.tree_key = tree.agent.to_string();
                self.tree_id.clone_from(&tree.run_id);
                let mut workspace = Workspace::new(tree, local);
                workspace.updated(view);
                self.workspace = Some(workspace);
                Some("Created a file workspace on this node".into())
            }
            Completion::Updated(view, notice) => {
                if let Some(workspace) = &mut self.workspace { workspace.updated(view); }
                Some(notice.into())
            }
            Completion::Opened(target, version, preview) => {
                if let Some(workspace) = &mut self.workspace {
                    let editable = workspace.can_edit(&target);
                    let content = match preview {
                        Preview::Text(text) => EditorContent::Text(text_editor::Content::with_text(&text)),
                        Preview::ExportOnly(size) => EditorContent::ExportOnly(size),
                    };
                    workspace.editor = Some(Editor { target, version: Some(version), content, editable, dirty: false });
                }
                None
            }
            Completion::Notice(text) => Some(text),
        };
        self.status = status.map(Ok);
    }
}

pub(super) fn prepare_repair(app: &mut App, run: &HistoryRun, pin: HistoryHash) -> Task<Message> {
    if app.peers.panel.recovery.busy {
        app.notify("Wait for the current file operation to finish before preparing a repair");
        return Task::none();
    }
    app.peers.panel.recovery.fill_repair(run, pin);
    use crate::shell::windows::{self, Msg, SettingsTab};
    windows::update(app, Msg::OpenSettings(SettingsTab::Peers))
}

pub(super) fn update(app: &mut App, msg: Msg) -> Task<Message> {
    let generation = app.peers.generation;
    let cwd = &app.shell.workspace.cwd;
    let Some(node) = app.services.peer.get() else {
        app.notify("The peer node isn't running");
        return Task::none();
    };
    let state = &mut app.peers.panel.recovery;
    if let Msg::Done(request_generation, result) = msg {
        if generation == request_generation && state.busy {
            let changed = matches!(result, Ok(Completion::Created(..) | Completion::Updated(..)));
            state.complete(node.key(), result);
            if changed { super::sync(app); }
        }
        return Task::none();
    }
    if state.busy { return Task::none(); }
    match msg {
        Msg::Show(page) => {
            state.page = (state.page != Some(page)).then_some(page);
            state.status = None;
            Task::none()
        }
        Msg::Set(field, value) => { state.set(field, value); Task::none() }
        Msg::Create if !state.workspace.as_ref().is_some_and(Workspace::dirty) => perform(state, generation, blocking(move || {
            let tree = node.create_file_tree().map_err(show)?;
            let view = node.read_file_tree(&tree).map_err(show)?;
            Ok(Completion::Created(tree, view))
        })),
        Msg::Open if !state.workspace.as_ref().is_some_and(Workspace::dirty) => {
            let tree = match workspace_id(&state.tree_key, &state.tree_id, node.key()) {
                Ok(tree) => tree,
                Err(error) => return show_error(state, error),
            };
            if !state.workspace.as_ref().is_some_and(|ws| ws.tree == tree) { state.workspace = Some(Workspace::new(tree.clone(), node.key())); }
            state.tree_key = tree.agent.to_string();
            state.tree_id.clone_from(&tree.run_id);
            perform(state, generation, load(node, tree))
        }
        Msg::Repair => {
            let (run, pin, replica) = match state.repair.values(node.key()) {
                Ok(value) => value,
                Err(error) => return show_error(state, error),
            };
            perform(state, generation, async move {
                let result = node.repair_history(&run, pin, &[replica]).await.map_err(show)?;
                Ok(Completion::Notice(format!("Verified pinned copy · {} · replica {replica}", hex(&result.commit))))
            })
        }
        msg => {
            let Some(workspace) = &mut state.workspace else { return Task::none(); };
            match msg {
                Msg::Reload if !workspace.dirty() => {
                    let tree = workspace.tree.clone();
                    perform(state, generation, load(node, tree))
                }
                Msg::Sync if !workspace.dirty() => {
                    let source = match peer(&workspace.source, "Sync source key") {
                        Ok(key) if key != node.key() => key,
                        Ok(_) => return show_error(state, "Choose another node as the sync source"),
                        Err(error) => return show_error(state, error),
                    };
                    let tree = workspace.tree.clone();
                    perform(state, generation, async move { updated(node.sync_file_tree(source, &tree).await, "Synchronized the workspace") })
                }
                Msg::Import(target) if workspace.can_edit(&target) && !workspace.dirty() => {
                    let start = cwd.clone();
                    perform(state, generation, async move {
                        let Some(local) = dialogs::open_file(start, "*").await? else { return Ok(Completion::Cancelled); };
                        blocking(move || {
                            let bytes = import_bytes(&local)?;
                            updated(node.edit_file_tree(&target.tree, target.head, &target.path, Some(&bytes)), "Imported the file")
                        }).await
                    })
                }
                Msg::NewText(target) if workspace.current(&target) && workspace.versions(&target).is_empty() && !workspace.dirty() => {
                    workspace.confirm = None;
                    workspace.editor = Some(Editor { target, version: None, content: EditorContent::Text(text_editor::Content::new()), editable: true, dirty: false });
                    Task::none()
                }
                Msg::OpenVersion(target, version) if workspace.current(&target) && workspace.versions(&target).contains(&Some(version)) && !workspace.dirty() => {
                    perform(state, generation, blocking(move || {
                        let bytes = node.read_file_version(&target.tree, target.head, &target.path, version).map_err(show)?;
                        let size = bytes.len();
                        let preview = if size > 256 * 1024 {
                            Preview::ExportOnly(size)
                        } else {
                            match String::from_utf8(bytes) {
                                Ok(text) if !text.contains('\0') => Preview::Text(text),
                                _ => Preview::ExportOnly(size),
                            }
                        };
                        Ok(Completion::Opened(target, version, preview))
                    }))
                }
                Msg::ExportVersion(target, version) if workspace.current(&target) && workspace.versions(&target).contains(&Some(version)) => {
                    let start = cwd.clone();
                    perform(state, generation, async move {
                        let name = target.path.rsplit('/').next().unwrap_or(&target.path);
                        let Some(local) = dialogs::save_file(start, name).await? else { return Ok(Completion::Cancelled); };
                        blocking(move || {
                            let bytes = node.read_file_version(&target.tree, target.head, &target.path, version).map_err(show)?;
                            write_new(&local, &bytes).map_err(|error| format!("Couldn't export to {}: {error}", local.display()))?;
                            Ok(Completion::Notice(format!("Exported exact version to {}", local.display())))
                        }).await
                    })
                }
                Msg::EditText(action) => {
                    if let Some(editor) = &mut workspace.editor && let EditorContent::Text(content) = &mut editor.content
                        && (editor.editable || !action.is_edit())
                    {
                        if action.is_edit() { editor.dirty = true; workspace.confirm = None; }
                        content.perform(action);
                    }
                    Task::none()
                }
                Msg::SaveText => {
                    let Some(editor) = workspace.editor.as_ref().filter(|e| e.editable && (e.dirty || e.version.is_none()) && workspace.can_edit(&e.target))
                        else { return Task::none(); };
                    let EditorContent::Text(content) = &editor.content else { return Task::none(); };
                    let text = content.text();
                    let target = editor.target.clone();
                    perform(state, generation, blocking(move || {
                        updated(node.edit_file_tree(&target.tree, target.head, &target.path, Some(text.as_bytes())), "Saved the text file")
                    }))
                }
                Msg::CloseEditor => { workspace.editor = None; Task::none() }
                Msg::Ask(target, change) if workspace.can_change(&target, &change) => {
                    workspace.confirm = Some((target, change));
                    Task::none()
                }
                Msg::Cancel => { workspace.confirm = None; Task::none() }
                Msg::Confirm(target, change) if workspace.can_change(&target, &change)
                    && workspace.confirm.as_ref().is_some_and(|(t, c)| *t == target && *c == change) =>
                {
                    workspace.confirm = None;
                    perform(state, generation, blocking(move || match change {
                        Change::Delete => updated(node.edit_file_tree(&target.tree, target.head, &target.path, None), "Deleted the file"),
                        Change::Resolve(choice) => updated(node.resolve_file_conflict(&target.tree, target.head, &target.path, choice), "Resolved the selected conflict"),
                    }))
                }
                Msg::RepairHead(tree, pin) if workspace.tree == tree && workspace.view.as_ref().is_some_and(|view| view.head == pin) => {
                    state.fill_repair(&tree, pin);
                    Task::none()
                }
                _ => Task::none(),
            }
        }
    }
}

impl Repair {
    fn values(&self, local: NodeId) -> Answer<(HistoryRun, HistoryHash, NodeId)> {
        let agent = peer(&self.agent, "Agent key")?;
        let run_id = self.run_id.trim();
        if run_id.is_empty() { return Err("Enter the run or workspace ID".into()); }
        let pin = parse_pin(self.pin.trim()).ok_or("Enter the 64-digit SHA-256 pin")?;
        let replica = peer(&self.replica, "Replica key")?;
        if replica == local { return Err("Choose another node as the repair replica".into()); }
        Ok((HistoryRun { agent, run_id: run_id.into() }, pin, replica))
    }
}

fn workspace_id(authority: &str, id: &str, local: NodeId) -> Answer<HistoryRun> {
    let authority = authority.trim();
    let agent = if authority.is_empty() { local } else { peer(authority, "Tree authority key")? };
    let id = id.trim();
    if !is_file_tree(id) { return Err("Enter a workspace ID: files-v1- followed by 32 lowercase hexadecimal digits".into()); }
    Ok(HistoryRun { agent, run_id: id.into() })
}

fn peer(text: &str, field: &str) -> Answer<NodeId> {
    Node::parse_key(text.trim()).map_err(|error| format!("{field}: {error}"))
}

fn parse_pin(pin: &str) -> Option<HistoryHash> {
    let digits: &[u8; 64] = pin.as_bytes().try_into().ok()?;
    let mut bytes = [0; 32];
    for (byte, pair) in bytes.iter_mut().zip(digits.chunks_exact(2)) {
        *byte = ((pair[0] as char).to_digit(16)? * 16 + (pair[1] as char).to_digit(16)?) as u8;
    }
    Some(bytes)
}

fn hex(pin: &HistoryHash) -> String {
    use std::fmt::Write as _;
    let mut text = String::with_capacity(64);
    for byte in pin { let _ = write!(&mut text, "{byte:02x}"); }
    text
}

fn perform(state: &mut State, generation: u64, future: impl Future<Output = Answer<Completion>> + Send + 'static) -> Task<Message> {
    state.busy = true;
    state.status = None;
    Task::perform(future, move |result| own(super::Msg::Recovery(Msg::Done(generation, result))))
}

fn show_error(state: &mut State, error: impl Into<String>) -> Task<Message> {
    state.status = Some(Err(error.into()));
    Task::none()
}

async fn blocking(work: impl FnOnce() -> Answer<Completion> + Send + 'static) -> Answer<Completion> {
    tokio::task::spawn_blocking(work).await.map_err(show)?
}

async fn load(node: Node, tree: HistoryRun) -> Answer<Completion> {
    blocking(move || updated(node.read_file_tree(&tree), "Opened this node's workspace head")).await
}

fn updated(result: omgui_util::error::Result<FileTreeView>, notice: &'static str) -> Answer<Completion> {
    result.map(|view| Completion::Updated(view, notice)).map_err(show)
}

fn show(error: impl std::fmt::Display) -> String { error.to_string() }

fn import_bytes(path: &Path) -> Answer<Vec<u8>> {
    let read = || -> std::io::Result<Vec<u8>> {
        let metadata = path.metadata()?;
        if !metadata.is_file() || metadata.len() > MAX_TREE_FILE_BYTES as u64 {
            return Err(std::io::Error::other("choose a regular file at most 16 MiB"));
        }
        let mut bytes = Vec::with_capacity(metadata.len() as usize);
        File::open(path)?.take((MAX_TREE_FILE_BYTES + 1) as u64).read_to_end(&mut bytes)?;
        if bytes.len() > MAX_TREE_FILE_BYTES { return Err(std::io::Error::other("file exceeds 16 MiB")); }
        Ok(bytes)
    };
    read().map_err(|error| format!("Couldn't import {}: {error}", path.display()))
}

fn write_new(path: &Path, bytes: &[u8]) -> std::io::Result<()> {
    let mut staged = tempfile::NamedTempFile::new_in(path.parent().unwrap_or(Path::new(".")))?;
    staged.write_all(bytes)?;
    staged.as_file().sync_all()?;
    staged.persist_noclobber(path).map_err(|error| error.error)?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;
    use crate::settings::peers::{self, Msg as PeerMsg};

    #[test]
    fn maestro_recovery_desktop_delete_keeps_the_displayed_head() {
        let mut app = App::test("fake");
        let services = &app.app.services;
        let mut config = omgui_p2p::NodeConfig::new(omgui_p2p::data_dir(&services.dirs.data), "Workspace test", env!("CARGO_PKG_VERSION"));
        config.mdns = false;
        config.tailscale = None;
        let node = Node::open(config, &services.node.identity, services.node.key_source.clone(), Arc::clone(&services.library), Arc::clone(&services.node.grants)).unwrap();
        app.app.services.peer.set(Some(node.clone()));
        app.send(own(PeerMsg::Node(omgui_p2p::NodeEvent::Changed)));
        let click = |app: &App, label| {
            let view = peers::view_tab(app, "peers").unwrap();
            let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), iced::Size::new(1280.0, 1600.0), view);
            ui.click(label).unwrap();
            ui.into_messages().next().unwrap()
        };
        let send = |msg| own(PeerMsg::Recovery(msg));
        app.send(click(&app.app, "File workspaces"));
        app.send(click(&app.app, "Create file workspace"));
        let workspace = app.app.peers.panel.recovery.workspace.as_ref().unwrap();
        let path = "report.txt";
        let (tree, initial) = (workspace.tree.clone(), workspace.view.as_ref().unwrap().head);
        let original = node.edit_file_tree(&tree, initial, path, Some(b"first")).unwrap();
        app.send(send(Msg::Reload));
        app.send(click(&app.app, "Delete file"));
        let newer = node.edit_file_tree(&tree, original.head, path, Some(b"newer")).unwrap();
        app.send(click(&app.app, "Confirm file deletion"));

        // The native confirmation comes from the old view; it must not delete the new head's file.
        let state = &app.app.peers.panel.recovery;
        assert!(matches!(state.status, Some(Err(_))));
        let current = node.read_file_tree(&tree).unwrap();
        assert_eq!(current.head, newer.head);
        let hash = current.files.iter().find(|file| file.path == path).unwrap().versions[0].unwrap();
        assert_eq!(node.read_file_version(&tree, current.head, path, hash).unwrap(), b"newer");
    }

    #[test]
    fn maestro_recovery_desktop_export_never_overwrites_existing_bytes() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("sample.bin");
        let version = b"\x00\xffsource";
        write_new(&path, version).unwrap();
        let error = write_new(&path, b"other version").unwrap_err();
        assert_eq!(error.kind(), std::io::ErrorKind::AlreadyExists);
        assert_eq!(std::fs::read(&path).unwrap(), version);
    }
}
