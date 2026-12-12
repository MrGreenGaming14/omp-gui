use std::collections::HashMap;
use std::path::Path;
use std::sync::{Arc, Mutex};
use std::time::{Duration, SystemTime};

use futures::future::join_all;
use omgui_contracts_account::{CommandSpec, HarnessAccount, LoginControl, LoginKind, LoginStrategy, LoginUpdate, SignInMethod, SignInState};
use omgui_settings::models::config::OmpConfig;
use omgui_settings::models::files::{OmpFiles, OmpFilesResolver, SettingsValidator};
use omgui_settings::models::keys::{self, KeySource};
use omgui_settings::models::login::{Auth, Credential, OmpProviderAccount, ProviderEntry, ProviderKey, Removal};
use omgui_settings::models::models_yml::ModelsYml;
use omgui_settings::models::rpc::{self, LoginProvider, OmpRpc};
use omgui_settings::models::selector::{Catalog, ModelInfo, ModelRef, RoleAssignment, Selector};
use omgui_settings::models::settings::{self, HarnessModel, ModelSettings, Section, ValidationError};
use omgui_settings::models::workflows::{Workflow, WorkflowFiles, WorkflowSnapshot};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use omgui_util::workload::{Owner, track_tokio};
use tokio::sync::OnceCell;
use tokio::sync::mpsc::{self, UnboundedReceiver, UnboundedSender, unbounded_channel};
use tokio::time::{Instant, timeout, timeout_at};

pub const OMP: &str = "omp";
const ACCOUNT_LOOKUP_TIMEOUT: Duration = Duration::from_secs(10);

pub enum FilesSource {
    Fixed(OmpFiles),
    Resolve(Arc<dyn OmpFilesResolver>),
}

pub struct Parts {
    pub rpc: Arc<dyn OmpRpc>,
    pub omp_account: Arc<dyn OmpProviderAccount>,
    pub files: FilesSource,
    pub validator: Arc<dyn SettingsValidator>,
    pub harnesses: Vec<Arc<dyn HarnessAccount>>,
}

#[derive(Clone, PartialEq, Eq)]
pub struct SubscriptionAccount {
    pub provider: String,
    pub service: String,
    pub account: Option<String>,
    pub credential_id: Option<i64>,
}

impl std::fmt::Debug for SubscriptionAccount {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result { f.write_str("SubscriptionAccount(..)") }
}

/// Read signed-in subscriptions using the configured OMP RPC and native account mechanisms.
pub async fn subscription_accounts(rpc: &dyn OmpRpc, harnesses: &[Arc<dyn HarnessAccount>]) -> Vec<SubscriptionAccount> {
    let native = join_all(harnesses.iter().map(|harness| async move {
        let Ok(SignInState::SignedIn { method: SignInMethod::Subscription, account }) =
            timeout(ACCOUNT_LOOKUP_TIMEOUT, harness.sign_in_state()).await else { return None };
        Some(SubscriptionAccount {
            provider: format!("native:{}", harness.id()),
            service: format!("{} (native)", harness.name()),
            account,
            credential_id: None,
        })
    }));
    let (mut subscriptions, native) = tokio::join!(omp_subscription_accounts(rpc), native);
    subscriptions.extend(native.into_iter().flatten());
    subscriptions
}

async fn omp_subscription_accounts(rpc: &dyn OmpRpc) -> Vec<SubscriptionAccount> {
    let deadline = Instant::now() + ACCOUNT_LOOKUP_TIMEOUT;
    let Ok(Ok(providers)) = timeout_at(deadline, rpc.get_login_providers()).await else { return Vec::new() };
    let accounts = join_all(providers.into_iter().filter(|provider| provider.authenticated).map(|provider| async move {
        let Ok(Ok(accounts)) = timeout_at(deadline, rpc.get_logout_accounts(&provider.id)).await else { return None };
        Some((provider, accounts))
    })).await;
    accounts.into_iter().flatten().flat_map(|(provider, accounts)| {
        // The active flag marks the preferred credential, not the only usable one.
        accounts.into_iter().filter_map(move |account| {
            (account.provider == provider.id && account.kind == "oauth").then(|| SubscriptionAccount {
                provider: account.provider,
                service: provider.name.clone(),
                account: (!account.label.trim().is_empty()).then_some(account.label),
                credential_id: Some(account.credential_id),
            })
        })
    }).collect()
}

