use super::{CHANGED, SourceSummary};
use omgui_util::error::{Errc, Error, Result, fail};
use ring::digest::{Context, SHA256};
use std::fs::{File, Metadata};
use std::io::{self, Read};
use std::path::{Component, Path, PathBuf};

const MAX_BYTES: u64 = 16 * 1024 * 1024;
const MAX_COMPONENTS: usize = 128;
type Stamp = [u8; 32];

pub(super) fn read(path: &Path, expected: Option<Stamp>, summarize: bool) -> Result<(SourceSummary, Stamp)> {
    let inaccessible = || match expected {
        Some(_) => Error::new(Errc::Conflict, CHANGED),
        None => Error::new(Errc::InvalidArgument, "select a safe local regular file without symbolic links"),
    };
    let changed = || Error::new(Errc::Conflict, CHANGED);
    if !path.is_absolute() || path.as_os_str().len() > 32 * 1024 || path.components().count() > MAX_COMPONENTS {
        return Err(inaccessible());
    }
    let (mut file, _parents) = open_local(path).map_err(|_| inaccessible())?;
    let before = file.metadata().map_err(|_| inaccessible())?;
    let stamp = stamp_of(&file, &before).map_err(|_| inaccessible())?;
    if expected.is_some_and(|pinned| pinned != stamp) { return Err(changed()); }
    if before.len() > MAX_BYTES { return fail(Errc::InvalidArgument, "source files must be at most 16 MiB"); }

    let mut digest = Context::new(&SHA256);
    let mut buf = [0u8; 32 * 1024];
    let mut bytes = 0;
    let mut lines = 0;
    loop {
        let limit = buf.len().min((before.len() - bytes + 1) as usize);
        let n = match file.read(&mut buf[..limit]) {
            Err(err) if err.kind() == io::ErrorKind::Interrupted => continue,
            r => r.map_err(|_| inaccessible())?,
        };
        if n == 0 { break; }
        bytes += n as u64;
        if bytes > before.len() { return Err(changed()); }
        let chunk = &buf[..n];
        if summarize { lines += chunk.iter().filter(|&&b| b == b'\n').count() as u64; }
        digest.update(chunk);
    }
    let unchanged = |file: &File| -> Result<bool> {
        let m = file.metadata().map_err(|_| changed())?;
        Ok(m.len() == before.len() && m.modified().map_err(|_| changed())? == before.modified().map_err(|_| changed())?
            && stamp_of(file, &m).map_err(|_| changed())? == stamp)
    };
    if bytes != before.len() || !unchanged(&file)? { return Err(changed()); }
    let (current, _current_parents) = open_local(path).map_err(|_| changed())?;
    if !unchanged(&current)? { return Err(changed()); }
    let mut sha256 = [0; 32];
    sha256.copy_from_slice(digest.finish().as_ref());
    Ok((SourceSummary { bytes, lines, sha256 }, stamp))
}

fn invalid_path() -> io::Error { io::Error::from(io::ErrorKind::InvalidInput) }

fn pack_stamp(parts: [u64; 4]) -> Stamp {
    let mut result = [0; 32];
    for (dest, part) in result.chunks_exact_mut(8).zip(parts) { dest.copy_from_slice(&part.to_le_bytes()); }
    result
}

#[cfg(unix)]
fn stamp_of(_: &File, metadata: &Metadata) -> io::Result<Stamp> {
    use std::os::unix::fs::MetadataExt;
    Ok(pack_stamp([metadata.dev(), metadata.ino(), metadata.ctime() as u64, metadata.ctime_nsec() as u64]))
}

