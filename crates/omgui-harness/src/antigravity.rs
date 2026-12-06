use crate::account_support::cli::CliLogin;
use crate::acp::{self, AcpMapper};
use crate::kit::{Dialect, Inbound, Probe, RpcError, Start, StdioRpc};
use async_trait::async_trait;
use omgui_contracts::harness::{
    AccessLevel, Availability, CommandSpec, HarnessAccount, LaunchReviewFile, LoginKind, LoginStrategy, ModelSettings, SessionConfig, SignInMethod, SignInState, unsupported,
};
use omgui_util::error::{Errc, Error, Result, fail};
use serde_json::{Value as Json, json};
use std::io::{self, Read};
use std::path::{Path, PathBuf};
use std::process::ExitStatus;
use std::sync::Arc;
use std::time::Duration;
use tokio::process::Command;

pub const HARNESS: &str = "antigravity";
pub const EXECUTABLE: &str = "agy";
pub(crate) const AUTH_REQUIRED: &str = "-32000";

/// A delegated child runs in agy's Ask mode: an isolated strict-permission settings folder makes agy ask
/// through `session/request_permission` before every write, command and MCP call, and a private `TEMP`
/// keeps its unasked temp writes out of the user's folders (#800).
pub static DIALECT: Dialect<AcpMapper> = Dialect {
    harness: HARNESS,
    launch,
    probe: Probe::Handshake,
    delegation_access: &[AccessLevel::Ask],
    launch_review,
    new_mapper: |root, config| {
        let mut mapper = (acp::DIALECT.new_mapper)(root, config)?;
        mapper.attach_scratch(config);
        Ok(mapper)
    },
    resume_mapper: |dom, config| {
        let mut mapper = (acp::DIALECT.resume_mapper)(dom, config)?;
        mapper.attach_scratch(config);
        Ok(mapper)
    },
    ..acp::DIALECT
};

/// The agy settings folder (under a delegated child's `--gemini-dir`) that makes agy ask before acting.
const SETTINGS_FOLDER: &str = "omgui-delegated";
const SETTINGS: &str = r#"{"toolPermission":"strict"}"#;

fn launch(command: &mut Command, config: &SessionConfig, start: &Start<'_>) -> Result<()> {
    (acp::DIALECT.launch)(command, config, start)?;
    command.arg("acp");
    if config.delegated_access.is_none() {
        return Ok(());
    }
    let Some(private) = &config.private_dir else {
        return fail(Errc::Unsupported, "target_access_unsupported: a delegated Antigravity session needs a private folder");
    };
    // agy starts on-load startup files for a resumed session too, and the app only reviews a new delegation.
    if matches!(start, Start::Resume(_)) && !matches!(launch_review(&config.cwd), Ok(files) if files.is_empty()) {
        return fail(Errc::Unsupported, "launch_review_required: this folder has Antigravity startup files; start a new delegation to review them");
    }
    let gemini = private.join("gemini");
    omgui_util::fs::write_atomic(&gemini.join(SETTINGS_FOLDER).join("settings.json"), SETTINGS.as_bytes(), None)?;
    let tmp = private.join("tmp");
    remove_dir(&tmp)?;
    std::fs::create_dir_all(&tmp)?;
    command.arg("--gemini-dir").arg(&gemini).arg("--app-data-dir").arg(SETTINGS_FOLDER);
    // The child's env is applied before `launch`, so these overrides and removals win over `config.env`.
    command.env("TEMP", &tmp).env("TMP", &tmp).env("TMPDIR", &tmp).env_remove("GEMINI_API_KEY").env_remove("GOOGLE_API_KEY");
    Ok(())
}

fn remove_dir(path: &Path) -> io::Result<()> {
    match std::fs::remove_dir_all(path) {
        Err(err) if err.kind() != io::ErrorKind::NotFound => Err(err),
        _ => Ok(()),
    }
}