/// An edit loads only its own section; the returned view uses the same discovery.
pub struct SettingsLoad {
    pub settings: ModelSettings,
    pub documents: SettingsDocuments,
    available: Vec<rpc::ModelInfo>,
}

pub struct SettingsDocuments {
    pub stamp: SettingsStamp,
    config: OmpConfig,
    models: ModelsYml,
}

impl SettingsDocuments {
    pub fn read(files: &OmpFiles) -> Result<Self, ValidationError> {
        let err = |location: &str, error: Error| ValidationError { location: location.into(), message: error.to_string() };
        let stamp = SettingsStamp::of(files);
        let config = OmpConfig::load(&files.config()).map_err(|e| err("config.yml", e))?;
        let models = ModelsYml::load(&files.models()).map_err(|e| err("models.yml", e))?;
        // Preserve selector diagnostics before checking the revision. Preferences owns edits to roles.
        let role_error = |e| err("Model settings", e);
        for assignment in config.model_roles().map_err(role_error)? {
            config.fallback_chain(&assignment.role).map_err(role_error)?;
        }
        Ok(Self { stamp, config, models })
    }

    pub fn files(&self) -> [&omgui_util::fs::Snapshot; 2] {
        [self.config.snapshot(), self.models.snapshot()]
    }
}

/// When omp's `config.yml` and `models.yml` last changed, as the editor tab watches its file.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SettingsStamp {
    pub config: Option<(SystemTime, u64)>,
    pub models: Option<(SystemTime, u64)>,
}

impl SettingsStamp {
    pub fn of(files: &OmpFiles) -> Self {
        let read = |path: &Path| std::fs::metadata(path).ok().and_then(|meta| meta.modified().ok().map(|modified| (modified, meta.len())));
        Self { config: read(&files.config()), models: read(&files.models()) }
    }
}

struct Inner {
    parts: Parts,
    resolved: OnceCell<OmpFiles>,
    login_providers: Mutex<Vec<LoginProvider>>,
    logins: Mutex<HashMap<ProviderKey, UnboundedSender<LoginControl>>>,
}

#[derive(Clone)]
pub struct Backend(Arc<Inner>);

impl std::fmt::Debug for Backend {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("Backend")
    }
}

impl Backend {
    pub fn new(parts: Parts) -> Self {
        Self(Arc::new(Inner {
            parts,
            resolved: OnceCell::new(),
            login_providers: Mutex::default(),
            logins: Mutex::default(),
        }))
    }

    pub async fn files(&self) -> Result<OmpFiles> {
        match &self.0.parts.files {
            FilesSource::Fixed(files) => Ok(files.clone()),
            FilesSource::Resolve(resolver) => self.0.resolved.get_or_try_init(|| resolver.resolve()).await.cloned(),
        }
    }

    pub async fn load_workflows(&self) -> Result<(Vec<Workflow>, WorkflowSnapshot)> {
        WorkflowFiles::new(&self.files().await?).load()
    }

    pub async fn save_workflow(&self, workflow: &Workflow, previous_role: Option<&str>, snapshot: &WorkflowSnapshot) -> Result<()> {
        WorkflowFiles::new(&self.files().await?).save(workflow, previous_role, snapshot, self.validator()).await
    }

    pub async fn delete_workflow(&self, role: &str, snapshot: &WorkflowSnapshot) -> Result<()> {
        WorkflowFiles::new(&self.files().await?).delete(role, snapshot, self.validator()).await
    }

    fn validator(&self) -> &dyn SettingsValidator {
        self.0.parts.validator.as_ref()
    }

    fn harness(&self, id: &str) -> Result<&Arc<dyn HarnessAccount>> {
        self.0.parts.harnesses.iter().find(|h| h.id() == id).ok_or_else(|| Error::new(Errc::NotFound, format!("unknown harness {id}")))
    }

    async fn refresh_login_providers(&self) -> Result<Vec<LoginProvider>> {
        let providers = self.0.parts.rpc.get_login_providers().await?;
        *self.0.login_providers.locked() = providers.clone();
        Ok(providers)
    }

