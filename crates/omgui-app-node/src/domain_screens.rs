use std::collections::BTreeMap;
use std::sync::Mutex;
use std::{fs, io};
use std::path::Path;

use napi::{Error, Result};
use napi_derive::napi;
use omgui_mcp::bridge::{self, OmpBridgeConfig};
use omgui_models::service::{Backend, SettingsDocuments, SettingsLoad};
use omgui_settings::models::{
    agents::{self, AgentDefinition, AgentFile, AgentSource, ModelSpec, Overwrite},
    models_yml::APIS,
    selector::{Selector, THINKING_LEVELS},
    settings::{CustomProvider, FieldKind, FieldValue, ModelOverride, ModelSettings, OverrideField, OVERRIDE_FIELDS, Section},
    workflows::{self, ManagedFields, RuleBlock, RoutingNote, Rules, Workflow, WorkflowSnapshot},
};
use serde::{Deserialize, Serialize, de::DeserializeOwned};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};

use crate::{accounts::models_backend, operation_error, preferences::omp_launch, runtime::{Lease, blocking}};

static SETTINGS_EDIT: tokio::sync::Mutex<()> = tokio::sync::Mutex::const_new(());
static AGENT_EDIT: Mutex<()> = Mutex::new(());

fn decode<T: DeserializeOwned>(input: &str) -> Result<T> {
    if input.len() > 768 * 1024 { return Err(Error::from_reason("Configuration edit is too large")); }
    serde_json::from_str(input).map_err(|err| operation_error("Read configuration edit", err))
}
fn encode(value: impl Serialize) -> Result<String> {
    serde_json::to_string(&value).map_err(|err| operation_error("Encode configuration", err))
}
fn hex_digest(bytes: impl IntoIterator<Item = u8>) -> String {
    use std::fmt::Write as _;
    let mut hex = String::with_capacity(64);
    for byte in bytes {
        write!(hex, "{byte:02x}").expect("writing to a string cannot fail");
    }
    hex
}
fn digest(value: impl AsRef<[u8]>) -> String { hex_digest(Sha256::digest(value)) }
fn stale() -> Error { Error::from_reason("Changed on disk. Reload the saved configuration before editing again.") }
fn require_entry(path: &Path, directory: bool) -> Result<()> {
    match fs::symlink_metadata(path) {
        Ok(meta) if if directory { meta.is_dir() } else { meta.is_file() } => Ok(()),
        Ok(_) => Err(Error::from_reason(format!("{} is not a regular {}", path.display(), if directory { "directory" } else { "file" }))),
        Err(err) if err.kind() == io::ErrorKind::NotFound => Ok(()),
        Err(err) => Err(operation_error("Inspect configuration path", err)),
    }
}

#[napi]
pub(crate) async fn models_catalog(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let catalog = models_backend(&lease).await?.catalog().await.map_err(|err| operation_error("Read model catalog", err))?;
    let models = catalog.models.iter().map(|model| json!({
        "selector": model.model.selector(), "name": model.display_name(), "provider": model.provider_display_name(),
    })).collect::<Vec<_>>();
    let roles = catalog.roles.iter().map(|role| json!({"role": role.role, "selector": role.model.selector()})).collect::<Vec<_>>();
    encode(json!({"models": models, "roles": roles}))
}

fn model_fields(field: &FieldValue) -> Value {
    match field {
        FieldValue::Text(value) => json!(value), FieldValue::Int(value) => json!(value),
        FieldValue::Float(value) => json!(value), FieldValue::Bool(value) => json!(value),
    }
}

async fn settings_stamp(backend: &Backend) -> Result<String> {
    let stamp = backend.settings_stamp().await.ok_or_else(|| Error::from_reason("Cannot locate omp model settings"))?;
    Ok(digest(format!("{stamp:?}")))
}