#[cfg(unix)]
fn open_local(path: &Path) -> io::Result<(File, ())> {
    use std::ffi::CString;
    use std::os::fd::{AsRawFd, FromRawFd};
    use std::os::unix::ffi::OsStrExt;

    let mut cp = path.components().peekable();
    if cp.next() != Some(Component::RootDir) { return Err(invalid_path()); }
    let mut dir = File::open("/")?;
    while let Some(Component::Normal(name)) = cp.next() {
        let name = CString::new(name.as_bytes()).map_err(|_| invalid_path())?;
        let last = cp.peek().is_none();
        #[cfg(target_os = "linux")]
        let access = libc::O_PATH;
        #[cfg(not(target_os = "linux"))]
        let access = libc::O_RDONLY | libc::O_NONBLOCK;
        let flags = access | libc::O_CLOEXEC | libc::O_NOFOLLOW | if last { 0 } else { libc::O_DIRECTORY };
        // Resolve one component relative to the already opened directory. No component is
        // followed through a symlink, even if an ancestor is swapped during resolution.
        let fd = unsafe { libc::openat(dir.as_raw_fd(), name.as_ptr(), flags) };
        if fd < 0 { return Err(io::Error::last_os_error()); }
        let next = unsafe { File::from_raw_fd(fd) };
        if last {
            if !next.metadata()?.is_file() { return Err(invalid_path()); }
            // Linux can inspect even a special file without activating its driver. Reopen
            // the verified regular inode, not the name that could now refer to something else.
            #[cfg(target_os = "linux")]
            let next = File::open(format!("/proc/self/fd/{}", next.as_raw_fd()))?;
            return Ok((next, ()));
        }
        dir = next;
    }
    Err(invalid_path())
}

#[cfg(unix)]
pub(super) fn encode_path(path: &Path) -> Vec<u8> {
    use std::os::unix::ffi::OsStrExt;
    path.as_os_str().as_bytes().to_vec()
}

#[cfg(unix)]
pub(super) fn decode_path(path: &[u8]) -> Result<PathBuf> {
    use std::os::unix::ffi::OsStrExt;
    Ok(PathBuf::from(std::ffi::OsStr::from_bytes(path)))
}

#[cfg(windows)]
fn stamp_of(file: &File, metadata: &Metadata) -> io::Result<Stamp> {
    use std::ffi::c_void;
    use std::mem::MaybeUninit;
    use std::os::windows::{fs::MetadataExt, io::AsRawHandle};

    // BY_HANDLE_FILE_INFORMATION (DWORDs and FILETIMEs), stable on all Windows targets.
    #[repr(C)]
    struct FileInfo {
        attributes: u32,
        times: [u32; 6],
        volume_serial: u32,
        size: [u32; 2],
        links: u32,
        index_hi: u32,
        index_lo: u32,
    }
    #[link(name = "kernel32")]
    unsafe extern "system" {
        fn GetFileInformationByHandle(file: *mut c_void, info: *mut FileInfo) -> i32;
    }
    let mut info = MaybeUninit::<FileInfo>::uninit();
    if unsafe { GetFileInformationByHandle(file.as_raw_handle(), info.as_mut_ptr()) } == 0 {
        return Err(io::Error::last_os_error());
    }
    let info = unsafe { info.assume_init() };
    let index = u64::from(info.index_hi) << 32 | u64::from(info.index_lo);
    Ok(pack_stamp([u64::from(info.volume_serial), index, metadata.creation_time(), metadata.last_write_time()]))
}

#[cfg(windows)]
fn open_local(path: &Path) -> io::Result<(File, Vec<File>)> {
    use std::fs::OpenOptions;
    use std::os::windows::fs::{MetadataExt, OpenOptionsExt};
    use std::path::Prefix;

    const REPARSE_POINT: u32 = 0x400;
    const OPEN_REPARSE_POINT: u32 = 0x0020_0000;
    const BACKUP_SEMANTICS: u32 = 0x0200_0000;
    let mut components = path.components().peekable();
    let Some(Component::Prefix(prefix)) = components.next() else { return Err(invalid_path()); };
    if !matches!(prefix.kind(), Prefix::Disk(_) | Prefix::VerbatimDisk(_)) || components.next() != Some(Component::RootDir) {
        return Err(invalid_path());
    }
    let mut current = PathBuf::from(prefix.as_os_str());
    current.push("\\");
    let mut parents = Vec::new();
    while let Some(Component::Normal(name)) = components.next() {
        // Alternate data streams and Win32 path aliases are not selected regular files.
        let valid = !name.to_string_lossy().contains(':') && !name.to_string_lossy().ends_with(['.', ' ']);
        if !valid { return Err(invalid_path()); }
        current.push(name);
        let last = components.peek().is_none();
        let mut options = OpenOptions::new();
        options.custom_flags(OPEN_REPARSE_POINT | if last { 0 } else { BACKUP_SEMANTICS });
        // Hold parent handles without FILE_SHARE_DELETE to prevent path-component replacement.
        if last { options.read(true).share_mode(1); }
        else { options.access_mode(0x80).share_mode(3); } // FILE_READ_ATTRIBUTES
        let file = options.open(&current)?;
        let m = file.metadata()?;
        if m.file_attributes() & REPARSE_POINT != 0 { return Err(invalid_path()); }
        if last { return if m.is_file() { Ok((file, parents)) } else { Err(invalid_path()) }; }
        if !m.is_dir() { return Err(invalid_path()); }
        parents.push(file);
    }
    Err(invalid_path())
}