    async fn provider_names(&self) -> HashMap<String, String> {
        if self.0.login_providers.locked().is_empty() {
            let _ = self.refresh_login_providers().await;
        }
        self.0.login_providers.locked().iter().map(|p| (p.id.clone(), p.name.clone())).collect()
    }

    pub async fn providers(&self) -> Vec<ProviderEntry> {
        let mut entries = Vec::new();
        match self.refresh_login_providers().await {
            Ok(mut providers) => {
                let rank = |p: &LoginProvider| if p.authenticated { 0 } else if p.available { 1 } else { 2 };
                providers.sort_by(|a, b| rank(a).cmp(&rank(b)).then_with(|| a.name.to_lowercase().cmp(&b.name.to_lowercase())));
                entries.extend(providers.into_iter().map(|provider| ProviderEntry {
                    removal: Removal::Listed,
                    key: ProviderKey::new(OMP, &provider.id),
                    name: provider.name,
                    harness_name: OMP.to_owned(),
                    auth: match (provider.authenticated, provider.available) {
                        (true, _) => Auth::Login { signed_in: true, account: None },
                        (false, true) => Auth::Login { signed_in: false, account: None },
                        (false, false) => Auth::Unavailable { reason: "omp offers no sign in for this provider now".into() },
                    },
                }));
            }
            Err(error) => entries.push(ProviderEntry {
                removal: Removal::Unsupported,
                key: ProviderKey::new(OMP, OMP),
                name: OMP.into(),
                harness_name: OMP.to_owned(),
                auth: Auth::Unavailable { reason: error.msg },
            }),
        }
        entries.extend(self.api_key_rows().await);
        for harness in &self.0.parts.harnesses {
            let (auth, removal) = match harness.sign_in_state().await {
                SignInState::SignedIn { method, account } => {
                    let removal = harness.logout_command().map_or(Removal::Unsupported, |_| Removal::Command(method));
                    (Auth::Login { signed_in: true, account }, removal)
                }
                SignInState::SignedOut => (Auth::Login { signed_in: false, account: None }, Removal::Unsupported),
                SignInState::Unknown { reason } => (Auth::Unavailable { reason }, Removal::Unsupported),
            };
            entries.push(ProviderEntry { removal, key: ProviderKey::new(harness.id(), harness.id()), name: harness.name().into(), harness_name: harness.name().into(), auth });
        }
        entries
    }

    pub async fn subscription_accounts(&self) -> Vec<SubscriptionAccount> {
        subscription_accounts(self.0.parts.rpc.as_ref(), &self.0.parts.harnesses).await
    }

    async fn api_key_rows(&self) -> Vec<ProviderEntry> {
        let Ok(files) = self.files().await else { return Vec::new() };
        let Ok(models) = ModelsYml::load(&files.models()) else { return Vec::new() };
        let oauth: Vec<String> = self.0.login_providers.locked().iter().map(|p| p.id.clone()).collect();
        let source = |provider: &str| keys::credential_source(&models, provider, keys::builtin_environment_names(provider), &keys::env_present);
        let custom = models.providers().into_iter().filter(|e| (e.api_key.is_some() || e.base_url.is_some()) && !oauth.contains(&e.id)).map(|e| e.id);
        let builtin = keys::listed_builtins().filter(|p| !oauth.iter().any(|id| id.as_str() == *p) && models.provider(p).is_none() && matches!(source(*p), KeySource::Environment(_))).map(str::to_owned);
        custom
            .chain(builtin)
            .map(|provider| {
                let source = source(provider.as_str());
                let configured_via = source.configured_via();
                let instructions = keys::key_instructions(&provider, &source, keys::builtin_environment_names(&provider));
                ProviderEntry { removal: Removal::Unsupported, key: ProviderKey::new(OMP, &provider), name: provider, harness_name: "omp API keys".to_owned(), auth: Auth::ApiKey { configured_via, instructions } }
            })
            .collect()
    }

    pub fn login(&self, key: ProviderKey) -> UnboundedReceiver<LoginUpdate> {
        let (control_tx, controls) = unbounded_channel();
        let (updates, update_rx) = unbounded_channel();
        {
            let mut logins = self.0.logins.locked();
            logins.retain(|_, control| !control.is_closed());
            logins.insert(key.clone(), control_tx);
        }
        let backend = self.clone();
        tokio::spawn(async move { backend.run_login(key, controls, updates).await });
        update_rx
    }

