use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use omgui_bus::{Authorize, JournalOptions, NodeKey, Store};
use omgui_contracts::harness::{Adapter, Availability, AvailabilityStatus, Feature, HarnessTraits};
use omgui_harness::account_support::SystemUrlOpener;
use omgui_harness::omp::{OmpProgram, OneShot};
use omgui_harness::omp::account::{OmpAccount, OmpLaunch, OmpService, OmpSettingsValidator};
use omgui_harness::registry::{self, HARNESSES, HarnessEnv};
use omgui_models::service::{Backend, FilesSource, OMP};
use omgui_projects::Summarizers;
use omgui_session::library::Library;
use omgui_settings::app::ConfigStore;
use omgui_settings::models::login::UrlOpener;
use omgui_trust::{KeySource, NodeIdentity, load_app_identity};
use omgui_util::error::Result;

pub const CHECKING: &str = "checking…";

pub struct NodeServices {
    pub identity: NodeIdentity,
    pub key: String,
    pub label: String,
    pub key_source: KeySource,
    pub grants: Arc<omgui_trust::GrantStore>,
    pub mcp: omgui_mcp::Manager,
}

impl NodeServices {
    pub fn open(identity: NodeIdentity, label: String, key_source: KeySource, data: &Path) -> Result<Self, String> {
        std::fs::create_dir_all(data).map_err(|error| format!("Can't create the data directory {}: {error}", data.display()))?;
        let grants_path = data.join("grants.db");
        let grants = omgui_trust::GrantStore::open(&grants_path).map_err(|error| format!("Can't open the grant store {}: {error}", grants_path.display()))?;
        let mcp = omgui_mcp::Manager::new(omgui_mcp::Options::default()).map_err(|error| format!("Can't set up the MCP client: {error}"))?;
        let key = identity.public_key().to_string();
        Ok(Self { identity, key, label, key_source, grants: Arc::new(grants), mcp })
    }

    pub fn bus_key(&self) -> NodeKey { self.identity.public_key().into() }
}

#[derive(Clone, Debug)]
pub struct Dirs {
    pub data: PathBuf,
    pub sessions: PathBuf,
    pub boards: PathBuf,
    pub jams: PathBuf,
    pub omp: PathBuf,
}

impl Dirs {
    pub fn new(data: PathBuf) -> Self {
        Self { sessions: data.join("sessions"), boards: data.join("boards"), jams: data.join("jams"), omp: data.join("omp"), data }
    }

    /// The app-owned private folder a delegated child's harness keeps its state in (`SessionConfig::private_dir`).
    pub fn delegated_harness(&self, session: &str) -> PathBuf { self.data.join("delegated-harness").join(session) }

    /// Resolve a legacy data directory before anything creates the new one.
    pub fn locate() -> (Self, Vec<String>) {
        let mut warnings = Vec::new();
        let base = omgui_util::fs::data_dir("omgui").and_then(|dir| dir.parent().map(Path::to_path_buf)).unwrap_or_else(std::env::temp_dir);
        let data = base.join("omgui");
        let data = match omgui_util::fs::migrate_data_dir(&base, "loa", "omgui") {
            Ok(_) => data,
            // Another launcher can finish the rename between our check and rename.
            Err(_) if data.is_dir() => data,
            Err(error) => {
                let old = base.join("loa");
                warnings.push(format!("Can't move {} to {} ({error}); still using the old folder", old.display(), data.display()));
                old
            }
        };
        (Self::new(data), warnings)
    }
}

pub struct Harness {
    pub id: String,
    pub label: String,
    pub adapter: Arc<dyn Adapter>,
    pub available: bool,
    pub detail: Option<String>,
    pub executable: Option<PathBuf>,
    pub configured: Option<PathBuf>,
    pub availability: Option<Availability>,
    pub traits: HarnessTraits,
    pub program: &'static str,
}

#[derive(Default)]
pub struct Harnesses {
    pub list: Vec<Harness>,
}

impl Harnesses {
    pub fn add(&mut self, harness: Harness) {
        match self.list.iter_mut().find(|listed| listed.id == harness.id) {
            Some(listed) => *listed = harness,
            None => self.list.push(harness),
        }
    }

    pub fn set_availability(&mut self, id: &str, availability: Availability) {
        let Some(harness) = self.list.iter_mut().find(|harness| harness.id == id) else { return };
        if availability.status != AvailabilityStatus::Unknown {
            harness.available = availability.is_ready();
            harness.executable.clone_from(&availability.executable);
        }
        harness.detail.clone_from(&availability.detail);
        harness.availability = Some(availability);
    }