fn settings_json(load: SettingsLoad) -> Result<String> {
    let revision = file_revision(load.documents.files());
    let stamp = digest(format!("{:?}", load.documents.stamp));
    let settings = load.settings;
    let models = settings.models.iter().map(|model| json!({"selector": model.selector, "enabled": model.enabled})).collect::<Vec<_>>();
    let providers = settings.providers.iter().map(|provider| json!({"id": provider.id, "name": provider.name, "enabled": provider.enabled})).collect::<Vec<_>>();
    let overrides = settings.overrides.iter().map(|item| json!({"selector": item.selector,
        "fields": item.fields.iter().map(|field| (field.key.as_str(), model_fields(&field.value))).collect::<BTreeMap<_, _>>() })).collect::<Vec<_>>();
    let custom = settings.custom_providers.iter().map(|item| json!({"id": item.id, "baseUrl": item.base_url,
        "api": item.api, "models": item.models})).collect::<Vec<_>>();
    let harnesses = settings.harnesses.iter().map(|item| json!({"harness": item.harness, "name": item.name,
        "configPath": item.config_path, "model": item.model, "effort": item.effort, "efforts": item.efforts})).collect::<Vec<_>>();
    let fields = OVERRIDE_FIELDS.iter().map(|(key, kind)| json!({"key": key, "kind": match kind {
        FieldKind::Text => "text", FieldKind::Count => "count", FieldKind::Flag => "flag",
    }})).collect::<Vec<_>>();
    encode(json!({"revision": revision, "stamp": stamp, "models": models, "providers": providers, "overrides": overrides,
        "customProviders": custom, "harnesses": harnesses, "apis": APIS, "overrideFields": fields}))
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
struct ProviderInput { id: String, base_url: String, api: String, models: Vec<String> }
#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct OverrideInput { selector: String, fields: BTreeMap<String, Value> }
#[derive(Deserialize)]
#[serde(tag = "kind", rename_all = "camelCase", deny_unknown_fields)]
enum ModelChange {
    Model { id: String, enabled: bool },
    Provider { id: String, enabled: bool },
    Override { value: OverrideInput },
    RemoveOverride { id: String },
    CustomProvider { value: ProviderInput },
    RemoveCustomProvider { id: String },
    #[serde(rename_all = "camelCase")]
    Harness { id: String, before_model: String, before_effort: String, model: String, effort: String },
}

fn apply_model_change(settings: &mut ModelSettings, change: ModelChange) -> Result<()> {
    match change {
        ModelChange::Model { id, enabled } => settings.models.iter_mut().find(|model| model.selector == id).ok_or_else(stale)?.enabled = enabled,
        ModelChange::Provider { id, enabled } => settings.providers.iter_mut().find(|provider| provider.id == id).ok_or_else(stale)?.enabled = enabled,
        ModelChange::Override { value } => {
            if value.fields.keys().any(|key| !OVERRIDE_FIELDS.iter().any(|(field, _)| field == key)) {
                return Err(Error::from_reason("Unknown model override field"));
            }
            let mut fields = Vec::new();
            for (key, value) in value.fields {
                let value = match value {
                    Value::String(value) => FieldValue::Text(value), Value::Bool(value) => FieldValue::Bool(value),
                    Value::Number(value) => value.as_i64().map(FieldValue::Int).or_else(|| value.as_f64().map(FieldValue::Float))
                        .ok_or_else(|| Error::from_reason("Invalid model override number"))?,
                    _ => return Err(Error::from_reason("Invalid model override value")),
                };
                fields.push(OverrideField { key, value });
            }
            settings.overrides.retain(|item| item.selector != value.selector);
            settings.overrides.push(ModelOverride { selector: value.selector, fields });
        }
        ModelChange::RemoveOverride { id } => settings.overrides.retain(|item| item.selector != id),
        ModelChange::CustomProvider { value } => {
            let index = settings.custom_providers.iter().position(|item| item.id == value.id);
            let item = match index {
                Some(index) => &mut settings.custom_providers[index],
                None => {
                    settings.custom_providers.push(CustomProvider { id: value.id, ..Default::default() });
                    settings.custom_providers.last_mut().expect("just inserted provider")
                }
            };
            (item.base_url, item.api, item.models) = (value.base_url, value.api, value.models);
        }
        ModelChange::RemoveCustomProvider { id } => settings.custom_providers.retain(|item| item.id != id),
        ModelChange::Harness { id, before_model, before_effort, model, effort } => {
            let item = settings.harnesses.iter_mut().find(|item| item.harness == id).ok_or_else(stale)?;
            if item.model != before_model || item.effort != before_effort { return Err(stale()); }
            (item.model, item.effort) = (model.trim().to_owned(), effort.trim().to_owned());
        }
    }
    Ok(())
}

#[napi]
pub(crate) async fn models_settings_stamp(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    settings_stamp(&models_backend(&lease).await?).await
}

#[napi]
pub(crate) async fn models_settings(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let backend = models_backend(&lease).await?;
    let _edit = SETTINGS_EDIT.lock().await;
    let files = backend.files().await.map_err(|err| operation_error("Read model settings", err))?;
    let documents = SettingsDocuments::read(&files).map_err(|err| operation_error("Read model settings", err.message))?;
    settings_json(backend.load_settings(documents, Section::All).await)
}

#[napi]
pub(crate) async fn models_edit(data_dir: String, revision: String, input: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let backend = models_backend(&lease).await?;
    let change: ModelChange = decode(&input)?;
    let _edit = SETTINGS_EDIT.lock().await;
    let files = backend.files().await.map_err(|err| operation_error("Locate omp settings", err))?;
    require_entry(&files.config(), false)?;
    require_entry(&files.models(), false)?;
    let documents = SettingsDocuments::read(&files).map_err(|err| operation_error("Read model settings", err.message))?;
    if revision != file_revision(documents.files()) { return Err(stale()); }
    let section = match change {
        ModelChange::Model { .. } => Section::Models,
        ModelChange::Provider { .. } => Section::Providers,
        ModelChange::Override { .. } | ModelChange::RemoveOverride { .. } => Section::Overrides,
        ModelChange::CustomProvider { .. } | ModelChange::RemoveCustomProvider { .. } => Section::CustomProviders,
        ModelChange::Harness { .. } => Section::Harnesses,
    };
    let load = backend.load_settings(documents, section).await;
    let mut settings = load.settings.clone();
    apply_model_change(&mut settings, change)?;
    let saved = backend.save_settings(load, settings).await.map_err(|errors| Error::from_reason(errors.into_iter()
        .map(|err| format!("{}: {}", err.location, err.message)).collect::<Vec<_>>().join("\n")))?;
    settings_json(saved)
}

fn agent_dir_check(agent_dir: &Path, project: Option<&Path>) -> Result<()> {
    require_entry(&agent_dir.join("agents"), true)?;
    if let Some(project) = project {
        require_entry(project, true)?;
        require_entry(&project.join(".omp"), true)?;
        require_entry(&project.join(".omp/agents"), true)?;
    }
    Ok(())
}

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct AgentRef { id: String, revision: String }
#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct AgentDraft { name: String, description: String, model: Vec<String>, thinking: String, tools: Vec<String>, spawns: Vec<String>, body: String }
#[derive(Deserialize)]
#[serde(tag = "kind", rename_all = "camelCase", deny_unknown_fields)]
enum AgentChange {
    Save { base: Option<AgentRef>, template: Option<AgentRef>, replace: Option<AgentRef>, draft: AgentDraft },
    Enabled { base: AgentRef, enabled: bool },
    Delete { base: AgentRef },
}

fn agent_id(path: &Path) -> String { digest(path.as_os_str().as_encoded_bytes()) }
fn agent_revision(def: &AgentDefinition) -> String { digest(def.to_text()) }
fn agent_draft(def: &AgentDefinition) -> Value {
    json!({"name": def.name(), "description": def.description(), "model": def.model().as_ref().map_or(&[][..], ModelSpec::entries),
        "thinking": def.thinking_level().unwrap_or_default(), "tools": def.tools().unwrap_or_default(),
        "spawns": def.spawns().unwrap_or_default(), "body": def.body()})
}

fn agents_json(dir: &Path, project: Option<&Path>, selected: Option<&Path>) -> Result<(Value, Option<Value>)> {
    agent_dir_check(dir, project)?;
    let (files, broken) = agents::list(dir, project);
    let mut draft = None;
    let listed = files.iter().map(|file| {
        if Some(file.path.as_path()) == selected { draft = Some(agent_draft(&file.definition)); }
        json!({ "id": agent_id(&file.path), "revision": agent_revision(&file.definition), "name": file.definition.name(),
            "scope": if file.source == AgentSource::User { "user" } else { "project" }, "enabled": file.enabled })
    }).collect::<Vec<_>>();
    let problems = broken.iter().map(|(path, error)| format!("{}: {error}", path.display())).collect::<Vec<_>>();
    Ok((json!({"agents": listed, "problems": problems}), draft))
}

async fn agent_tools(lease: &Lease, project: Option<&Path>) -> Result<(Vec<String>, Option<String>)> {
    let launch = omp_launch(lease)?;
    let workspace = match project {
        Some(project) => project.to_owned(),
        None => omgui_util::fs::home().ok_or_else(|| Error::from_reason("Cannot locate home folder"))?,
    };
    let state = tempfile::tempdir().map_err(|err| operation_error("Prepare omp tool discovery", err))?;
    let mut config = OmpBridgeConfig::new(workspace, state.path());
    config.program = launch.executable.path().to_path_buf();
    let error = match bridge::list_omp_tools(&config).await {
        Ok(list) if !list.is_empty() => return Ok((list.into_iter().map(|(name, _)| name).collect(), None)),
        Ok(_) => "omp reported no tools".to_owned(),
        Err(err) => err.to_string(),
    };
    Ok((bridge::DEFAULT_TOOLS.iter().map(|tool| (*tool).to_owned()).collect(), Some(format!("Showing omp’s default tools: {error}"))))
}

#[napi]
pub(crate) async fn agent_definitions(data_dir: String, project: Option<String>) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let dir = models_backend(&lease).await?.files().await.map_err(|err| operation_error("Locate omp agents", err))?.agent_dir;
    blocking(move || encode(agents_json(&dir, project.as_deref().map(Path::new), None)?.0)).await
}