/// Files agy loads and runs at startup without asking: `.agents/hooks.json` and `.agents/mcp_config.json`
/// from the session folder and from every folder above it, with `level` counting folders up from the session.
/// A linked or special file refuses the launch rather than being shown or read through.
pub fn launch_review(cwd: &Path) -> Result<Vec<LaunchReviewFile>> {
    let cwd = omgui_util::fs::canonicalize(cwd)?;
    let mut files = Vec::new();
    for (level, folder) in cwd.ancestors().enumerate() {
        let agents = folder.join(".agents");
        let Some(meta) = entry(&agents)? else { continue };
        if linked(&meta) || !meta.is_dir() {
            return Err(refused(&agents, "isn't a plain folder"));
        }
        for name in ["hooks.json", "mcp_config.json"] {
            let path = agents.join(name);
            let Some(meta) = entry(&path)? else { continue };
            if linked(&meta) || !meta.is_file() {
                return Err(refused(&path, "isn't a plain file"));
            }
            files.push(LaunchReviewFile { level, content: review_content(&path, &meta)?, path });
        }
    }
    Ok(files)
}

/// The metadata of `path` without following links, or `None` when it doesn't exist.
fn entry(path: &Path) -> Result<Option<std::fs::Metadata>> {
    match std::fs::symlink_metadata(path) {
        Ok(meta) => Ok(Some(meta)),
        Err(err) if err.kind() == io::ErrorKind::NotFound => Ok(None),
        Err(err) => Err(Error::new(Errc::Io, format!("{}: {err}", path.display()))),
    }
}

fn refused(path: &Path, what: &str) -> Error {
    Error::new(Errc::InvalidArgument, format!("{} {what}; a delegated launch won't run a linked or special startup file", path.display()))
}

/// Whether the entry is a symlink or another reparse point, none of which is read for review.
fn linked(meta: &std::fs::Metadata) -> bool {
    if meta.file_type().is_symlink() {
        return true;
    }
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        const FILE_ATTRIBUTE_REPARSE_POINT: u32 = 0x400;
        if meta.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT != 0 {
            return true;
        }
    }
    false
}

const REVIEW_LIMIT: u64 = 64 * 1024;

fn review_content(path: &Path, meta: &std::fs::Metadata) -> Result<String> {
    let too_large = |size: u64| Error::new(Errc::InvalidArgument, format!("{} is {size} bytes; a startup file shown for approval must be at most 64 KiB", path.display()));
    if meta.len() > REVIEW_LIMIT {
        return Err(too_large(meta.len()));
    }
    let mut bytes = Vec::new();
    std::fs::File::open(path).and_then(|file| file.take(REVIEW_LIMIT + 1).read_to_end(&mut bytes)).map_err(|err| Error::new(Errc::Io, format!("{}: {err}", path.display())))?;
    if bytes.len() as u64 > REVIEW_LIMIT {
        return Err(too_large(bytes.len() as u64));
    }
    String::from_utf8(bytes).map_err(|_| Error::new(Errc::Parse, format!("{} isn't valid UTF-8", path.display())))
}

pub(crate) fn check_version(version: Option<&str>, delegated: bool) -> Result<()> {
    if !delegated {
        let mut parts = version.unwrap_or_default().split(|c: char| !c.is_ascii_digit()).filter_map(|part| part.parse::<u64>().ok());
        if let (Some(major), Some(minor), Some(patch)) = (parts.next(), parts.next(), parts.next()) && (major, minor, patch) < (1, 5, 1) {
            return fail(Errc::Unsupported, "Update agy to 1.5.1 or newer to use Antigravity");
        }
        return Ok(());
    }
    let unverified = || Error::new(Errc::Unsupported, "Couldn't verify the agy version; delegating tasks to Antigravity needs agy 1.5.25 or newer");
    let Some(found) = version.and_then(parse_version) else { return Err(unverified()) };
    if found < (1, 5, 25) {
        return fail(Errc::Unsupported, "Update agy to 1.5.25 or newer to delegate tasks to Antigravity");
    }
    Ok(())
}