    pub fn get(&self, id: &str) -> Option<&Harness> { self.list.iter().find(|harness| harness.id == id) }
    pub fn has(&self, id: &str, feature: Feature) -> bool { self.get(id).is_some_and(|harness| harness.adapter.capabilities().has(feature)) }
    pub fn adapter(&self, id: &str) -> Option<Arc<dyn Adapter>> { self.get(id).map(|harness| Arc::clone(&harness.adapter)) }
    pub fn runnable(&self, id: &str) -> Option<Arc<dyn Adapter>> { self.get(id).filter(|harness| harness.available).map(|harness| Arc::clone(&harness.adapter)) }
    pub fn program(&self, id: &str) -> PathBuf {
        self.get(id).and_then(|harness| harness.executable.clone().or_else(|| harness.configured.clone())).unwrap_or_else(|| PathBuf::from(registry::find(id).map_or(id, |row| row.executable)))
    }
    pub fn traits(&self, id: &str) -> HarnessTraits { self.get(id).map(|harness| harness.traits).unwrap_or_default() }
    pub fn label<'a>(&'a self, id: &'a str) -> &'a str { self.get(id).map_or(id, |harness| harness.label.as_str()) }
    pub fn roles_id(&self) -> &str { self.list.iter().find(|harness| harness.traits.has_roles).map_or("", |harness| harness.id.as_str()) }

    pub fn default_id(&self) -> Option<String> {
        let available = || self.list.iter().filter(|harness| harness.available);
        available().find(|harness| harness.traits.has_roles).or_else(|| available().next()).map(|harness| harness.id.clone())
    }

    pub fn detect(node: &str, omp_dir: &Path) -> Self {
        let mut harnesses = Self::default();
        for row in HARNESSES {
            harnesses.register(row, &env(node, omp_dir), None);
        }
        harnesses
    }

    pub fn add_adapter(&mut self, adapter: Arc<dyn Adapter>, label: &str, available: bool, detail: Option<String>, executable: Option<PathBuf>) {
        let id = adapter.harness().to_owned();
        let known = registry::find(&id);
        let (traits, program) = (known.map(|row| row.traits).unwrap_or_default(), known.map_or("", |row| row.program));
        self.add(Harness { id, label: label.to_owned(), adapter, available, detail, executable, configured: None, availability: None, traits, program });
    }

    pub fn set_executable(&mut self, id: &str, executable: Option<PathBuf>, node: &str, omp_dir: &Path) -> bool {
        let Some(row) = registry::find(id) else { return false };
        self.register(row, &env(node, omp_dir), executable);
        true
    }

    pub fn set_executables(&mut self, executables: &BTreeMap<String, PathBuf>, node: &str, omp_dir: &Path) {
        for (id, executable) in executables {
            self.set_executable(id, Some(executable.clone()), node, omp_dir);
        }
    }

    fn register(&mut self, row: &registry::Harness, env: &HarnessEnv, executable: Option<PathBuf>) {
        let default = Some(row.executable).filter(|executable| !executable.is_empty()).map(PathBuf::from);
        let program = executable.clone().or(default).filter(|_| !row.traits.server_url);
        let found = program.as_deref().and_then(omgui_util::exec::which);
        self.add_adapter((row.build)(env, executable.clone()), row.label, found.is_some(), Some(CHECKING.to_owned()), found);
        if let Some(harness) = self.list.iter_mut().find(|harness| harness.id == row.id) {
            harness.configured = executable;
        }
    }
}

fn env(node: &str, omp_dir: &Path) -> HarnessEnv { HarnessEnv { node: node.to_owned(), omp_dir: omp_dir.to_owned() } }

pub fn models_parts(launch: OmpLaunch, harnesses: &Harnesses) -> omgui_models::service::Parts {
    let rpc = Arc::new(OmpService::new(launch.clone()));
    let omp_account = Arc::new(OmpAccount { rpc: rpc.clone(), opener: Arc::new(SystemUrlOpener), launch: launch.clone() });
    let accounts = HARNESSES.iter().filter_map(|row| (row.account)(harnesses.get(row.id).and_then(|harness| harness.executable.clone()))).collect();
    omgui_models::service::Parts { rpc, omp_account, validator: Arc::new(OmpSettingsValidator::new(launch.executable.clone())), files: FilesSource::Resolve(Arc::new(launch)), harnesses: accounts }
}