#[napi]
pub(crate) async fn agent_definition_draft(data_dir: String, project: Option<String>, input: String) -> Result<String> {
    let reference: AgentRef = decode(&input)?;
    let lease = Lease::acquire(data_dir).await?;
    let dir = models_backend(&lease).await?.files().await.map_err(|err| operation_error("Locate omp agents", err))?.agent_dir;
    blocking(move || {
        let project = project.as_deref().map(Path::new);
        agent_dir_check(&dir, project)?;
        let (path, complete) = agents::find_path(&dir, project, |path| agent_id(path) == reference.id).ok_or_else(stale)?;
        require_entry(&path, false)?;
        let definition = fs::read_to_string(&path)
            .map_err(|err| operation_error("Read agent definition", err))
            .and_then(|text| agents::parse(&text).map_err(|err| operation_error("Parse agent definition", err)))
            .map_err(|err| {
                // In an incomplete listing an unreadable selection was absent, hence stale.
                if complete() { err } else { stale() }
            })?;
        if agent_revision(&definition) != reference.revision { return Err(stale()); }
        encode(agent_draft(&definition))
    }).await
}

// A short-lived re-entry hint, never an edit revision.
fn routing_stamp(discovery: &agents::Discovery) -> Option<String> {
    let mut hash = Sha256::new();
    for (path, meta) in discovery.metadata()? {
        let path = path.as_os_str().as_encoded_bytes();
        hash.update(path.len().to_le_bytes());
        hash.update(path);
        hash.update(meta.len().to_le_bytes());
        hash.update(meta.modified().ok()?.duration_since(std::time::UNIX_EPOCH).ok()?.as_nanos().to_le_bytes());
        #[cfg(unix)]
        {
            use std::os::unix::fs::MetadataExt;
            hash.update(meta.ino().to_le_bytes());
            hash.update(meta.ctime().to_le_bytes());
            hash.update(meta.ctime_nsec().to_le_bytes());
        }
    }
    Some(hex_digest(hash.finalize()))
}