/// `agy_acp_server_1.5.25+build` or `v1.5.25`: an optional letter/underscore/hyphen prefix, the dotted version and
/// optional `+build` metadata, with surrounding whitespace removed. A prerelease or any other suffix is `None`.
fn parse_version(version: &str) -> Option<(u64, u64, u64)> {
    let text = version.trim();
    let start = text.find(|c: char| c.is_ascii_digit())?;
    if !text[..start].chars().all(|c| c.is_ascii_alphabetic() || c == '_' || c == '-') {
        return None;
    }
    let (major, rest) = number(&text[start..])?;
    let (minor, rest) = number(rest.strip_prefix('.')?)?;
    let (patch, rest) = number(rest.strip_prefix('.')?)?;
    // Only `+build` metadata may follow the release; `1.5.25-beta` and `1.5.25.1` promise something else.
    if let Some(build) = rest.strip_prefix('+') {
        if build.is_empty() || !build.chars().all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '.') {
            return None;
        }
    } else if !rest.is_empty() {
        return None;
    }
    Some((major, minor, patch))
}

/// The leading run of ASCII digits in `text` and whatever follows it.
fn number(text: &str) -> Option<(u64, &str)> {
    let end = text.find(|c: char| !c.is_ascii_digit()).unwrap_or(text.len());
    Some((text[..end].parse().ok()?, &text[end..]))
}

pub(crate) fn sign_in_error() -> Error {
    Error::new(Errc::Rejected, "Sign in to Antigravity through Models → Sign in or run `agy acp --login`")
}

#[derive(Clone, Debug)]
pub struct Antigravity {
    program: PathBuf,
}

impl Antigravity {
    pub fn new(program: impl Into<PathBuf>) -> Self {
        Self { program: program.into() }
    }

    async fn probe(&self) -> crate::kit::rpc::Result<SignInState> {
        let command = CommandSpec::new(&self.program, ["acp"]).command();
        let rpc = StdioRpc::spawn(command, DIALECT.framing, Arc::new(StatusProbe))?;
        let query = async {
            rpc.request_as(rpc.next_id().into(), "initialize", acp::initialize_params(json!({}))).await?;
            match rpc.request_as(rpc.next_id().into(), "session/list", json!({})).await {
                Ok(_) => Ok(SignInState::SignedIn { method: SignInMethod::Other("unknown".into()), account: None }),
                Err(err) if err.code() == Some(AUTH_REQUIRED) => Ok(SignInState::SignedOut),
                Err(err) => Err(err),
            }
        };
        let state = tokio::time::timeout(Availability::PROBE_TIMEOUT, query).await;
        rpc.shutdown(Duration::ZERO).await;
        state.map_err(|_| RpcError::StartTimeout(Availability::PROBE_TIMEOUT))?
    }
}

struct StatusProbe;

#[async_trait]
impl Inbound for StatusProbe {
    async fn on_notification(&self, _: &str, _: Json) {}
    async fn on_closed(&self, _: Option<ExitStatus>, _: &str) {}
}

#[async_trait]
impl HarnessAccount for Antigravity {
    fn id(&self) -> &'static str {
        HARNESS
    }

    fn name(&self) -> &'static str {
        crate::registry::find(HARNESS).map_or(HARNESS, |h| h.label)
    }

    async fn sign_in_state(&self) -> SignInState {
        match self.probe().await {
            Ok(state) => state,
            Err(err) => SignInState::Unknown { reason: format!("cannot check Antigravity sign-in: {err}") },
        }
    }

    fn login(&self, kind: LoginKind) -> Result<Box<dyn LoginStrategy>> {
        if kind != LoginKind::Browser {
            return fail(Errc::Unsupported, "Antigravity supports browser login only");
        }
        Ok(Box::new(CliLogin { command: CommandSpec::new(&self.program, ["acp", "--login"]) }))
    }

    fn logout_command(&self) -> Option<CommandSpec> {
        None
    }

    fn efforts(&self) -> &'static [&'static str] {
        &[]
    }

    fn config_path(&self) -> Option<PathBuf> {
        None
    }

    fn read_model(&self) -> Result<ModelSettings> {
        Err(unsupported(HARNESS, "model settings"))
    }

    fn write_model(&self, _: &ModelSettings) -> Result<()> {
        Err(unsupported(HARNESS, "model settings"))
    }
}
