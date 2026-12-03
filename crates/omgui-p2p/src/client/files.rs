use crate::protocols::attachments::MAX_FILE_BYTES;
use crate::{EntryKind, HistoryEntry};
use omgui_util::error::{Context, Errc, Error, Result, fail};
use omgui_util::fs::sync_dir;
use same_file::Handle;
use std::fs::{self, File, Metadata, OpenOptions};
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};

pub(super) fn snapshot_entry(path: PathBuf) -> Result<HistoryEntry> {
    let name = path.file_name().and_then(|name| name.to_str())
        .ok_or_else(|| Error::new(Errc::InvalidArgument, "input files must have portable UTF-8 names"))?;
    let mut file = open_regular(&path).context(format_args!("reading attachment {name}"))?;
    let before = file.metadata()?;
    if before.len() > MAX_FILE_BYTES as u64 { return fail(Errc::InvalidArgument, format!("attachment {name} exceeds {MAX_FILE_BYTES} bytes")); }
    let mut data = Vec::with_capacity(before.len() as usize);
    Read::by_ref(&mut file).take(before.len() + 1).read_to_end(&mut data)?;
    let after = file.metadata()?;
    let changed = || Error::new(Errc::Conflict, format!("attachment {name} changed while it was being read; select it again"));
    if data.len() as u64 != before.len() || !unchanged(&before, &after)? { return Err(changed()); }
    let current = open_regular(&path).map_err(|_| changed())?;
    if !unchanged(&after, &current.metadata()?)? || Handle::from_file(file)? != Handle::from_file(current)? {
        return Err(changed());
    }
    Ok(HistoryEntry { kind: EntryKind::Input, name: name.into(), data })
}

fn unchanged(before: &Metadata, after: &Metadata) -> io::Result<bool> {
    #[cfg(unix)]
    {
        use std::os::unix::fs::MetadataExt;
        if (before.ctime(), before.ctime_nsec()) != (after.ctime(), after.ctime_nsec()) { return Ok(false); }
    }
    Ok(before.len() == after.len() && before.modified()? == after.modified()?)
}

// O_NONBLOCK avoids hanging if a regular path is replaced by a FIFO between stat and open.
fn open_regular(path: &Path) -> io::Result<File> {
    let invalid = || io::Error::new(io::ErrorKind::InvalidInput, "expected a regular file, not a link or special file");
    if !fs::symlink_metadata(path)?.is_file() { return Err(invalid()); }
    let mut options = OpenOptions::new();
    options.read(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK);
    }
    #[cfg(windows)]
    {
        use std::os::windows::fs::OpenOptionsExt;
        // FILE_FLAG_OPEN_REPARSE_POINT. Do not follow a replacement symlink.
        options.custom_flags(0x0020_0000);
    }
    let file = options.open(path)?;
    if !file.metadata()?.is_file() { return Err(invalid()); }
    Ok(file)
}

pub(super) fn new_destination(path: &Path) -> Result<PathBuf> {
    let name = path.file_name().ok_or_else(|| Error::new(Errc::InvalidArgument, "choose a result file destination"))?;
    let parent = path.parent().filter(|dir| !dir.as_os_str().is_empty()).unwrap_or(Path::new("."));
    let target = fs::canonicalize(parent).context("opening the result destination directory")?.join(name);
    require_absent(&target)?;
    Ok(target)
}

fn require_absent(path: &Path) -> Result<()> {
    match fs::symlink_metadata(path) {
        Ok(_) => fail(Errc::AlreadyExists, "the result destination already exists; no file was overwritten"),
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(()),
        Err(e) => Err(e.into()),
    }
}

pub(super) fn prepare_result(stage: &Path, data: &[u8]) -> Result<()> {
    let dir = stage.parent().expect("reserved absolute destination");
    let mut file = tempfile::NamedTempFile::new_in(dir).context("staging the verified result")?;
    file.write_all(data)?;
    file.as_file().sync_all()?;
    fs::hard_link(file.path(), stage).context("creating a recoverable result link in the destination directory")?;
    if let Err(error) = sync_dir(dir) {
        let _ = fs::remove_file(stage);
        return Err(error.into());
    }
    Ok(())
}

pub(super) fn publish_result(target: &Path, stage: &Path, data: &[u8]) -> Result<()> {
    let dir = target.parent().expect("reserved absolute destination");
    let mut staged = open_regular(stage).context("opening the reserved result staging file")?;
    // A retry must still have the verified stage, not just a same-content destination.
    if !matches_bytes(&mut staged, data)? {
        return fail(Errc::Conflict, "the reserved result staging file no longer matches the verified result");
    }
    let staged = Handle::from_file(staged)?;
    match fs::hard_link(stage, target) {
        Ok(()) => {}
        Err(e) if e.kind() == io::ErrorKind::AlreadyExists => {}
        Err(e) => return Err(e).context("publishing the result without overwriting an existing file"),
    }
    // An ordinary pre-existing file with identical bytes is not evidence that we exported it.
    if !open_regular(target).and_then(Handle::from_file).is_ok_and(|existing| existing == staged) {
        return fail(Errc::AlreadyExists, "the reserved result destination is occupied by another file; no file was overwritten");
    }
    sync_dir(dir)?;
    Ok(())
}

fn matches_bytes(file: &mut File, data: &[u8]) -> io::Result<bool> {
    if file.metadata()?.len() != data.len() as u64 { return Ok(false); }
    let mut block = [0; 8192];
    for expected in data.chunks(block.len()) {
        let chunk = &mut block[..expected.len()];
        file.read_exact(chunk)?;
        if chunk != expected { return Ok(false); }
    }
    Ok(file.read(&mut block[..1])? == 0)
}