#[napi]
pub(crate) async fn workflow_agents(data_dir: String, project: Option<String>, previous: Option<String>) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let dir = models_backend(&lease).await?.files().await.map_err(|err| operation_error("Locate omp agents", err))?.agent_dir;
    blocking(move || {
        let project = project.as_deref().map(Path::new);
        agent_dir_check(&dir, project)?;
        let discovery = agents::discover(&dir, project);
        let stamp = routing_stamp(&discovery);
        if stamp.is_some() && stamp == previous { return encode(Value::Null); }
        let (files, broken) = discovery.load();
        #[derive(Serialize)]
        struct Row<'a> { name: &'a str, enabled: bool }
        #[derive(Serialize)]
        struct Routing<'a> { stamp: Option<String>, agents: Vec<Row<'a>> }
        let agents = files.iter().map(|file| Row { name: &file.name, enabled: file.enabled }).collect();
        encode(Routing { stamp: if broken.is_empty() { stamp } else { None }, agents })
    }).await
}

#[napi]
pub(crate) async fn agent_definition_choices(data_dir: String, project: Option<String>) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let (tools, notice) = agent_tools(&lease, project.as_deref().map(Path::new)).await?;
    encode(json!({"tools": tools, "toolNotice": notice, "thinking": THINKING_LEVELS}))
}