#[cfg(windows)]
pub(super) fn encode_path(path: &Path) -> Vec<u8> {
    use std::os::windows::ffi::OsStrExt;
    path.as_os_str().encode_wide().flat_map(u16::to_le_bytes).collect()
}

#[cfg(windows)]
pub(super) fn decode_path(path: &[u8]) -> Result<PathBuf> {
    use std::os::windows::ffi::OsStringExt;
    let (chars, tail) = path.as_chunks::<2>();
    if !tail.is_empty() { return fail(Errc::Corrupt, "invalid source selection"); }
    let units: Vec<_> = chars.iter().copied().map(u16::from_le_bytes).collect();
    Ok(PathBuf::from(std::ffi::OsString::from_wide(&units)))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    #[test]
    fn maestro_recovery_source_counts_lf_and_rejects_same_bytes_in_a_replacement() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().canonicalize().unwrap().join("file");
        fs::write(&path, b"abc").unwrap();
        let (summary, _) = read(&path, None, true).unwrap();
        assert_eq!((summary.bytes, summary.lines, summary.sha256), (3, 0, [
            0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
            0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
        ]));
        let content = b"a\r\nb\nc";
        fs::write(&path, content).unwrap();
        let (summary, stamp) = read(&path, None, true).unwrap();
        assert_eq!((summary.bytes, summary.lines), (6, 2));
        fs::rename(&path, path.with_extension("old")).unwrap();
        fs::write(&path, content).unwrap();
        assert_eq!(read(&path, Some(stamp), true).unwrap_err().code, Errc::Conflict);
    }

    #[test]
    fn maestro_recovery_source_refuses_an_oversized_file() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().canonicalize().unwrap().join("large");
        File::create(&path).unwrap().set_len(MAX_BYTES + 1).unwrap();
        assert_eq!(read(&path, None, false).unwrap_err().code, Errc::InvalidArgument);
    }

    #[cfg(unix)]
    #[test]
    fn maestro_recovery_source_refuses_links_in_the_file_or_ancestors_and_special_files() {
        use std::ffi::CString;
        use std::os::unix::{ffi::OsStrExt, fs::symlink};

        let dir = tempfile::tempdir().unwrap();
        let root = dir.path().canonicalize().unwrap();
        let safe = root.join("safe");
        fs::create_dir(&safe).unwrap();
        fs::write(safe.join("file"), b"abc").unwrap();
        symlink(&safe, root.join("link-dir")).unwrap();
        symlink(safe.join("file"), root.join("link-file")).unwrap();
        let fifo = root.join("fifo");
        let c_path = CString::new(fifo.as_os_str().as_bytes()).unwrap();
        assert_eq!(unsafe { libc::mkfifo(c_path.as_ptr(), 0o600) }, 0);
        for path in [root.join("link-dir/file"), root.join("link-file"), fifo] {
            let err = read(&path, None, false).unwrap_err();
            assert_eq!(err.code, Errc::InvalidArgument);
            assert!(!err.to_string().contains(&*root.to_string_lossy()));
        }
    }
}
