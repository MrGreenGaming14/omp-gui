//! Preference views backed by the app config and omp's own files.
use std::collections::{BTreeMap, BTreeSet};
use std::fs::{self, File, Metadata};
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};
use std::sync::{LazyLock, Mutex};

use napi::{Error, Result};
use napi_derive::napi;
use omgui_contracts_harness::{Adapter, Feature};
use omgui_harness::{omp::{self, account::{OmpLaunch, OmpSettingsValidator}}, registry::HARNESSES};
use omgui_settings::{
    app::{BrowserCapture, BusySendMode, CHAT_LINE_LENGTH_MAX, CHAT_LINE_LENGTH_MIN, CHAT_TEXT_SIZE_DEFAULT, CHAT_TEXT_SIZE_MAX, CHAT_TEXT_SIZE_MIN, CHAT_TEXT_SIZE_STEP,
        CURRENT_VERSION, ColorScheme, ComposerGlowPalette, ComposerGlowSettings, ComposerGlowSource, Config, ConfigStore, SessionHook, valid_chat_text_size},
    models::{config::OmpConfig, files::OmpFilesResolver, selector::{BUILTIN_ROLES, Selector, validate_role_name}},
};
use omgui_util::fs::{Snapshot, canonicalize, home, sync_dir};
use serde::{Deserialize, Serialize, de::DeserializeOwned};
use sha2::{Digest, Sha256};
use toml_edit::{Array, DocumentMut, InlineTable, Item, Table, TableLike, value};

use crate::{operation_error, runtime::{Lease, blocking}, validate_session_id};

const MAX_DOCUMENT: usize = 256 * 1024;
const MAX_DOCUMENTS: usize = 1024;
// Serialize the read/compare/rename sequence between Electron requests.
static EDITS: Mutex<()> = Mutex::new(());

#[derive(Clone, Copy)]
struct HarnessSupport { native_rules: bool, inject: bool, target: bool, restriction: Option<&'static str> }

impl HarnessSupport {
    fn caller_mode(self, harness: &str) -> bool {
        self.inject && matches!(harness, "antigravity" | "claude-code" | "codex")
    }
}

fn harness_support(adapter: &dyn Adapter) -> HarnessSupport {
    let caps = adapter.capabilities();
    let restriction = adapter.interop_restriction();
    HarnessSupport {
        native_rules: caps.has(Feature::AdvisorRules),
        inject: restriction.is_none() && (caps.host_tools || caps.mcp_servers),
        target: adapter.can_be_delegation_target(),
        restriction,
    }
}

static HARNESS_SUPPORT: LazyLock<BTreeMap<&'static str, HarnessSupport>> = LazyLock::new(|| HARNESSES.iter()
    .map(|h| (h.id, harness_support((h.build)(&Default::default(), None).as_ref()))).collect());
type Io<T> = io::Result<T>;

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

fn encode<T: Serialize>(value: T) -> Result<String> {
    serde_json::to_string(&value).map_err(|e| operation_error("Serialize preferences", e))
}

fn decode<T: DeserializeOwned>(json: &str) -> Result<T> {
    if json.len() > 6 * MAX_DOCUMENT + 2048 {
        return Err(Error::from_reason("Preference request is too large"));
    }
    serde_json::from_str(json).map_err(|e| operation_error("Read preference request", e))
}

fn entry(path: &Path, dir: bool) -> Io<Option<Metadata>> {
    let metadata = match fs::symlink_metadata(path) {
        Ok(metadata) => metadata,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(e) => return Err(e),
    };
    let linked = metadata.is_symlink();
    #[cfg(windows)]
    let linked = {
        use std::os::windows::fs::MetadataExt;
        linked || metadata.file_attributes() & 0x400 != 0
    };
    if linked || if dir { !metadata.is_dir() } else { !metadata.is_file() } {
        return Err(io::Error::new(io::ErrorKind::PermissionDenied, format!("Unsafe preferences path: {}", path.display())));
    }
    Ok(Some(metadata))
}

#[derive(Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
enum Scope { Global, Project }

#[derive(Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
enum Kind { Instructions, Rules, Agents, Skills }

#[derive(Clone, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
struct Key { kind: Kind, scope: Scope, name: String }

const PROJECT_INSTRUCTIONS: &[&str] = &["RULES.md", "AGENTS.md", "CLAUDE.md"];