    fn login_strategy(&self, key: &ProviderKey) -> Result<(Box<dyn LoginStrategy>, Option<Arc<dyn HarnessAccount>>)> {
        let unsupported = |e: &dyn std::fmt::Display| Error::new(Errc::Unsupported, e.to_string());
        if key.harness == OMP {
            let known = self.0.login_providers.locked().iter().find(|p| p.id == key.provider).cloned();
            let provider = known.unwrap_or_else(|| LoginProvider { id: key.provider.clone(), name: key.provider.clone(), available: true, authenticated: false });
            return Ok((self.0.parts.omp_account.login_provider(provider).map_err(|e| unsupported(&e))?, None));
        }
        let harness = self.harness(&key.harness)?.clone();
        Ok((harness.login(LoginKind::Browser).map_err(|e| unsupported(&e))?, Some(harness)))
    }

    async fn run_login(&self, key: ProviderKey, mut controls: UnboundedReceiver<LoginControl>, updates: UnboundedSender<LoginUpdate>) {
        let (strategy, harness) = match self.login_strategy(&key) {
            Ok(found) => found,
            Err(error) => {
                let _ = updates.send(LoginUpdate::Failed(error.msg));
                return;
            }
        };
        let (control_tx, control_rx) = mpsc::channel(16);
        let (update_tx, mut update_rx) = mpsc::channel(16);
        let run = strategy.run(control_rx, update_tx);
        let forward_controls = async move {
            while let Some(control) = controls.recv().await {
                if control_tx.send(control).await.is_err() {
                    break;
                }
            }
        };
        let run = async { tokio::select! { _ = run => (), _ = forward_controls => () } };
        let forward_updates = async {
            while let Some(mut update) = update_rx.recv().await {
                if matches!(update, LoginUpdate::Succeeded { .. })
                    && let Some(harness) = &harness
                    && !matches!(harness.sign_in_state().await, SignInState::SignedIn { .. })
                {
                    update = LoginUpdate::Failed(format!("{} still reports no sign in", harness.name()));
                }
                let _ = updates.send(update);
            }
        };
        tokio::join!(run, forward_updates);
    }

    pub fn submit_input(&self, key: &ProviderKey, text: String) {
        if let Some(control) = self.0.logins.locked().get(key) {
            let _ = control.send(LoginControl::SubmitInput(text));
        }
    }

    pub fn cancel(&self, key: &ProviderKey) {
        if let Some(control) = self.0.logins.locked().get(key) {
            let _ = control.send(LoginControl::Cancel);
        }
    }

    pub async fn credentials(&self, entry: &ProviderEntry) -> Result<Vec<Credential>> {
        let key = &entry.key;
        if key.harness == OMP {
            let accounts = self.0.parts.rpc.get_logout_accounts(&key.provider).await?;
            return Ok(accounts.into_iter().filter(|a| a.provider == key.provider).map(|a| Credential { id: Some(a.credential_id), label: a.label, detail: a.detail, active: a.active }).collect());
        }
        let (_, command) = self.logout_command(key)?;
        let Auth::Login { signed_in: true, account } = &entry.auth else { return Ok(Vec::new()) };
        Ok(vec![command_credential(account.as_deref(), &command)])
    }

    pub async fn sign_out(&self, entry: &ProviderEntry, credential: &Credential) -> Result<Option<String>> {
        let key = &entry.key;
        match (key.harness == OMP, credential.id) {
            (true, Some(id)) => {
                let current = self.credentials(entry).await?;
                if !current.iter().any(|c| c.id == Some(id) && c.label == credential.label && c.detail == credential.detail) {
                    return fail(Errc::InvalidArgument, "The stored sign in changed. Check the account again");
                }
                self.0.parts.rpc.logout(&key.provider, id).await
            }
            (false, None) => {
                let (harness, command) = self.logout_command(key)?;
                let (Removal::Command(method), Auth::Login { signed_in: true, account }) = (&entry.removal, &entry.auth) else {
                    return fail(Errc::InvalidArgument, "No confirmed command sign in");
                };
                let expected = SignInState::SignedIn { method: method.clone(), account: account.clone() };
                if harness.sign_in_state().await != expected {
                    return fail(Errc::InvalidArgument, "The active sign in changed. Check the account again");
                }
                let mut process = command.command();
                track_tokio(&mut process, Owner::Job(format!("{} sign-out", key.harness)))?;
                if let Err(error) = omgui_util::exec::run_checked(process).await {
                    return fail(Errc::Io, format!("`{}` failed: {error}", command_line(&command)));
                }
                Ok(match harness.sign_in_state().await {
                    SignInState::SignedIn { method, .. } => Some(method_name(method)),
                    SignInState::SignedOut | SignInState::Unknown { .. } => None,
                })
            }
            _ => fail(Errc::InvalidArgument, format!("{} has no such stored sign in", key.provider)),
        }
    }