/// Background calls (digests, compaction, the turn advisor) through a role alias such as
/// `@smol` run at low thinking: the role's effort is set for chat, and at
/// `:max` a 24k-character digest outlasts the one-shot timeout. A concrete
/// model keeps whatever effort its selector names.
pub fn small_model(oneshot: OneShot) -> Summarizers {
    Arc::new(move |model| {
        let model = oneshot.pick(model).to_owned();
        let name = model.trim_start_matches('@').to_owned();
        let oneshot = oneshot.clone().with_model(model.clone());
        let oneshot = if model.starts_with('@') { oneshot.with_thinking("low") } else { oneshot };
        (oneshot.summarize(), Some(name))
    })
}

pub struct Services {
    pub node: NodeServices,
    pub dirs: Dirs,
    pub config: ConfigStore,
    pub workspace: PathBuf,
    pub library: Arc<Library>,
    pub boards: omgui_jam::board::Boards,
    pub harnesses: Harnesses,
    pub models: Backend,
    pub omp_program: OmpProgram,
    pub summarizer: Summarizers,
    pub home: PathBuf,
    pub opener: Arc<dyn UrlOpener>,
    pub peer: omgui_p2p::NodeSlot,
    pub netd: omgui_p2p::NetdSlot,
}

pub struct Parts {
    pub harnesses: Harnesses,
    pub models: omgui_models::service::Parts,
    pub omp_program: OmpProgram,
    pub summarizer: Summarizers,
    pub home: PathBuf,
    pub opener: Arc<dyn UrlOpener>,
}

impl Services {
    pub fn load(dirs: Dirs, mut warnings: Vec<String>) -> Result<(Self, Vec<String>), String> {
        let (identity, source) = match load_app_identity(&dirs.data) {
            Ok(loaded) => loaded,
            Err(error) => {
                warnings.push(format!("Neither the OS keychain nor the key file works ({error}); this node uses a temporary key until restart"));
                let identity = NodeIdentity::generate().map_err(|error| format!("Can't create a node key: {error}"))?;
                (identity, KeySource::Memory { reason: error.to_string() })
            }
        };
        let node = NodeServices::open(identity, hostname(), source, &dirs.data)?;
        let workspace = starting_folder(std::env::args().nth(1), std::env::temp_dir());
        let mut harnesses = Harnesses::detect(&node.key, &dirs.omp);
        if let Ok(config) = ConfigStore::in_dir(&dirs.data).load() {
            harnesses.set_executables(&config.harness.executables, &node.key, &dirs.omp);
        }
        let omp_program = OmpProgram::from(harnesses.program(OMP));
        let launch = OmpLaunch { executable: omp_program.clone(), cwd: Some(workspace.clone()), env: Vec::new() };
        let models = models_parts(launch, &harnesses);
        let summarizer = small_model(OneShot::with_program(omp_program.clone(), dirs.data.clone()));
        let home = omgui_util::fs::home().unwrap_or_else(|| PathBuf::from("."));
        let parts = Parts { harnesses, models, omp_program, summarizer, home, opener: Arc::new(SystemUrlOpener) };
        Ok((Self::assemble(node, dirs, workspace, parts)?, warnings))
    }

    pub fn assemble(node: NodeServices, dirs: Dirs, workspace: PathBuf, parts: Parts) -> Result<Self, String> {
        let store = Store::new(&dirs.sessions, JournalOptions::default()).map_err(|error| format!("Can't open the session store {}: {error}", dirs.sessions.display()))?;
        let boards = omgui_jam::board::Boards::open(&dirs.boards).map_err(|error| format!("Can't open the board store {}: {error}", dirs.boards.display()))?;
        let peer = omgui_p2p::NodeSlot::default();
        let netd = omgui_p2p::NetdSlot::default();
        let library = Arc::new(Library::new(store, node.bus_key(), Arc::new(peer.authorizer()) as Arc<dyn Authorize>));
        let Parts { harnesses, models, omp_program, summarizer, home, opener } = parts;
        let config = ConfigStore::in_dir(&dirs.data);
        Ok(Self { node, dirs, config, workspace, library, boards, harnesses, models: Backend::new(models), omp_program, summarizer, home, opener, peer, netd })
    }
}

pub fn hostname() -> String {
    ["/proc/sys/kernel/hostname", "/etc/hostname"]
        .into_iter()
        .filter_map(|path| std::fs::read_to_string(path).ok())
        .chain(["HOSTNAME", "COMPUTERNAME"].into_iter().filter_map(|key| std::env::var(key).ok()))
        .map(|name| name.trim().to_owned())
        .find(|name| !name.is_empty())
        .unwrap_or_else(|| "this device".to_owned())
}

pub fn starting_folder(arg: Option<String>, temp: PathBuf) -> PathBuf {
    arg.map(PathBuf::from).filter(|path| path.is_dir()).and_then(|path| path.canonicalize().ok()).unwrap_or(temp)
}