fn edit_agent(dir: &Path, project: Option<&Path>, change: AgentChange, tools: &[String]) -> Result<String> {
    let _edit = AGENT_EDIT.lock().expect("agent edit lock poisoned");
    agent_dir_check(dir, project)?;
    let (files, _) = agents::list(dir, project);
    let find = |reference: &AgentRef| -> Result<&AgentFile> {
        let file = files.iter().find(|file| agent_id(&file.path) == reference.id).ok_or_else(stale)?;
        require_entry(&file.path, false)?;
        if agent_revision(&file.definition) != reference.revision { return Err(stale()); }
        Ok(file)
    };
    let err = |err| operation_error("Edit agent definition", err);
    let selected = match change {
        AgentChange::Delete { base } => { agents::delete(&find(&base)?.path).map_err(err)?; None }
        AgentChange::Enabled { base, enabled } => Some(agents::set_enabled(&find(&base)?.path, enabled).map_err(err)?),
        AgentChange::Save { base, template, replace, draft } => {
            if base.is_some() && template.is_some() { return Err(Error::from_reason("Choose an agent or a template, not both")); }
            let base = base.as_ref().map(find).transpose()?;
            let template = template.as_ref().map(find).transpose()?;
            let replace = replace.as_ref().map(find).transpose()?;
            let original = base.or(template);
            let mut def = match original {
                Some(file) => file.definition.clone(),
                None => AgentDefinition::new("", "").map_err(err)?,
            };
            let name = draft.name.trim();
            let description = draft.description.trim();
            let thinking = (!draft.thinking.is_empty()).then_some(draft.thinking.as_str());
            if name != def.name() { def.set_name(name).map_err(err)?; }
            if description != def.description() { def.set_description(description).map_err(err)?; }
            let old_model = def.model();
            if old_model.as_ref().map_or(&[][..], ModelSpec::entries) != draft.model.as_slice() {
                let model = match draft.model.len() { 0 => None, 1 => draft.model.into_iter().next().map(ModelSpec::One), _ => Some(ModelSpec::Chain(draft.model)) };
                def.set_model(model).map_err(err)?;
            }
            if thinking != def.thinking_level() { def.set_thinking_level(thinking).map_err(err)?; }
            if draft.tools != def.tools().unwrap_or_default() { def.set_tools((!draft.tools.is_empty()).then_some(draft.tools)).map_err(err)?; }
            if draft.spawns != def.spawns().unwrap_or_default() { def.set_spawns((!draft.spawns.is_empty()).then_some(draft.spawns)).map_err(err)?; }
            if draft.body != def.body() { def.set_body(draft.body); }
            let known = files.iter().map(|file| file.definition.name().to_owned()).collect::<Vec<_>>();
            let validation = agents::validate(&def, tools, &known);
            if !validation.is_empty() { return Err(Error::from_reason(validation.into_iter().map(|err| format!("{}: {}", err.field, err.message)).collect::<Vec<_>>().join("\n"))); }
            let clash = files.iter().find(|file| file.definition.name() == name && base.is_none_or(|base| base.path != file.path));
            if clash.map(|file| &file.path) != replace.map(|file| &file.path) {
                return Err(Error::from_reason("An agent with this name is already present. Reload the list before replacing it."));
            }
            let target = replace.or(base);
            let folder = target.and_then(|file| file.path.parent().map(Path::to_path_buf)).unwrap_or_else(|| dir.join("agents"));
            let enabled_path = folder.join(format!("{name}.md"));
            let disabled_path = folder.join(format!("{name}.md.disabled"));
            for path in [&enabled_path, &disabled_path] {
                if target.is_none_or(|file| file.path != *path) && path.symlink_metadata().is_ok() {
                    return Err(Error::from_reason(format!("{} already exists", path.display())));
                }
            }
            let disabled = target.is_some_and(|target| !target.enabled);
            let path = if disabled && target.is_some_and(|target| target.path == disabled_path) {
                // Updating a disabled file must not briefly enable it or overwrite an enabled twin.
                omgui_util::fs::write_atomic(&disabled_path, def.to_text().as_bytes(), None).map_err(|err| operation_error("Write disabled agent", err))?;
                disabled_path
            } else {
                let written = agents::write(&folder, &def, if target.is_some_and(|target| target.path == enabled_path) { Overwrite::Yes } else { Overwrite::No }).map_err(err)?;
                if disabled { agents::set_enabled(&written, false).map_err(err)? } else { written }
            };
            for old in target.into_iter().chain(base.filter(|base| target.is_none_or(|target| base.path != target.path))) {
                if old.path != path { agents::delete(&old.path).map_err(err)?; }
            }
            Some(path)
        }
    };
    let (listing, draft) = agents_json(dir, project, selected.as_deref())?;
    encode(json!({"listing": listing, "selected": selected.as_deref().map(agent_id), "draft": draft}))
}