    fn logout_command(&self, key: &ProviderKey) -> Result<(&Arc<dyn HarnessAccount>, CommandSpec)> {
        let harness = self.harness(&key.harness)?;
        match harness.logout_command() {
            Some(command) => Ok((harness, command)),
            None => fail(Errc::Unsupported, format!("{} has no sign out", harness.name())),
        }
    }

    pub async fn catalog(&self) -> Result<Catalog> {
        let config = OmpConfig::load(&self.files().await?.config())?;
        let available = self.0.parts.rpc.get_available_models().await?;
        catalog(&available, &config, &self.provider_names().await)
    }

    pub async fn load_settings(&self, documents: SettingsDocuments, section: Section) -> SettingsLoad {
        let available = self.0.parts.rpc.get_available_models().await.unwrap_or_default();
        let names = if matches!(section, Section::All | Section::Providers) { self.provider_names().await } else { HashMap::new() };
        let mut settings = settings::settings(&documents.config, &documents.models, &available, &names, section);
        if matches!(section, Section::All | Section::Harnesses) {
            settings.harnesses = self.harness_models();
        }
        SettingsLoad { settings, documents, available }
    }

    /// The current on-disk stamp, for detecting edits made outside the page.
    pub async fn settings_stamp(&self) -> Option<SettingsStamp> { self.files().await.ok().map(|files| SettingsStamp::of(&files)) }

    pub async fn save_settings(&self, loaded: SettingsLoad, settings: ModelSettings) -> Result<SettingsLoad, Vec<ValidationError>> {
        let err = |location: &str, message: String| vec![ValidationError { location: location.into(), message }];
        let SettingsDocuments { mut config, mut models, .. } = loaded.documents;
        let edited = settings::apply_settings(&mut config, &mut models, &loaded.settings, &settings)?;
        let (mut harness_edits, mut errors) = (Vec::new(), Vec::new());
        for after in &settings.harnesses {
            let (Some(before), Ok(harness)) = (loaded.settings.harnesses.iter().find(|b| b.harness == after.harness), self.harness(&after.harness)) else { continue };
            if before == after {
                continue;
            }
            match check_harness_model(harness.as_ref(), after) {
                Ok(()) => harness_edits.push((harness, before, after)),
                Err(message) => errors.push(ValidationError { location: harness.name().into(), message }),
            }
        }
        if !errors.is_empty() {
            return Err(errors);
        }
        if edited.config {
            config.validate(self.validator()).await.map_err(|e| err("config.yml", e.to_string()))?;
        }
        if edited.models {
            models.validate(self.validator()).await.map_err(|e| err("models.yml", e.to_string()))?;
        }
        if edited.config {
            config.save().map_err(|e| err("config.yml", e.to_string()))?;
        }
        if edited.models {
            models.save().map_err(|e| err("models.yml", e.to_string()))?;
        }
        for (harness, before, after) in harness_edits {
            write_harness_model(harness.as_ref(), before, after).map_err(|message| err(harness.name(), message))?;
        }
        drop((config, models));
        let names = self.provider_names().await;
        // Read back the files just written, so the page shows omp's canonical values, not our draft.
        let files = self.files().await.map_err(|e| err("Model settings", e.to_string()))?;
        let documents = SettingsDocuments::read(&files).map_err(|e| vec![e])?;
        let mut saved = settings::settings(&documents.config, &documents.models, &loaded.available, &names, Section::All);
        saved.harnesses = self.harness_models();
        Ok(SettingsLoad { settings: saved, documents, ..loaded })
    }

