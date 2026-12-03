pub(crate) mod model;

use super::store::TreeEdit;
use super::{HistoryHash, HistoryRun};
use crate::protocols::history::{fetch_tree_tip, writer};
use crate::{Node, NodeId};
use omgui_trust::Action;
use omgui_util::error::{Errc, Result, fail};
use omgui_util::text::random_hex;

pub const MAX_TREE_FILE_BYTES: usize = 16 * 1024 * 1024;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FileTreeView {
    pub head: HistoryHash,
    pub files: Vec<TreeFile>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TreeFile {
    pub path: String,
    /// One candidate is an ordinary file. Multiple candidates require a resolution; None is deletion.
    pub versions: Vec<Option<HistoryHash>>,
}

impl Node {
    /// Create an empty file-only workspace addressed to this node's persistent identity.
    pub fn create_file_tree(&self) -> Result<HistoryRun> {
        let tree = HistoryRun { agent: self.key(), run_id: format!("{}{}", omgui_trust::FILE_TREE_PREFIX, random_hex(16)) };
        self.0.history.create_tree(&tree)?;
        self.changed();
        Ok(tree)
    }

    pub fn read_file_tree(&self, tree: &HistoryRun) -> Result<FileTreeView> {
        writer::local_read(self, tree)?;
        self.0.history.tree_view(tree)
    }

    /// Edit one portable path with compare-and-swap against the displayed tree head; None deletes it.
    pub fn edit_file_tree(&self, tree: &HistoryRun, expected: HistoryHash, path: &str, bytes: Option<&[u8]>) -> Result<FileTreeView> {
        self.change_file_tree(tree, expected, path, TreeEdit::Set(bytes))
    }

    /// Resolve one displayed conflict by exact content SHA-256, or select its deletion candidate.
    pub fn resolve_file_conflict(&self, tree: &HistoryRun, expected: HistoryHash, path: &str, choice: Option<HistoryHash>) -> Result<FileTreeView> {
        self.change_file_tree(tree, expected, path, TreeEdit::Resolve(choice))
    }

    fn change_file_tree(&self, tree: &HistoryRun, expected: HistoryHash, path: &str, edit: TreeEdit<'_>) -> Result<FileTreeView> {
        writer::local_right(self, tree, Action::Write)?;
        require_path(path)?;
        let view = self.0.history.change_tree(tree, expected, path, edit, || writer::local_right(self, tree, Action::Write))?;
        if view.head != expected { self.changed(); }
        Ok(view)
    }

    /// Read a candidate at the named published revision, without silently substituting a newer version.
    pub fn read_file_version(&self, tree: &HistoryRun, expected: HistoryHash, path: &str, choice: HistoryHash) -> Result<Vec<u8>> {
        writer::local_read(self, tree)?;
        require_path(path)?;
        let bytes = self.0.history.tree_version(tree, expected, path, choice)?;
        writer::local_read(self, tree)?;
        Ok(bytes)
    }

    /// Pull one authenticated workspace tip and merge only when both writable branches diverged.
    pub async fn sync_file_tree(&self, peer: NodeId, tree: &HistoryRun) -> Result<FileTreeView> {
        let proof = writer::writer_proof(self, peer, tree).await?;
        let (remote, parts) = fetch_tree_tip(self, peer, tree).await?;
        let (node, tree) = (self.clone(), tree.clone());
        let (view, changed) = tokio::task::spawn_blocking(move || node.0.history.install_tree(
            &tree, remote, parts,
            || {
                writer::local_read(&node, &tree)?;
                writer::check_writer(&node, &tree, proof.as_ref())
            },
            || writer::local_right(&node, &tree, Action::Write),
        )).await??;
        if changed { self.changed(); }
        Ok(view)
    }
}

fn require_path(path: &str) -> Result<()> {
    if model::valid_path(path) { Ok(()) } else { fail(Errc::InvalidArgument, "expected a portable ASCII workspace path") }
}