#[napi]
pub(crate) async fn agent_definition_edit(data_dir: String, project: Option<String>, input: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let dir = models_backend(&lease).await?.files().await.map_err(|err| operation_error("Locate omp agents", err))?.agent_dir;
    let change = decode(&input)?;
    let tools = if matches!(change, AgentChange::Save { .. }) {
        agent_tools(&lease, project.as_deref().map(Path::new)).await?.0
    } else { Vec::new() };
    blocking(move || edit_agent(&dir, project.as_deref().map(Path::new), change, &tools)).await
}

#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct Route { agent: String, note: String }
#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct Block { heading: String, text: String }
#[derive(Deserialize, Serialize)]
#[serde(tag = "kind", rename_all = "camelCase", deny_unknown_fields)]
enum WorkflowRules {
    Managed { name: String, description: String, allowed: Vec<String>, disallowed: Vec<String>, notes: String,
        routing: Vec<Route>, steps: Vec<String>, blocks: Vec<Block> },
    External { text: String },
    HandWritten { text: String },
    None,
}
#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
struct WorkflowInput { role: String, models: Vec<String>, rules: WorkflowRules }
#[derive(Deserialize)]
#[serde(tag = "kind", rename_all = "camelCase", rename_all_fields = "camelCase", deny_unknown_fields)]
enum WorkflowChange { Save { previous_role: Option<String>, workflow: WorkflowInput }, Delete { role: String } }

fn file_revision(files: [&omgui_util::fs::Snapshot; 2]) -> String {
    let mut hash = Sha256::new();
    // Switching omp can select byte-identical files while a confirmation is open.
    for file in files {
        let path = file.path().as_os_str().as_encoded_bytes();
        hash.update(path.len().to_le_bytes());
        hash.update(path);
        let content = file.contents();
        hash.update([u8::from(content.is_some())]);
        let content = content.unwrap_or_default();
        hash.update(content.len().to_le_bytes());
        hash.update(content);
    }
    hex_digest(hash.finalize())
}