    fn harness_models(&self) -> Vec<HarnessModel> {
        let model = |h: &Arc<dyn HarnessAccount>| {
            let settings = h.read_model().ok()?;
            Some(HarnessModel {
                harness: h.id().to_owned(),
                name: h.name().to_owned(),
                config_path: h.config_path().map(|path| path.display().to_string()).unwrap_or_default(),
                model: settings.model.unwrap_or_default(),
                effort: settings.effort.unwrap_or_default(),
                efforts: h.efforts().iter().map(|e| (*e).to_owned()).collect(),
            })
        };
        self.0.parts.harnesses.iter().filter_map(model).collect()
    }
}

fn check_harness_model(harness: &dyn HarnessAccount, after: &HarnessModel) -> Result<(), String> {
    if after.model.chars().any(|c| c.is_whitespace() || c.is_control()) {
        return Err(format!("model `{}` must have no spaces", after.model));
    }
    if !after.effort.is_empty() && !harness.efforts().contains(&after.effort.as_str()) {
        return Err(format!("effort `{}` is not one of {}", after.effort, harness.efforts().join(", ")));
    }
    Ok(())
}

fn write_harness_model(harness: &dyn HarnessAccount, before: &HarnessModel, after: &HarnessModel) -> Result<(), String> {
    let mut settings = harness.read_model().map_err(|e| e.to_string())?;
    if before.model != after.model {
        settings.model = (!after.model.is_empty()).then(|| after.model.clone());
    }
    if before.effort != after.effort {
        settings.effort = (!after.effort.is_empty()).then(|| after.effort.clone());
    }
    harness.write_model(&settings).map_err(|e| e.to_string())
}

fn command_credential(account: Option<&str>, command: &CommandSpec) -> Credential {
    let command = command_line(command);
    let detail = match account {
        Some(_) => format!("The account is checked again before running `{command}`."),
        None => format!("`{command}` signs out whichever account is active when it runs."),
    };
    Credential { id: None, label: account.unwrap_or("Current CLI account").into(), detail, active: true }
}

fn command_line(command: &CommandSpec) -> String {
    let program = command.program.file_stem().map_or_else(|| command.program_name(), |name| name.to_string_lossy().into_owned());
    std::iter::once(program).chain(command.args.iter().cloned()).collect::<Vec<_>>().join(" ")
}

fn method_name(method: SignInMethod) -> String {
    match method {
        SignInMethod::Subscription => "a subscription".into(),
        SignInMethod::ApiKey => "an API key".into(),
        SignInMethod::ApiKeyHelper => "an API key helper".into(),
        SignInMethod::OAuthToken => "an OAuth token".into(),
        SignInMethod::ThirdParty => "a third-party provider".into(),
        SignInMethod::Other(method) => method,
    }
}

fn resolve_role(role: &str, roles: &HashMap<&str, &[Selector]>, available: &[rpc::ModelInfo], depth: usize) -> Option<ModelRef> {
    roles.get(role)?.iter().find_map(|candidate| match candidate {
        Selector::Model { model, .. } => available
            .iter()
            .find(|m| m.selector() == *model)
            .or_else(|| available.iter().find(|m| m.id == *model))
            .map(|m| ModelRef::new(&m.provider, &m.id)),
        Selector::Role { role, .. } if depth < 4 => resolve_role(role, roles, available, depth + 1),
        Selector::Role { .. } => None,
    })
}

fn catalog(available: &[rpc::ModelInfo], config: &OmpConfig, names: &HashMap<String, String>) -> Result<Catalog> {
    let assignments = config.model_roles()?;
    let roles: HashMap<&str, &[Selector]> = assignments.iter().map(|a| (a.role.as_str(), a.candidates.as_slice())).collect();
    let models = available
        .iter()
        .map(|m| ModelInfo { model: ModelRef::new(&m.provider, &m.id), name: m.name.clone(), provider_name: names.get(&m.provider).cloned().unwrap_or_default() })
        .collect();
    let roles = assignments.iter().filter_map(|a| Some(RoleAssignment { role: a.role.clone(), model: resolve_role(&a.role, &roles, available, 0)? })).collect();
    Ok(Catalog { models, roles })
}

#[cfg(test)]
mod tests;
