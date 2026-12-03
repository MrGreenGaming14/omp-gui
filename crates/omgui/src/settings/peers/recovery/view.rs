use iced::widget::{Column, column, row, text, text_editor};
use iced::{Element, Fill};
use omgui_p2p::TreeFile;

use crate::kit::style::{ButtonKind as B, Tone};
use crate::kit::theme::{SpaceRole as S, TextRole as T, sp, text_size};
use crate::kit::widgets::{action, field, label, section};

use super::{Change, Editor, EditorContent, Field, Msg, Page, Repair, State, Workspace, hex};
use super::super::Msg as PeerMsg;

impl State {
    pub(in crate::settings::peers) fn view(&self) -> Element<'_, PeerMsg> {
        let controls = row![
            action("File workspaces", page_button(self.page == Some(Page::Workspace)), (!self.busy).then_some(PeerMsg::Recovery(Msg::Show(Page::Workspace)))),
            action("Repair exact copy", page_button(self.page == Some(Page::Repair)), (!self.busy).then_some(PeerMsg::Recovery(Msg::Show(Page::Repair)))),
        ].spacing(sp(S::S)).wrap();
        let mut content = column![controls].spacing(sp(S::S));
        if let Some(page) = self.page {
            content = content.push(self.busy.then(|| caption("Working…"))).push(self.status.as_ref().map(|status| match status {
                Ok(message) => note(message.as_str(), Tone::Ok),
                Err(error) => note(error.as_str(), Tone::Danger),
            }));
            content = match page {
                Page::Workspace => content.push(self.workspace_controls()),
                Page::Repair => content.push(self.repair.view(self.busy).map(PeerMsg::Recovery)),
            };
        }
        section(None, "File recovery", content)
    }

    fn workspace_controls(&self) -> Element<'_, PeerMsg> {
        let ready = !self.busy && !self.workspace.as_ref().is_some_and(Workspace::dirty);
        let inputs = column![
            caption("File workspaces have their own heads. Editing or merging files does not assign or restart an agent run."),
            input("Tree authority key (blank for this node)", &self.tree_key, Field::TreeKey),
            input("Workspace ID", &self.tree_id, Field::TreeId),
            row![
                action("Create file workspace", B::Secondary, ready.then_some(Msg::Create)),
                action("Open file workspace", B::Primary, (ready && !self.tree_id.trim().is_empty()).then_some(Msg::Open)),
            ].spacing(sp(S::S)).wrap(),
        ].spacing(sp(S::Xs));
        let mut controls = column![Element::from(inputs).map(PeerMsg::Recovery)].spacing(sp(S::M));
        if let Some(ws) = &self.workspace {
            controls = controls.push(ws.view(self.busy));
        }
        controls.into()
    }
}

impl Workspace {
    fn view(&self, busy: bool) -> Element<'_, PeerMsg> {
        let ready = !busy && !self.dirty();
        let header = column![
            title("Workspace on this node"),
            caption(format!("Authority · {}", self.tree.agent)),
            caption(format!("Workspace ID · {}", self.tree.run_id)),
            row![
                action("Copy workspace ID", B::Ghost, Some(PeerMsg::Copy(self.tree.run_id.clone()))),
                action("Copy tree authority key", B::Ghost, Some(PeerMsg::Copy(self.tree.agent.to_string()))),
            ].spacing(sp(S::S)).wrap(),
        ].spacing(sp(S::Xs));
        let sync = column![
            input("Sync source key", &self.source, Field::Source),
            caption("Choose the authority or an enrolled editor. The source must grant this node Read history for this exact workspace."),
            row![
                action("Refresh local head", B::Ghost, ready.then_some(Msg::Reload)),
                action("Synchronize workspace", B::Primary, (ready && !self.source.trim().is_empty()).then_some(Msg::Sync)),
            ].spacing(sp(S::S)).wrap(),
        ].spacing(sp(S::Xs));
        let mut body = column![header, Element::from(sync).map(PeerMsg::Recovery)].spacing(sp(S::S));
        if let Some(view) = &self.view {
            body = body.push(caption(format!("Displayed head · {}", hex(&view.head)))).push(row![
                action("Copy head pin", B::Ghost, Some(PeerMsg::Copy(hex(&view.head)))),
                action("Repair this head…", B::Secondary, (!busy).then(|| PeerMsg::Recovery(Msg::RepairHead(self.tree.clone(), view.head)))),
            ].spacing(sp(S::S)).wrap());
            body = body.push(self.files(ready, busy, &view.files).map(PeerMsg::Recovery));
        } else {
            body = body.push(caption("No local head is available. If this is a shared workspace, synchronize from its authority to get the first copy."));
        }
        body.into()
    }

    fn files<'a>(&'a self, ready: bool, busy: bool, files: &'a [TreeFile]) -> Element<'a, Msg> {
        let path = &self.path;
        let target = self.target(path);
        let import = target.as_ref().filter(|target| ready && !path.is_empty() && self.can_edit(target));
        let new = import.filter(|target| self.versions(target).is_empty());
        let mut body = column![
            input("Workspace file path", path, Field::Path),
            caption("Use a slash-separated relative ASCII path, such as notes/summary.txt. Import replaces a nonconflicting file at that path. Editing requires Edit files offline on a shared workspace."),
            row![
                action("Import file…", B::Secondary, import.cloned().map(Msg::Import)),
                action("New text file", B::Secondary, new.cloned().map(Msg::NewText)),
            ].spacing(sp(S::S)).wrap(),
        ].spacing(sp(S::S));
        if let Some(editor) = &self.editor { body = body.push(editor.view(busy)); }
        if let Some((target, change)) = &self.confirm {
            let (question, button) = match change {
                Change::Delete => (format!("Delete {} at the displayed head?", target.path), "Confirm file deletion"),
                Change::Resolve(None) => (format!("Resolve {} by keeping the deletion?", target.path), "Confirm resolution"),
                Change::Resolve(Some(hash)) => (format!("Resolve {} by keeping SHA-256 {}?", target.path, hex(hash)), "Confirm resolution"),
            };
            body = body.push(note(question, Tone::Normal)).push(row![
                action(button, B::Danger, (ready && self.can_change(target, change)).then(|| Msg::Confirm(target.clone(), change.clone()))),
                action("Cancel", B::Ghost, (!busy).then_some(Msg::Cancel)),
            ].spacing(sp(S::S)).wrap());
        }
        body = body.push(files.is_empty().then(|| caption("No files at this head")));
        for file in files {
            let Some(target) = self.target(&file.path) else { break; };
            let conflict = file.versions.len() > 1;
            let mut versions = column![title(file.path.as_str())].spacing(sp(S::Xs));
            if conflict { versions = versions.push(note("Unresolved conflict · choose a version or deletion explicitly", Tone::Danger)); }
            for &version in &file.versions {
                let mut controls = row![].spacing(sp(S::S));
                if let Some(pin) = version {
                    versions = versions.push(caption(format!("SHA-256 · {}", hex(&pin))));
                    controls = controls
                        .push(action("Open version", B::Secondary, ready.then(|| Msg::OpenVersion(target.clone(), pin))))
                        .push(action("Export version…", B::Ghost, (!busy).then(|| Msg::ExportVersion(target.clone(), pin))));
                } else {
                    versions = versions.push(caption("Deleted in one branch"));
                }
                if conflict {
                    let button = if version.is_some() { "Keep this version" } else { "Keep deletion" };
                    controls = controls.push(action(button, B::Secondary, ready.then(|| Msg::Ask(target.clone(), Change::Resolve(version)))));
                } else if version.is_some() {
                    controls = controls.push(action("Delete file", B::Danger, ready.then(|| Msg::Ask(target.clone(), Change::Delete))));
                }
                versions = versions.push(controls.wrap());
            }
            body = body.push(crate::kit::widgets::card(versions).width(Fill));
        }
        body.into()
    }
}