fn workflow_json(items: Vec<Workflow>, snapshot: &WorkflowSnapshot, known: Option<String>) -> Result<String> {
    let revision = file_revision(snapshot.files());
    if known.as_ref() == Some(&revision) { return encode(Value::Null); }
    let workflows = items.into_iter().map(|workflow| WorkflowInput {
        role: workflow.role,
        models: workflow.models.iter().map(ToString::to_string).collect(),
        rules: match workflow.rules {
            Rules::Managed { name, allowed, disallowed, notes, fields } => WorkflowRules::Managed {
                name, allowed, disallowed, notes, description: fields.description, steps: fields.steps,
                routing: fields.routing.into_iter().map(|note| Route { agent: note.agent, note: note.note }).collect(),
                blocks: fields.blocks.into_iter().map(|block| Block { heading: block.heading, text: block.text }).collect(),
            },
            Rules::External { text } => WorkflowRules::External { text },
            Rules::HandWritten { text } => WorkflowRules::HandWritten { text },
            Rules::None => WorkflowRules::None,
        },
    }).collect::<Vec<_>>();
    encode(json!({"workflows": workflows, "revision": revision}))
}

fn workflow_input(input: WorkflowInput, previous: Option<&str>) -> Result<Workflow> {
    let mut role = input.role.trim().to_owned();
    let models = input.models.iter().map(|model| Selector::parse(model).map_err(|err| operation_error("Validate workflow model", err))).collect::<Result<_>>()?;
    let rules = match input.rules {
        WorkflowRules::Managed { name, description, allowed, disallowed, notes, routing, steps, blocks } => {
            if previous.is_none() && role.is_empty() { role = workflows::role_for(&name).map_err(|err| operation_error("Name workflow role", err))?; }
            Rules::Managed { name, allowed, disallowed, notes, fields: ManagedFields { description, steps,
                routing: routing.into_iter().map(|note| RoutingNote { agent: note.agent, note: note.note }).collect(),
                blocks: blocks.into_iter().map(|block| RuleBlock { heading: block.heading, text: block.text }).collect(),
            } }
        }
        WorkflowRules::External { text } => Rules::External { text },
        WorkflowRules::HandWritten { text } => Rules::HandWritten { text },
        WorkflowRules::None => Rules::None,
    };
    Ok(Workflow { role, models, rules })
}

#[napi]
pub(crate) async fn workflow_definitions(data_dir: String, known: Option<String>) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let backend = models_backend(&lease).await?;
    let (items, snapshot) = backend.load_workflows().await.map_err(|err| operation_error("Read workflows", err))?;
    workflow_json(items, &snapshot, known)
}