fn safe_name(name: &str) -> bool {
    if name.is_empty() || name.len() > 255 || name.starts_with('.') || name.ends_with(['.', ' '])
        || name.chars().any(|c| c.is_control() || "/\\:<>\"|?*".contains(c)) {
        return false;
    }
    // Do not interpret a Windows device name as a regular file, even with an extension.
    let base = name.split('.').next().unwrap_or_default().trim_end().to_ascii_uppercase();
    !matches!(base.as_str(), "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$")
        && !base.strip_prefix("COM").or_else(|| base.strip_prefix("LPT"))
            .is_some_and(|n| matches!(n, "1" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9" | "¹" | "²" | "³"))
}

impl Key {
    fn validate(&self) -> Io<()> {
        let name = &self.name;
        let valid = safe_name(name) && match self.kind {
            Kind::Instructions => match self.scope {
                Scope::Global => name == "RULES.md",
                Scope::Project => PROJECT_INSTRUCTIONS.contains(&name.as_str()),
            },
            Kind::Rules => name.ends_with(".md"),
            Kind::Agents => name.ends_with(".md") || name.ends_with(".md.disabled"),
            Kind::Skills => true,
        };
        if valid { Ok(()) } else { Err(invalid("Invalid configuration document name")) }
    }

    fn editable(&self) -> bool { matches!(self.kind, Kind::Instructions | Kind::Rules) }
}

struct Roots { home: Option<PathBuf>, project: Option<PathBuf> }

impl Roots {
    fn new(project: Option<String>) -> Io<Self> {
        let project = project.map(|path| {
            let path = PathBuf::from(path);
            if !path.is_absolute() { return Err(invalid("A project folder must be absolute")); }
            let root = canonicalize(&path)?;
            if root != path {
                return Err(invalid("The selected project folder has moved. Choose it again."));
            }
            entry(&root, true)?.ok_or_else(|| invalid("Project folder no longer exists"))?;
            Ok(root)
        }).transpose()?;
        let home = match home().map(canonicalize).transpose() {
            Err(e) if e.kind() == io::ErrorKind::NotFound => None,
            result => result?,
        };
        Ok(Self { home, project })
    }

    fn base(&self, kind: Kind, scope: Scope, create: bool) -> Io<Option<PathBuf>> {
        let (root, prefix): (_, &[&str]) = match scope {
            Scope::Global => (&self.home, &[".omp", "agent"]),
            Scope::Project if kind == Kind::Instructions => (&self.project, &[]),
            Scope::Project => (&self.project, &[".omp"]),
        };
        let Some(mut path) = root.clone() else { return Ok(None); };
        let subdir = match kind {
            Kind::Instructions => None,
            Kind::Rules => Some("rules"),
            Kind::Agents => Some("agents"),
            Kind::Skills => Some("skills"),
        };
        for segment in prefix.iter().copied().chain(subdir) {
            path.push(segment);
            if entry(&path, true)?.is_none() && create {
                fs::create_dir(&path).or_else(|e| if e.kind() == io::ErrorKind::AlreadyExists { Ok(()) } else { Err(e) })?;
                entry(&path, true)?;
            }
        }
        Ok(Some(path))
    }

    fn path(&self, key: &Key, create: bool) -> Io<PathBuf> {
        key.validate()?;
        let mut path = self.base(key.kind, key.scope, create)?
            .ok_or_else(|| invalid("Choose a folder for this configuration scope"))?;
        path.push(&key.name);
        if key.kind == Kind::Skills {
            entry(&path, true)?;
            path.push("SKILL.md");
        }
        Ok(path)
    }
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct DocRow { key: Key, path: String, exists: bool }

fn list_documents(roots: &Roots, kind: Kind) -> Io<Vec<DocRow>> {
    let mut rows = Vec::new();
    let add = |rows: &mut Vec<DocRow>, key, path: PathBuf, exists| -> Io<()> {
        if rows.len() == MAX_DOCUMENTS { return Err(invalid("Too many configuration documents to list")); }
        rows.push(DocRow { key, path: path.display().to_string(), exists });
        Ok(())
    };
    if kind == Kind::Rules {
        for (scope, names) in [(Scope::Global, &["RULES.md"][..]), (Scope::Project, PROJECT_INSTRUCTIONS)] {
            if let Some(base) = roots.base(Kind::Instructions, scope, false)? {
                for name in names {
                    let path = base.join(name);
                    // An unsafe entry is not a managed document; never read or replace it.
                    match entry(&path, false) {
                        Ok(meta) => add(&mut rows, Key { kind: Kind::Instructions, scope, name: (*name).into() }, path, meta.is_some())?,
                        Err(e) if e.kind() == io::ErrorKind::PermissionDenied => (),
                        Err(e) => return Err(e),
                    }
                }
            }
        }
    }
    let scopes = if kind == Kind::Rules { [Scope::Global, Scope::Project] } else { [Scope::Project, Scope::Global] };
    for scope in scopes {
        let Some(base) = roots.base(kind, scope, false)? else { continue; };
        if entry(&base, true)?.is_none() { continue; }
        let start = rows.len();
        for item in fs::read_dir(&base)? {
            let item = item?;
            let Ok(name) = item.file_name().into_string() else { continue; };
            let key = Key { kind, scope, name };
            if key.validate().is_err() { continue; }
            let path = if kind == Kind::Skills {
                if !item.file_type()?.is_dir() { continue; }
                let dir = item.path();
                if !matches!(entry(&dir, true), Ok(Some(_))) { continue; }
                dir.join("SKILL.md")
            } else { item.path() };
            match entry(&path, false) {
                Ok(Some(_)) => add(&mut rows, key, path, true)?,
                Ok(None) => (),
                Err(e) if e.kind() == io::ErrorKind::PermissionDenied => (),
                Err(e) => return Err(e),
            }
        }
        rows[start..].sort_unstable_by(|a, b| a.key.name.cmp(&b.key.name));
    }
    Ok(rows)
}

#[derive(Serialize)]
struct Document { text: String, revision: Option<String> }

fn read_document(path: &Path) -> Io<Document> {
    let Some(meta) = entry(path, false)? else { return Ok(Document { text: String::new(), revision: None }); };
    if meta.len() > MAX_DOCUMENT as u64 { return Err(invalid("The document exceeds 256 KiB")); }
    let mut text = String::new();
    File::open(path)?.take(MAX_DOCUMENT as u64 + 1).read_to_string(&mut text)?;
    if text.len() > MAX_DOCUMENT { return Err(invalid("The document exceeds 256 KiB")); }
    Ok(Document { revision: Some(digest(&text)), text })
}

pub(crate) fn digest(text: &str) -> String {
    use std::fmt::Write as _;
    let mut hex = String::with_capacity(64);
    for byte in Sha256::digest(text) {
        write!(hex, "{byte:02x}").expect("writing to a String cannot fail");
    }
    hex
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct RuleEdit { key: Key, revision: Option<String>, text: Option<String> }

fn edit_rule(roots: &Roots, edit: RuleEdit) -> Io<Document> {
    let RuleEdit { key, revision, text } = edit;
    if !key.editable() { return Err(invalid("Only rules can be changed here")); }
    if text.as_ref().is_some_and(|text| text.len() > MAX_DOCUMENT || text.contains('\0')) {
        return Err(invalid("Rule text must be at most 256 KiB and contain no NUL"));
    }
    let path = roots.path(&key, false)?;
    let current = read_document(&path)?;
    if current.revision != revision {
        return Err(invalid("The rule changed on disk. Reopen it before editing."));
    }
    let Some(mut text) = text else {
        if revision.is_none() { return Err(invalid("There is no saved rule to delete")); }
        fs::remove_file(&path)?;
        sync_dir(path.parent().expect("rule has a parent"))?;
        return Ok(Document { text: String::new(), revision: None });
    };
    // The browser textarea normalizes CRLF. Keep a CRLF document CRLF on save.
    let mut endings = current.text.match_indices('\n').peekable();
    if endings.peek().is_some() && endings.all(|(i, _)| i > 0 && current.text.as_bytes()[i - 1] == b'\r') && !text.contains('\r') {
        text = text.replace('\n', "\r\n");
        if text.len() > MAX_DOCUMENT { return Err(invalid("The document exceeds 256 KiB")); }
    }
    if revision.is_some() && text == current.text { return Ok(current); }
    let path = roots.path(&key, true)?;
    let parent = path.parent().expect("rule has a parent");
    let mut temp = tempfile::NamedTempFile::new_in(parent)?;
    temp.write_all(text.as_bytes())?;
    if let Some(meta) = entry(&path, false)? { temp.as_file().set_permissions(meta.permissions())?; }
    temp.as_file().sync_all()?;
    if revision.is_some() {
        if read_document(&roots.path(&key, false)?)?.revision != revision {
            return Err(invalid("The rule changed on disk. Reopen it before editing."));
        }
        temp.persist(&path).map_err(|e| e.error)?;
    } else {
        temp.persist_noclobber(&path).map_err(|e| e.error)?;
    }
    sync_dir(parent)?;
    Ok(Document { revision: Some(digest(&text)), text })
}

#[napi]
pub(crate) async fn preferences_documents(data_dir: String, project: Option<String>, kind: String) -> Result<String> {
    let _lease = Lease::acquire(data_dir).await?;
    blocking(move || {
        let kind = match kind.as_str() {
            "rules" => Kind::Rules,
            "agents" => Kind::Agents,
            "skills" => Kind::Skills,
            _ => return Err(Error::from_reason("Invalid configuration document tab")),
        };
        let result = Roots::new(project).and_then(|roots| list_documents(&roots, kind));
        encode(result.map_err(|e| operation_error("List configuration documents", e))?)
    }).await
}

#[napi]
pub(crate) async fn preferences_read_document(data_dir: String, project: Option<String>, key: String) -> Result<String> {
    let _lease = Lease::acquire(data_dir).await?;
    let key = decode::<Key>(&key)?;
    blocking(move || {
        let result = Roots::new(project).and_then(|roots| read_document(&roots.path(&key, false)?));
        encode(result.map_err(|e| operation_error("Read configuration document", e))?)
    }).await
}

#[napi]
pub(crate) async fn preferences_edit_rule(data_dir: String, project: Option<String>, edit: String) -> Result<String> {
    let _lease = Lease::acquire(data_dir).await?;
    let edit = decode(&edit)?;
    blocking(move || {
        let _edit = EDITS.lock().expect("preferences edit lock poisoned");
        let result = Roots::new(project).and_then(|roots| edit_rule(&roots, edit));
        encode(result.map_err(|e| operation_error("Edit rule", e))?)
    }).await
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct HarnessSetting {
    id: &'static str,
    label: &'static str,
    app_rules: Option<bool>,
    interop_inject: Option<bool>,
    interop_caller_mode: Option<bool>,
    interop_target: Option<bool>,
    interop_restriction: Option<&'static str>,
}

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct Limits<T> { depth: T, children: T, live: T }

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
struct Settings<'a> {
    default_harness: &'a str,
    color_scheme: Option<ColorScheme>,
    reduce_motion: Option<bool>,
    chat_line_length: Option<u16>,
    chat_text_size: u16,
    composer_glow: &'a ComposerGlowSettings,
    busy_message_mode: BusySendMode,
    interop_enabled: bool,
    interop_limits: Limits<String>,
    harnesses: Vec<HarnessSetting>,
}

pub(crate) fn store(dir: &Path) -> Result<ConfigStore> {
    let store = ConfigStore::in_dir(dir);
    entry(store.path(), false).map_err(|e| operation_error("Check app config", e))?;
    Ok(store)
}

fn load(store: &ConfigStore) -> Result<Config> {
    store.load().map_err(|e| operation_error("Read app config", e))
}

fn settings(lease: &Lease, config: &Config) -> Result<String> {
    let harnesses = HARNESSES.iter().map(|h| {
        let support = lease.app().and_then(|app| app.adapter(h.id))
            .map_or_else(|| HARNESS_SUPPORT[h.id], |adapter| harness_support(adapter.as_ref()));
        HarnessSetting {
            id: h.id, label: h.label,
            app_rules: (!support.native_rules).then(|| config.interop.hook(h.id, SessionHook::Rules)),
            interop_inject: support.inject.then(|| config.interop.allows(h.id, true)),
            interop_caller_mode: support.caller_mode(h.id).then(|| config.interop.follows_caller_mode(h.id)),
            interop_target: support.target.then(|| config.interop.allows(h.id, false)),
            interop_restriction: support.restriction,
        }
    }).collect();
    encode(Settings {
        default_harness: &config.harness.default,
        color_scheme: config.color_scheme,
        reduce_motion: config.reduce_motion,
        chat_line_length: config.chat_line_length,
        chat_text_size: config.chat_text_size,
        composer_glow: &config.composer_glow,
        busy_message_mode: config.busy_message_mode,
        interop_enabled: config.interop.enabled,
        interop_limits: Limits {
            depth: config.interop.max_depth.to_string(),
            children: config.interop.max_children.to_string(),
            live: config.interop.max_live.to_string(),
        },
        harnesses,
    })
}

#[napi]
pub(crate) async fn preferences_settings(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    blocking(move || settings(&lease, &load(&store(lease.data_dir())?)?)).await
}

// Unlike hand-written TOML, a replacement from the renderer must be complete.
#[derive(Deserialize)]
#[serde(remote = "ComposerGlowSettings", deny_unknown_fields)]
struct GlowEdit {
    enabled: bool,
    working: bool,
    voice: bool,
    waiting: bool,
    palette: ComposerGlowPalette,
    colors: [String; 3],
    source: ComposerGlowSource,
}

#[derive(Deserialize)]
#[serde(tag = "kind", rename_all = "camelCase", deny_unknown_fields)]
enum Setting {
    DefaultHarness { value: String },
    ColorScheme { value: Option<ColorScheme> },
    ReduceMotion { value: Option<bool> },
    ChatLineLength { value: Option<u16> },
    ChatTextSize { value: u16 },
    ComposerGlow { #[serde(with = "GlowEdit")] value: ComposerGlowSettings },
    BusyMessageMode { value: BusySendMode },
    InteropEnabled { value: bool },
    InteropHarness { harness: String, injection: bool, value: bool },
    InteropCallerMode { harness: String, value: bool },
    InteropLimits { value: Limits<String> },
    AppRules { harness: String, value: bool },
}

fn set_key(doc: &mut dyn TableLike, keys: &[&str], new: Option<Item>) -> Result<()> {
    let (key, parents) = keys.split_last().expect("setting path is nonempty");
    let mut table = doc;
    let mut inline = false;
    for &parent in parents {
        if !table.contains_key(parent) {
            if new.is_none() { return Ok(()); }
            let child = if inline { value(InlineTable::new()) } else { Item::Table(Table::new()) };
            table.insert(parent, child);
        }
        let child = table.get_mut(parent).expect("settings table entry was created");
        inline = child.is_inline_table();
        table = child.as_table_like_mut().ok_or_else(|| Error::from_reason(format!("{parent} is not a settings table")))?;
    }
    if let Some(mut new) = new {
        if let Some(old) = table.get_mut(key) {
            if let (Some(before), Some(after)) = (old.as_value_mut(), new.as_value_mut()) {
                std::mem::swap(before.decor_mut(), after.decor_mut());
            }
            *old = new;
        } else {
            table.insert(key, new);
        }
    } else {
        table.remove(key);
    }
    Ok(())
}

fn edit_setting(store: &ConfigStore, setting: Setting) -> Result<Config> {
    let mut snapshot = Snapshot::load(store.path()).map_err(|e| operation_error("Read app config", e))?;
    let mut config = load(store)?;
    let mut edit = |keys: &[&str], item| -> Result<()> {
        write_settings(&mut snapshot, [(keys, item)])
    };
    match setting {
        Setting::DefaultHarness { value: id } => {
            if !HARNESSES.iter().any(|h| h.id == id) { return Err(Error::from_reason("Unknown harness")); }
            if config.harness.default != id { edit(&["harness", "default"], Some(value(id.clone())))?; }
            config.harness.default = id;
        }
        Setting::ColorScheme { value: scheme } => {
            if config.color_scheme != scheme {
                edit(&["color_scheme"], scheme.map(|s| value(match s { ColorScheme::Light => "light", ColorScheme::Dark => "dark" })))?;
            }
            config.color_scheme = scheme;
        }
        Setting::ReduceMotion { value: choice } => {
            if config.reduce_motion != choice { edit(&["reduce_motion"], choice.map(value))?; }
            config.reduce_motion = choice;
        }
        Setting::ChatLineLength { value: length } => {
            if length.is_some_and(|length| !(CHAT_LINE_LENGTH_MIN..=CHAT_LINE_LENGTH_MAX).contains(&length)) {
                return Err(Error::from_reason(format!("Chat line length must be between {CHAT_LINE_LENGTH_MIN} and {CHAT_LINE_LENGTH_MAX}")));
            }
            if config.chat_line_length != length { edit(&["chat_line_length"], length.map(|length| value(i64::from(length))))?; }
            config.chat_line_length = length;
        }
        Setting::ChatTextSize { value: size } => {
            if !valid_chat_text_size(size) {
                return Err(Error::from_reason(format!(
                    "Chat text size must be a multiple of {CHAT_TEXT_SIZE_STEP} between {CHAT_TEXT_SIZE_MIN} and {CHAT_TEXT_SIZE_MAX}")));
            }
            if config.chat_text_size != size {
                edit(&["chat_text_size"], (size != CHAT_TEXT_SIZE_DEFAULT).then(|| value(i64::from(size))))?;
            }
            config.chat_text_size = size;
        }
        Setting::ComposerGlow { value: glow } => {
            if !glow.valid_colors() {
                return Err(Error::from_reason("Composer glow requires three #RRGGBB colors"));
            }
            let old = &config.composer_glow;
            if *old != glow {
                let mut fields = toml_edit::ser::to_document(&glow)
                    .map_err(|e| operation_error("Encode composer glow", e))?;
                let default = ComposerGlowSettings::default();
                let changes: [(&[&str], bool, bool); 7] = [
                    (&["composer_glow", "enabled"], old.enabled != glow.enabled, glow.enabled == default.enabled),
                    (&["composer_glow", "working"], old.working != glow.working, glow.working == default.working),
                    (&["composer_glow", "voice"], old.voice != glow.voice, glow.voice == default.voice),
                    (&["composer_glow", "waiting"], old.waiting != glow.waiting, glow.waiting == default.waiting),
                    (&["composer_glow", "palette"], old.palette != glow.palette, glow.palette == default.palette),
                    (&["composer_glow", "colors"], old.colors != glow.colors, glow.colors == default.colors),
                    (&["composer_glow", "source"], old.source != glow.source, glow.source == default.source),
                ];
                write_settings(&mut snapshot, changes.into_iter().filter(|(_, changed, _)| *changed)
                    .map(|(path, _, reset)| (path, if reset { None } else { fields.remove(path[1]) })))?;
                config.composer_glow = glow;
            }
        }
        Setting::BusyMessageMode { value: mode } => {
            if config.busy_message_mode != mode {
                edit(&["busy_message_mode"], (mode == BusySendMode::Steer).then(|| value("steer")))?;
            }
            config.busy_message_mode = mode;
        }
        Setting::InteropEnabled { value: enabled } => {
            if config.interop.enabled != enabled { edit(&["interop", "enabled"], (!enabled).then(|| value(false)))?; }
            config.interop.enabled = enabled;
        }
        Setting::InteropHarness { harness, injection, value: enabled } => {
            let field = if injection { "inject" } else { "target" };
            let support = HARNESS_SUPPORT.get(harness.as_str()).ok_or_else(|| Error::from_reason("Unknown harness"))?;
            if !(if injection { support.inject } else { support.target }) {
                return Err(Error::from_reason(support.restriction.unwrap_or(
                    if injection { "This harness does not accept session tools." } else { "This harness does not support delegated access." })));
            }
            if config.interop.allows(&harness, injection) != enabled {
                config.interop.allow(&harness, injection, enabled);
                let policy = config.interop.harness.get(&harness);
                let flag = policy.and_then(|policy| if injection { policy.inject } else { policy.target });
                edit(&["interop", "harness", &harness, field], flag.map(value))?;
            }
        }
        Setting::InteropCallerMode { harness, value: enabled } => {
            let support = HARNESS_SUPPORT.get(harness.as_str()).ok_or_else(|| Error::from_reason("Unknown harness"))?;
            if !support.caller_mode(&harness) {
                return Err(Error::from_reason(support.restriction.unwrap_or("This harness does not support caller mode settings.")));
            }
            if config.interop.follows_caller_mode(&harness) != enabled {
                config.interop.follow_caller_mode(&harness, enabled);
                edit(&["interop", "harness", &harness, "caller_access"], enabled.then(|| value("mode")))?;
            }
        }
        Setting::InteropLimits { value: limits } => {
            let parse = |input: &str| -> Result<usize> {
                input.trim().parse::<i64>().ok().and_then(|number| usize::try_from(number).ok())
                    .ok_or_else(|| Error::from_reason("Each delegation limit must be a non-negative whole number."))
            };
            let depth = parse(&limits.depth)?;
            let children = parse(&limits.children)?;
            let live = parse(&limits.live)?;
            let changes: [(&[&str], usize, usize); 3] = [
                (&["interop", "max_depth"], config.interop.max_depth, depth),
                (&["interop", "max_children"], config.interop.max_children, children),
                (&["interop", "max_live"], config.interop.max_live, live),
            ];
            if changes.iter().any(|(_, old, new)| old != new) {
                write_settings(&mut snapshot, changes.into_iter()
                    .filter(|(_, old, new)| old != new).map(|(path, _, new)| (path, Some(value(new as i64)))))?;
            }
            config.interop.max_depth = depth;
            config.interop.max_children = children;
            config.interop.max_live = live;
        }
        Setting::AppRules { harness, value: enabled } => {
            let support = HARNESS_SUPPORT.get(harness.as_str()).ok_or_else(|| Error::from_reason("Unknown harness"))?;
            if support.native_rules {
                return Err(Error::from_reason("This harness reads rules natively"));
            }
            if config.interop.hook(&harness, SessionHook::Rules) != enabled {
                config.set_session_hook(&harness, SessionHook::Rules, enabled);
                let flag = config.interop.harness.get(&harness).and_then(|h| h.app_rules);
                edit(&["interop", "harness", &harness, "app_rules"], flag.map(value))?;
            }
        }
    }
    Ok(config)
}

// Preserve every untouched TOML key, including unknown keys under optional tables.
// The typed store provides the current values and shared schema validation; only
// the selected setting is patched in its current on-disk snapshot.
fn write_setting(mut snapshot: Snapshot, keys: &[&str], item: Option<Item>) -> Result<()> {
    write_settings(&mut snapshot, [(keys, item)])
}

pub(crate) fn write_settings<'a>(snapshot: &mut Snapshot, changes: impl IntoIterator<Item = (&'a [&'a str], Option<Item>)>) -> Result<()> {
    let mut doc = snapshot.text().map_err(|e| operation_error("Read app config", e))?
        .parse::<DocumentMut>().map_err(|e| operation_error("Read app config", e))?;
    if snapshot.contents().is_none() { doc["version"] = value(i64::from(CURRENT_VERSION)); }
    for (keys, item) in changes {
        if item.is_none() {
            // toml_edit attaches preceding comments to the following key. Resetting
            // a preference removes the key, not the user's standalone comments.
            let (leaf, path) = keys.split_last().expect("nonempty setting path");
            let table = path.iter().try_fold(doc.as_table() as &dyn TableLike,
                |table, key| table.get(key)?.as_table_like());
            if let Some(prefix) = table.and_then(|t| t.key(leaf)).and_then(|k| k.leaf_decor().prefix())
                .and_then(|raw| raw.as_str()).filter(|s| s.contains('#')) {
                doc.set_trailing(format!("{}{prefix}", doc.trailing().as_str().unwrap_or("")));
            }
        }
        set_key(doc.as_table_mut(), keys, item)?;
    }
    entry(snapshot.path(), false).map_err(|e| operation_error("Check app config", e))?;
    snapshot.save_checked(doc.to_string().as_bytes()).map_err(|e| operation_error("Save app config", e))
}

/// Theme selection can also change the legacy app-wide color scheme.
pub(crate) fn with_config_edit<T>(edit: impl FnOnce() -> Result<T>) -> Result<T> {
    let _edit = EDITS.lock().expect("preferences edit lock poisoned");
    edit()
}

pub(crate) fn set_harness_default(data_dir: &Path, id: &str) -> Result<()> {
    let _edit = EDITS.lock().expect("preferences edit lock poisoned");
    edit_setting(&store(data_dir)?, Setting::DefaultHarness { value: id.to_owned() })?;
    Ok(())
}

/// The Surfaces tile's browser capture setting in `[surfaces]`.
pub(crate) fn browser_capture(data_dir: &Path) -> Result<BrowserCapture> {
    Ok(load(&store(data_dir)?)?.surfaces.browser_capture)
}

pub(crate) fn set_browser_capture(data_dir: &Path, capture: BrowserCapture) -> Result<()> {
    let _edit = EDITS.lock().expect("preferences edit lock poisoned");
    let store = store(data_dir)?;
    if load(&store)?.surfaces.browser_capture == capture { return Ok(()); }
    let snapshot = Snapshot::load(store.path()).map_err(|e| operation_error("Read app config", e))?;
    let item = (capture == BrowserCapture::VirtualDisplay).then(|| value("virtual-display"));
    write_setting(snapshot, &["surfaces", "browser_capture"], item)
}

pub(crate) fn set_harness_executable(data_dir: &Path, id: &str, executable: Option<&Path>) -> Result<()> {
    if !HARNESSES.iter().any(|h| h.id == id) {
        return Err(Error::from_reason("Unknown harness"));
    }
    let _edit = EDITS.lock().expect("preferences edit lock poisoned");
    let store = store(data_dir)?;
    let snapshot = Snapshot::load(store.path()).map_err(|e| operation_error("Read app config", e))?;
    let item = executable
        .map(|path| {
            let text = path.to_str().ok_or_else(|| Error::from_reason("Executable path must be valid UTF-8"))?;
            Ok::<_, Error>(value(text))
        })
        .transpose()?;
    write_setting(snapshot, &["harness", "executables", id], item)
}

pub(crate) fn set_active_profile(data_dir: &Path, slug: &str) -> Result<()> {
    if !omgui_settings::app::valid_slug(slug) || slug.len() > 128 {
        return Err(Error::from_reason("Invalid profile slug"));
    }
    let _edit = EDITS.lock().expect("preferences edit lock poisoned");
    let store = store(data_dir)?;
    let snapshot = Snapshot::load(store.path()).map_err(|e| operation_error("Read app config", e))?;
    if load(&store)?.profile == slug {
        return Ok(());
    }
    write_setting(snapshot, &["profile"], Some(value(slug)))
}

#[napi]
pub(crate) async fn preferences_edit_setting(data_dir: String, input: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let change = decode(&input)?;
    blocking(move || {
        let _edit = EDITS.lock().expect("preferences edit lock poisoned");
        let config = edit_setting(&store(lease.data_dir())?, change)?;
        settings(&lease, &config)
    }).await
}

#[napi]
pub(crate) async fn list_session_pins(data_dir: String) -> Result<Vec<String>> {
    let lease = Lease::acquire(data_dir).await?;
    blocking(move || Ok(load(&store(lease.data_dir())?)?.pinned.into_iter().collect())).await
}

#[napi]
pub(crate) async fn set_session_pinned(data_dir: String, id: String, pinned: bool) -> Result<()> {
    validate_session_id(&id)?;
    let lease = Lease::acquire(data_dir).await?;
    blocking(move || edit_pins(lease.data_dir(), false, |pins| if pinned { pins.insert(id) } else { pins.remove(&id) })).await
}

#[napi]
pub(crate) async fn list_project_pins(data_dir: String) -> Result<Vec<String>> {
    let lease = Lease::acquire(data_dir).await?;
    lease.projects(|lease| Ok(load(&store(lease.data_dir())?)?.pinned_projects.into_iter().collect())).await
}

#[napi]
pub(crate) async fn set_project_pinned(data_dir: String, project: String, pinned: bool) -> Result<()> {
    let lease = Lease::acquire(data_dir).await?;
    lease.projects(move |lease| {
        if pinned {
            crate::notes::require_project(lease, &omgui_projects::FileSettingsStore::in_data_dir(lease.data_dir()), &project)?;
        }
        edit_pins(lease.data_dir(), true, |pins| if pinned { pins.insert(project) } else { pins.remove(&project) })
    }).await
}

pub(crate) fn edit_sidebar_project(
    data_dir: &Path, from: &str, to: Option<&str>, edit: impl FnOnce() -> Result<()>,
) -> Result<()> {
    if to == Some(from) { return edit(); }
    let _lock = EDITS.lock().expect("preferences edit lock poisoned");
    let (snapshot, config) = pin_config(data_dir)?;
    let mut pins = config.pinned_projects;
    let was_pinned = pins.remove(from);
    let changed = match to {
        Some(to) if was_pinned => { pins.insert(to.to_owned()); true }
        Some(to) => pins.remove(to),
        None => was_pinned,
    };
    edit()?;
    if changed { write_pins(snapshot, true, pins)?; }
    Ok(())
}

fn pin_config(data_dir: &Path) -> Result<(Snapshot, Config)> {
    let store = store(data_dir)?;
    let snapshot = Snapshot::load(store.path()).map_err(|e| operation_error("Read app config", e))?;
    Ok((snapshot, load(&store)?))
}

fn write_pins(snapshot: Snapshot, project: bool, pins: BTreeSet<String>) -> Result<()> {
    let key = if project { "pinned_projects" } else { "pinned" };
    let item = (!pins.is_empty()).then(|| value(pins.into_iter().collect::<Array>()));
    write_setting(snapshot, &[key], item)
}

fn edit_pins(data_dir: &Path, project: bool, edit: impl FnOnce(&mut BTreeSet<String>) -> bool) -> Result<()> {
    let _lock = EDITS.lock().expect("preferences edit lock poisoned");
    let (snapshot, config) = pin_config(data_dir)?;
    let mut pins = if project { config.pinned_projects } else { config.pinned };
    if edit(&mut pins) { write_pins(snapshot, project, pins)?; }
    Ok(())
}

pub(crate) fn edit_app_config<R>(data_dir: &Path, change: impl FnOnce(&mut Config) -> R) -> Result<R> {
    let _edit = EDITS.lock().expect("preferences edit lock poisoned");
    let store = store(data_dir)?;
    store.edit(change).map_err(|e| operation_error("Save app config", e))
}

#[napi]
pub(crate) async fn preferences_tools(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    blocking(move || {
        let config = load(&store(lease.data_dir())?)?;
        // Do not send commands, environment variables, HTTP headers or credentials to the renderer.
        let servers: Vec<_> = config.mcp_servers.iter().map(|(name, server)| serde_json::json!({"name": name, "enabled": server.enabled})).collect();
        let remote_hosts: Vec<_> = config.remote_hosts.keys().collect();
        encode(serde_json::json!({"servers": servers, "remoteHosts": remote_hosts}))
    }).await
}

#[derive(Serialize, Deserialize, PartialEq, Eq)]
#[serde(deny_unknown_fields)]
struct Selectors { candidates: Vec<String>, fallbacks: Vec<String> }

#[derive(Serialize)]
#[serde(untagged)]
enum Role<'a> {
    Editable { role: &'a str, #[serde(flatten)] selectors: Selectors },
    Invalid { role: &'a str, error: String },
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct RoleEdit { role: String, before: Selectors, after: Selectors }

pub(crate) fn omp_launch(lease: &Lease) -> Result<OmpLaunch> {
    let config = load(&store(lease.data_dir())?)?;
    let executable = config.harness.executable(omp::HARNESS).unwrap_or_else(|| Path::new("omp"));
    Ok(OmpLaunch { executable: executable.to_path_buf().into(), ..OmpLaunch::default() })
}

async fn omp_config(launch: &OmpLaunch) -> Result<(PathBuf, OmpConfig)> {
    let files = launch.resolve().await.map_err(|e| operation_error("Locate omp configs", e))?;
    let path = files.config();
    blocking(move || {
        entry(&path, false).map_err(|e| operation_error("Check omp config", e))?;
        let config = OmpConfig::load(&path).map_err(|e| operation_error("Read omp config", e))?;
        Ok((path, config))
    }).await
}

fn role_candidates(config: &OmpConfig, role: &str, candidates: &[Selector]) -> Result<Selectors> {
    let fallbacks = config.fallback_chain(role).map_err(|e| operation_error("Read model fallback chain", e))?.unwrap_or_default();
    let render = |selectors: &[Selector]| selectors.iter().map(ToString::to_string).collect();
    Ok(Selectors { candidates: render(candidates), fallbacks: render(&fallbacks) })
}

#[napi]
pub(crate) async fn preferences_model_roles(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let (_, config) = omp_config(&omp_launch(&lease)?).await?;
    let assigned = config.model_roles().map_err(|e| operation_error("Read model roles", e))?;
    let mut inventory = BTreeMap::<&str, &[Selector]>::new();
    for role in BUILTIN_ROLES.into_iter().chain(config.fallback_roles()) {
        inventory.insert(role, &[]);
    }
    for assignment in &assigned {
        inventory.insert(&assignment.role, &assignment.candidates);
    }
    // A broken retry policy has no editable baseline, but only for its own role.
    let roles = inventory.into_iter().map(|(role, candidates)| {
        match role_candidates(&config, role, candidates) {
            Ok(selectors) => Role::Editable { role, selectors },
            Err(error) => Role::Invalid { role, error: error.reason },
        }
    });
    encode(roles.collect::<Vec<_>>())
}

#[napi]
pub(crate) async fn preferences_edit_model_role(data_dir: String, input: String) -> Result<()> {
    let lease = Lease::acquire(data_dir).await?;
    let RoleEdit { role, before, after } = decode(&input)?;
    validate_role_name(&role).map_err(|e| operation_error("Validate model role", e))?;
    if role.len() > 64 { return Err(Error::from_reason("Model role must be at most 64 bytes")); }
    let launch = omp_launch(&lease)?;
    let (path, mut config) = omp_config(&launch).await?;
    let current = config.model_role(&role).map_err(|e| operation_error("Read model role", e))?;
    let candidates = current.map(|r| r.candidates).unwrap_or_default();
    if role_candidates(&config, &role, &candidates)? != before {
        return Err(Error::from_reason("This model role changed on disk. Refresh it before editing."));
    }
    let parse = |selectors: &[String]| -> Result<Vec<Selector>> {
        if selectors.len() > 64 { return Err(Error::from_reason("Too many model selectors")); }
        selectors.iter().map(|s| Selector::parse_launch(s).map_err(|e| operation_error("Validate model selector", e))).collect()
    };
    if before.candidates != after.candidates {
        let changed = if after.candidates.is_empty() { config.clear_model_role(&role).map(drop) }
            else { config.set_model_role(&role, &parse(&after.candidates)?) };
        changed.map_err(|e| operation_error("Edit model role", e))?;
    }
    if before.fallbacks != after.fallbacks {
        let changed = if after.fallbacks.is_empty() { config.clear_fallback_chain(&role).map(drop) }
            else { config.set_fallback_chain(&role, &parse(&after.fallbacks)?) };
        changed.map_err(|e| operation_error("Edit model fallbacks", e))?;
    }
    if !config.is_edited() { return Ok(()); }
    config.validate(&OmpSettingsValidator::new(launch.executable)).await.map_err(|e| operation_error("Validate omp config", e))?;
    blocking(move || {
        let _edit = EDITS.lock().expect("preferences edit lock poisoned");
        entry(&path, false).map_err(|e| operation_error("Check omp config", e))?;
        config.save().map_err(|e| operation_error("Save omp config", e))
    }).await
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::runtime::test_host::{response, with_workspace};
    use serde_json::json;

    #[tokio::test]
    async fn project_rules_keep_line_endings_and_reject_stale_deletion() {
        with_workspace(async |dir| {
            let project = canonicalize(dir).unwrap();
            let folder = || Some(project.to_str().unwrap().to_owned());
            let error = preferences_documents(dir.into(), Some("relative".into()), "rules".into()).await.unwrap_err();
            assert!(error.reason.contains("project folder must be absolute"));

            let key = json!({"kind": "rules", "scope": "project", "name": "review.md"});
            let create = json!({"key": key, "text": "First\r\n"});
            let created = response(preferences_edit_rule(dir.into(), folder(), create.to_string()).await);
            let edit = json!({"key": key, "revision": created["revision"], "text": "Second\nLine\n"});
            let saved = response(preferences_edit_rule(dir.into(), folder(), edit.to_string()).await);
            assert_ne!(created["revision"], saved["revision"]);
            let delete = json!({"key": key, "revision": created["revision"]});
            let error = preferences_edit_rule(dir.into(), folder(), delete.to_string()).await.unwrap_err();
            assert!(error.reason.contains("changed on disk"));
            let read = response(preferences_read_document(dir.into(), folder(), key.to_string()).await);
            assert_eq!(read["text"], "Second\r\nLine\r\n");
            assert_eq!(read["revision"], saved["revision"]);
        }).await;
    }

    #[tokio::test]
    async fn settings_preserve_tool_configuration_without_exposing_launch_details() {
        with_workspace(async |dir| {
            let config = Path::new(dir).join("config.toml");
            let contents = format!("version = {CURRENT_VERSION}\n[mcp_servers.review]\ncommand = 'local-tool'\nargs = ['private']\nenabled = false\n");
            fs::write(&config, contents).unwrap();
            let change = |value| json!({"kind": "chatLineLength", "value": value}).to_string();
            let edited = response(preferences_edit_setting(dir.into(), change(480)).await);
            assert_eq!(edited["chatLineLength"], 480);
            let error = preferences_edit_setting(dir.into(), change(481)).await.unwrap_err();
            assert!(error.reason.contains("between 20 and 480"));
            assert_eq!(response(preferences_settings(dir.into()).await)["chatLineLength"], 480);
            let tools = response(preferences_tools(dir.into()).await);
            assert_eq!(tools, json!({"servers": [{"name": "review", "enabled": false}], "remoteHosts": []}));
            assert!(fs::read_to_string(config).unwrap().contains("args = ['private']"));
        }).await;
    }

    #[tokio::test]
    async fn project_and_session_pins_are_independent_even_with_the_same_name() {
        with_workspace(async |dir| {
            let root = Path::new(dir);
            let folder = root.join("review");
            fs::create_dir(&folder).unwrap();
            let store = omgui_projects::FileSettingsStore::in_data_dir(root);
            let name = store.register_folder(&folder, &BTreeSet::new()).unwrap();
            set_project_pinned(dir.into(), name.clone(), true).await.unwrap();
            set_session_pinned(dir.into(), name.clone(), true).await.unwrap();
            set_session_pinned(dir.into(), name.clone(), false).await.unwrap();
            assert!(list_session_pins(dir.into()).await.unwrap().is_empty());
            assert_eq!(list_project_pins(dir.into()).await.unwrap(), [name.clone()]);
            set_session_pinned(dir.into(), name.clone(), true).await.unwrap();
            set_project_pinned(dir.into(), name.clone(), false).await.unwrap();
            assert!(list_project_pins(dir.into()).await.unwrap().is_empty());
            assert_eq!(list_session_pins(dir.into()).await.unwrap(), [name]);
        }).await;
    }

    #[tokio::test]
    async fn model_role_edits_validate_names_before_locating_omp() {
        with_workspace(async |dir| {
            fs::write(Path::new(dir).join("config.toml"), "[").unwrap();
            let selectors = json!({"candidates": [], "fallbacks": []});
            let input = json!({"role": "../role", "before": selectors, "after": selectors});
            let error = preferences_edit_model_role(dir.into(), input.to_string()).await.unwrap_err();
            assert!(error.reason.starts_with("Validate model role:"));
            let error = preferences_model_roles(dir.into()).await.unwrap_err();
            assert!(error.reason.starts_with("Read app config:"));
        }).await;
    }
}