impl Editor {
    fn view(&self, busy: bool) -> Element<'_, Msg> {
        let mut pane = column![title(format!("Open file · {}", self.target.path))].spacing(sp(S::Xs));
        pane = pane.push(self.version.as_ref().map(|pin| caption(format!("Opened SHA-256 · {}", hex(pin)))));
        let mut can_save = false;
        match &self.content {
            EditorContent::Text(content) => {
                let editor = text_editor(content).min_height(4.0 * text_size(T::Body)).max_height(12.0 * text_size(T::Body))
                    .size(text_size(T::Body)).padding(sp(S::S));
                pane = pane.push(if busy { editor } else { editor.on_action(Msg::EditText) });
                if self.editable { can_save = self.dirty || self.version.is_none(); }
            }
            EditorContent::ExportOnly(size) => {
                pane = pane.push(caption(format!("{size} bytes · binary or too large for the text editor. Export to inspect the exact bytes.")));
            }
        }
        pane = pane.push(row![
            action("Save text file", B::Primary, (can_save && !busy).then_some(Msg::SaveText)),
            self.version.map(|pin| action("Export opened version…", B::Secondary, (!busy).then(|| Msg::ExportVersion(self.target.clone(), pin)))),
            action(if self.dirty { "Discard text edit" } else { "Close file" }, B::Ghost, (!busy).then_some(Msg::CloseEditor)),
        ].spacing(sp(S::S)).wrap());
        crate::kit::widgets::card(pane).width(Fill).into()
    }
}

impl Repair {
    fn view(&self, busy: bool) -> Element<'_, Msg> {
        let filled = [&self.agent, &self.run_id, &self.pin, &self.replica].into_iter().all(|value| !value.trim().is_empty());
        column![
            caption("Verify and repair one exact pinned copy from the replica you name. Repair does not switch the workspace head or resume a run."),
            input("Agent key", &self.agent, Field::RepairAgent),
            input("Run or workspace ID", &self.run_id, Field::RepairRun),
            input("Exact SHA-256 pin", &self.pin, Field::RepairPin),
            input("Replica key", &self.replica, Field::Replica),
            action("Repair pinned copy", B::Primary, (!busy && filled).then_some(Msg::Repair)),
        ].spacing(sp(S::Xs)).into()
    }
}

fn input<'a>(title: &'static str, value: &'a str, key: Field) -> Column<'a, Msg> {
    column![caption(title), field(title, value, move |value| Msg::Set(key, value))].spacing(sp(S::Xs))
}

fn page_button(active: bool) -> B { if active { B::Primary } else { B::Secondary } }
fn title<'a>(value: impl text::IntoFragment<'a>) -> iced::widget::Text<'a> { label(value, T::Heading, Tone::Normal).wrapping(text::Wrapping::WordOrGlyph) }
fn caption<'a>(value: impl text::IntoFragment<'a>) -> iced::widget::Text<'a> { note(value, Tone::Muted) }
fn note<'a>(value: impl text::IntoFragment<'a>, tone: Tone) -> iced::widget::Text<'a> { label(value, T::Caption, tone).width(Fill).wrapping(text::Wrapping::WordOrGlyph) }