#[napi]
pub(crate) async fn workflow_edit(data_dir: String, revision: String, input: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let backend = models_backend(&lease).await?;
    let change = decode(&input)?;
    let _edit = SETTINGS_EDIT.lock().await;
    let files = workflows::WorkflowFiles::new(&backend.files().await.map_err(|err| operation_error("Locate workflows", err))?);
    require_entry(&files.config, false)?;
    require_entry(&files.rules, false)?;
    let (_, snapshot) = backend.load_workflows().await.map_err(|err| operation_error("Read workflows", err))?;
    if revision != file_revision(snapshot.files()) { return Err(stale()); }
    match change {
        WorkflowChange::Save { previous_role, workflow } => {
            let workflow = workflow_input(workflow, previous_role.as_deref())?;
            backend.save_workflow(&workflow, previous_role.as_deref(), &snapshot).await
        }
        WorkflowChange::Delete { role } => backend.delete_workflow(&role, &snapshot).await,
    }.map_err(|err| operation_error("Save workflows", err))?;
    let (items, snapshot) = backend.load_workflows().await.map_err(|err| operation_error("Read saved workflows", err))?;
    workflow_json(items, &snapshot, None)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{accounts::with_model_files, runtime::test_host::response};

    #[tokio::test]
    async fn model_settings_detect_external_changes_and_preserve_unreadable_files() {
        with_model_files(async |dir| {
            let before = models_settings_stamp(dir.into()).await.unwrap();
            let config = Path::new(dir).join("config.yml");
            fs::write(&config, [0xff]).unwrap();
            let revision = models_settings_stamp(dir.into()).await.unwrap();
            assert_ne!(before, revision);
            assert!(models_catalog(dir.into()).await.unwrap_err().reason.starts_with("Read model catalog:"));
            assert!(models_settings(dir.into()).await.unwrap_err().reason.starts_with("Read model settings:"));
            let edit = json!({"kind": "provider", "id": "vendor", "enabled": false});
            let error = models_edit(dir.into(), revision, edit.to_string()).await.unwrap_err();
            assert!(error.reason.starts_with("Read model settings:"));
            assert_eq!(fs::read(config).unwrap(), [0xff]);
        }).await;
    }

    #[tokio::test]
    async fn disabling_an_agent_invalidates_the_previous_selection() {
        with_model_files(async |dir| {
            let agents = Path::new(dir).join("agents");
            fs::create_dir(&agents).unwrap();
            let text = "---\nname: reviewer\ndescription: Review patches\n---\nCheck the diff.\n";
            fs::write(agents.join("reviewer.md"), text).unwrap();
            let listing = response(agent_definitions(dir.into(), None).await);
            let agent = &listing["agents"][0];
            assert_eq!(agent["enabled"], true);
            let base = json!({"id": agent["id"], "revision": agent["revision"]});
            let disable = json!({"kind": "enabled", "base": base, "enabled": false});
            let updated = response(agent_definition_edit(dir.into(), None, disable.to_string()).await);
            let disabled = &updated["listing"]["agents"][0];
            assert_eq!(disabled["enabled"], false);
            assert_eq!(updated["selected"], disabled["id"]);
            assert_ne!(updated["selected"], base["id"]);
            let delete = json!({"kind": "delete", "base": base});
            let error = agent_definition_edit(dir.into(), None, delete.to_string()).await.unwrap_err();
            assert!(error.reason.contains("Changed on disk"));
            assert_eq!(fs::read_to_string(agents.join("reviewer.md.disabled")).unwrap(), text);

            fs::write(Path::new(dir).join("config.toml"), "[").unwrap();
            let error = agent_definition_choices(dir.into(), Some(dir.into())).await.unwrap_err();
            assert!(error.reason.starts_with("Read app config:"));
        }).await;
    }

    #[tokio::test]
    async fn workflow_rules_save_preserves_model_assignments_and_rejects_stale_deletion() {
        with_model_files(async |dir| {
            let config = Path::new(dir).join("config.yml");
            let contents = "modelRoles:\n  DEEP: vendor/model:high\n";
            fs::write(&config, contents).unwrap();
            let initial = response(workflow_definitions(dir.into(), None).await);
            let revision = initial["revision"].as_str().unwrap();
            let mut workflow = initial["workflows"][0].clone();
            assert_eq!(workflow["models"], json!(["vendor/model:high"]));
            let text = "## Deep Mode\nWhen the active model role is `DEEP`, review the diff.\n";
            workflow["rules"] = json!({"kind": "handWritten", "text": text});
            let save = json!({"kind": "save", "previousRole": "DEEP", "workflow": workflow});
            let saved = response(workflow_edit(dir.into(), revision.into(), save.to_string()).await);
            assert_ne!(saved["revision"], revision);
            let delete = json!({"kind": "delete", "role": "DEEP"});
            let error = workflow_edit(dir.into(), revision.into(), delete.to_string()).await.unwrap_err();
            assert!(error.reason.contains("Changed on disk"));
            assert_eq!(fs::read_to_string(config).unwrap(), contents);
            assert_eq!(fs::read_to_string(Path::new(dir).join("RULES.md")).unwrap(), text);
        }).await;
    }
}
