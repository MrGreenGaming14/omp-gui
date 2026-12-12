use std::collections::{BTreeMap, HashMap};
use std::fmt::Display;

use omgui_util::error::{Errc, Result, fail};

use super::config::{OmpConfig, ScopedEntry, ScopedList};
use super::models_yml::{APIS, ApiKeySetting, ModelsYml};
pub use super::models_yml::{AuthMode, is_env_var_name, is_provider_id};
use super::rpc;
use super::selector::ModelRef;
use super::yaml::{Yaml, ymap, ystr};

#[derive(Clone, Debug, PartialEq, Default)]
pub struct ModelSettings {
    pub models: Vec<ModelToggle>,
    pub providers: Vec<ProviderToggle>,
    pub overrides: Vec<ModelOverride>,
    pub custom_providers: Vec<CustomProvider>,
    pub harnesses: Vec<HarnessModel>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HarnessModel {
    pub harness: String,
    pub name: String,
    pub config_path: String,
    pub model: String,
    pub effort: String,
    pub efforts: Vec<String>,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Section { All, Models, Providers, Overrides, CustomProviders, Harnesses }

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ModelToggle { pub selector: String, pub enabled: bool }

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ProviderToggle { pub id: String, pub name: String, pub enabled: bool }

#[derive(Clone, Debug, PartialEq)]
pub struct ModelOverride { pub selector: String, pub fields: Vec<OverrideField> }

#[derive(Clone, Debug, PartialEq)]
pub struct OverrideField { pub key: String, pub value: FieldValue }

#[derive(Clone, Debug, PartialEq)]
pub enum FieldValue { Text(String), Int(i64), Float(f64), Bool(bool) }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FieldKind { Text, Count, Flag }

pub const OVERRIDE_FIELDS: [(&str, FieldKind); 8] = [
    ("name", FieldKind::Text),
    ("contextWindow", FieldKind::Count),
    ("maxContextWindow", FieldKind::Count),
    ("maxTokens", FieldKind::Count),
    ("reasoning", FieldKind::Flag),
    ("contextPromotionTarget", FieldKind::Text),
    ("compactionModel", FieldKind::Text),
    ("preferWebsockets", FieldKind::Flag),
];

#[derive(Clone, Debug, PartialEq, Eq, Default)]
pub struct CustomProvider { pub id: String, pub base_url: String, pub api: String, pub auth: AuthMode, pub api_key_env: String, pub models: Vec<String> }

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ValidationError { pub location: String, pub message: String }

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct Edited { pub config: bool, pub models: bool }

fn error(location: &str, message: impl Display) -> ValidationError {
    ValidationError { location: location.into(), message: message.to_string() }
}

fn tried(errors: &mut Vec<ValidationError>, location: &str, edit: Result<bool>) -> bool {
    edit.unwrap_or_else(|e| {
        errors.push(error(location, e));
        false
    })
}

fn pattern_matches(pattern: &str, provider: &str, id: &str) -> bool {
    let selector = format!("{provider}/{id}");
    let glob = |text: &str| omgui_util::text::wildcard_match(pattern, text);
    pattern == selector || pattern == id || glob(&selector) || (!pattern.contains('/') && glob(id))
}

pub fn settings(config: &OmpConfig, models: &ModelsYml, available: &[rpc::ModelInfo], provider_names: &HashMap<String, String>, section: Section) -> ModelSettings {
    let mut settings = ModelSettings::default();
    if matches!(section, Section::All | Section::Models) {
        settings.models = model_toggles(config, available);
    }
    if matches!(section, Section::All | Section::Providers) {
        settings.providers = provider_toggles(config, available, provider_names);
    }
    if matches!(section, Section::All | Section::Overrides) {
        settings.overrides = overrides(models);
    }
    if matches!(section, Section::All | Section::CustomProviders) {
        settings.custom_providers = custom_providers(models);
    }
    settings
}

fn everywhere(entries: &[ScopedEntry]) -> Vec<&str> {
    entries.iter().filter_map(|e| if let ScopedEntry::Everywhere(value) = e { Some(value.as_str()) } else { None }).collect()
}

fn model_toggles(config: &OmpConfig, available: &[rpc::ModelInfo]) -> Vec<ModelToggle> {
    let entries = config.scoped_list(ScopedList::EnabledModels);
    let patterns = everywhere(&entries);
    let enabled = |m: &rpc::ModelInfo| patterns.is_empty() || patterns.iter().any(|p| pattern_matches(p, &m.provider, &m.id));
    let mut toggles: Vec<ModelToggle> = available.iter().map(|m| ModelToggle { selector: m.selector(), enabled: enabled(m) }).collect();
    for pattern in &patterns {
        if pattern.contains('/') && !pattern.contains(['*', '?']) && !toggles.iter().any(|t| t.selector == *pattern) {
            toggles.push(ModelToggle { selector: (*pattern).to_owned(), enabled: true });
        }
    }
    toggles
}

fn provider_toggles(config: &OmpConfig, available: &[rpc::ModelInfo], provider_names: &HashMap<String, String>) -> Vec<ProviderToggle> {
    let disabled_entries = config.scoped_list(ScopedList::DisabledProviders);
    let disabled = everywhere(&disabled_entries);
    let mut ids = config.provider_order();
    for id in available.iter().map(|m| m.provider.as_str()).chain(disabled.iter().copied()) {
        if !ids.iter().any(|known| known == id) {
            ids.push(id.to_owned());
        }
    }
    let toggle = |id: String| ProviderToggle { name: provider_names.get(&id).cloned().unwrap_or_default(), enabled: !disabled.contains(&id.as_str()), id };
    ids.into_iter().map(toggle).collect()
}

fn read_field(kind: FieldKind, value: &Yaml) -> Option<FieldValue> {
    match (kind, value) {
        (FieldKind::Text, Yaml::String(s)) => Some(FieldValue::Text(s.clone())),
        (FieldKind::Count, Yaml::Integer(n)) if *n >= 0 => Some(FieldValue::Int(*n)),
        (FieldKind::Flag, Yaml::Boolean(b)) => Some(FieldValue::Bool(*b)),
        _ => None,
    }
}

fn overrides(models: &ModelsYml) -> Vec<ModelOverride> {
    let providers = models.doc.get(&["providers"]).and_then(Yaml::as_hash).into_iter().flatten();
    let overrides = providers.filter_map(|(id, p)| Some((id.as_str()?, p["modelOverrides"].as_hash()?)));
    overrides
        .flat_map(|(id, map)| {
            map.iter().filter_map(move |(model, o)| {
                let fields = OVERRIDE_FIELDS.iter().filter_map(|&(key, kind)| Some(OverrideField { key: key.into(), value: read_field(kind, &o[key])? }));
                Some(ModelOverride { selector: format!("{id}/{}", model.as_str()?), fields: fields.collect() })
            })
        })
        .collect()
}

fn custom_providers(models: &ModelsYml) -> Vec<CustomProvider> {
    let custom = |e: &super::models_yml::ProviderEntry| e.base_url.is_some() || e.api.is_some() || e.discovery.is_some() || !e.models.is_empty();
    let provider = |e: super::models_yml::ProviderEntry| CustomProvider {
        api_key_env: if let Some(ApiKeySetting::EnvVar(name)) = &e.api_key { name.clone() } else { String::new() },
        base_url: e.base_url.unwrap_or_default(),
        api: e.api.unwrap_or_default(),
        auth: e.auth.unwrap_or_default(),
        models: e.models,
        id: e.id,
    };
    models.providers().into_iter().filter(custom).map(provider).collect()
}

pub fn apply_settings(config: &mut OmpConfig, models: &mut ModelsYml, before: &ModelSettings, after: &ModelSettings) -> Result<Edited, Vec<ValidationError>> {
    let mut errors = Vec::new();
    let e = &mut errors;
    let config_edited = (before.models != after.models && tried(e, "Enabled models", apply_enabled_models(config, &after.models)))
        | (before.providers != after.providers && tried(e, "Providers", apply_providers(config, &before.providers, &after.providers)));
    let models_edited = apply_custom_providers(models, &before.custom_providers, &after.custom_providers, e)
        | apply_overrides(models, &before.overrides, &after.overrides, e);
    if errors.is_empty() { Ok(Edited { config: config_edited, models: models_edited }) } else { Err(errors) }
}

fn apply_enabled_models(config: &mut OmpConfig, toggles: &[ModelToggle]) -> Result<bool> {
    if !toggles.iter().any(|t| t.enabled) {
        return fail(Errc::InvalidArgument, "at least one model must stay enabled");
    }
    let entries = config.scoped_list(ScopedList::EnabledModels);
    let mut list: Vec<ScopedEntry> = entries.iter().filter(|e| matches!(e, ScopedEntry::Paths { .. })).cloned().collect();
    if toggles.iter().any(|t| !t.enabled) {
        let matched = |pattern: &str, t: &ModelToggle| ModelRef::split(&t.selector).is_some_and(|(provider, id)| pattern_matches(pattern, provider, id));
        let kept: Vec<&str> = everywhere(&entries)
            .into_iter()
            .filter(|p| !toggles.iter().any(|t| t.selector == *p) && toggles.iter().filter(|t| matched(p, t)).all(|t| t.enabled))
            .collect();
        let listed = toggles.iter().filter(|t| t.enabled && !kept.iter().any(|p| matched(p, t))).map(|t| t.selector.as_str());
        let mut front: Vec<ScopedEntry> = kept.iter().copied().chain(listed).map(|s| ScopedEntry::Everywhere(s.to_owned())).collect();
        front.append(&mut list);
        list = front;
    }
    config.set_scoped_list(ScopedList::EnabledModels, &list)?;
    Ok(true)
}

fn apply_providers(config: &mut OmpConfig, before: &[ProviderToggle], after: &[ProviderToggle]) -> Result<bool> {
    let ids = |list: &[ProviderToggle]| list.iter().map(|p| p.id.clone()).collect::<Vec<_>>();
    let disabled = |list: &[ProviderToggle]| {
        let mut ids: Vec<String> = list.iter().filter(|p| !p.enabled).map(|p| p.id.clone()).collect();
        ids.sort();
        ids
    };
    let mut changed = false;
    if ids(before) != ids(after) {
        config.set_provider_order(&ids(after))?;
        changed = true;
    }
    if disabled(before) != disabled(after) {
        let entries = config.scoped_list(ScopedList::DisabledProviders);
        let kept = entries.into_iter().filter(|e| !matches!(e, ScopedEntry::Everywhere(id) if after.iter().any(|p| &p.id == id)));
        let list: Vec<ScopedEntry> = kept.chain(after.iter().filter(|p| !p.enabled).map(|p| ScopedEntry::Everywhere(p.id.clone()))).collect();
        config.set_scoped_list(ScopedList::DisabledProviders, &list)?;
        changed = true;
    }
    Ok(changed)
}

fn field_yaml(key: &str, value: &FieldValue) -> Result<Yaml> {
    let Some(&(_, kind)) = OVERRIDE_FIELDS.iter().find(|(name, _)| *name == key) else {
        let names: Vec<&str> = OVERRIDE_FIELDS.iter().map(|(name, _)| *name).collect();
        return fail(Errc::InvalidArgument, format!("`{key}` is not an override field this screen edits ({})", names.join(", ")));
    };
    match (kind, value) {
        (FieldKind::Text, FieldValue::Text(s)) if !s.trim().is_empty() && !s.contains(char::is_control) => Ok(ystr(s.as_str())),
        (FieldKind::Count, FieldValue::Int(n)) if *n > 0 && *n <= 1 << 53 => Ok(Yaml::Integer(*n)),
        (FieldKind::Flag, FieldValue::Bool(b)) => Ok(Yaml::Boolean(*b)),
        (FieldKind::Text, _) => fail(Errc::InvalidArgument, format!("`{key}` is one line of text")),
        (FieldKind::Count, _) => fail(Errc::InvalidArgument, format!("`{key}` is a whole number above zero")),
        (FieldKind::Flag, _) => fail(Errc::InvalidArgument, format!("`{key}` is yes or no")),
    }
}

fn apply_overrides(models: &mut ModelsYml, before: &[ModelOverride], after: &[ModelOverride], errors: &mut Vec<ValidationError>) -> bool {
    let fields = |list: &[ModelOverride]| -> BTreeMap<String, Vec<OverrideField>> { list.iter().map(|o| (o.selector.clone(), o.fields.clone())).collect() };
    let (old, new) = (fields(before), fields(after));
    let mut changed = false;
    for selector in old.keys().chain(new.keys().filter(|s| !old.contains_key(*s))) {
        let (old_fields, new_fields) = (old.get(selector), new.get(selector));
        if old_fields == new_fields {
            continue;
        }
        let at = format!("Model overrides › {selector}");
        let Some((provider, model)) = ModelRef::split(selector).filter(|(provider, _)| is_provider_id(provider)) else {
            errors.push(error(&at, "write the model as provider/model"));
            continue;
        };
        let path = |key: &'static str| ["providers", provider, "modelOverrides", model, key];
        for &(key, _) in &OVERRIDE_FIELDS {
            let (was, now) = (old_fields.and_then(|f| f.iter().find(|f| f.key == key)), new_fields.and_then(|f| f.iter().find(|f| f.key == key)));
            if was.is_some() && now.is_none() {
                changed |= tried(errors, &at, models.doc.remove(&path(key)));
            }
        }
        for field in new_fields.into_iter().flatten().filter(|f| old_fields.is_none_or(|old| !old.contains(f))) {
            let path = ["providers", provider, "modelOverrides", model, field.key.as_str()];
            changed |= tried(errors, &at, field_yaml(&field.key, &field.value).and_then(|v| models.doc.set(&path, v)).map(|()| true));
        }
    }
    changed
}

fn apply_custom_providers(models: &mut ModelsYml, before: &[CustomProvider], after: &[CustomProvider], errors: &mut Vec<ValidationError>) -> bool {
    let mut changed = false;
    for old in before.iter().filter(|old| !after.iter().any(|new| new.id == old.id)) {
        changed |= tried(errors, &format!("Custom providers › {}", old.id), models.doc.remove(&["providers", old.id.as_str()]));
    }
    for new in after {
        let old = before.iter().find(|old| old.id == new.id);
        if old != Some(new) {
            changed |= tried(errors, &format!("Custom providers › {}", new.id), write_custom_provider(models, old, new).map(|()| true));
        }
    }
    changed
}

fn write_custom_provider(models: &mut ModelsYml, old: Option<&CustomProvider>, new: &CustomProvider) -> Result<()> {
    let refuse = |what: &str| fail(Errc::InvalidArgument, what.to_owned());
    let changed = |f: fn(&CustomProvider) -> &str| old.is_none_or(|old| f(old) != f(new));
    let text = |s: &str| (!s.is_empty()).then(|| ystr(s));
    if !is_provider_id(&new.id) {
        return refuse("a provider id is letters, digits, `-`, `_` or `.`");
    }
    let mut edits: Vec<(&str, Option<Yaml>)> = Vec::new();
    if changed(|p| &p.base_url) {
        if !new.base_url.is_empty() && !omgui_util::text::is_http_url(&new.base_url) {
            return refuse("the base URL must be an http or https URL");
        }
        edits.push(("baseUrl", text(&new.base_url)));
    }
    if changed(|p| &p.api) {
        if !new.api.is_empty() && !APIS.contains(&new.api.as_str()) {
            return refuse(&format!("`{}` is not an api omp knows", new.api));
        }
        edits.push(("api", text(&new.api)));
    }
    // A newly configured endpoint may share an existing credential-only provider.
    // Neither an absent key nor the default auth mode is an instruction to erase its credentials.
    if old.is_some_and(|old| old.api_key_env != new.api_key_env) || old.is_none() && !new.api_key_env.is_empty() {
        if !new.api_key_env.is_empty() && !is_env_var_name(&new.api_key_env) {
            return refuse("an environment variable name is upper case letters, digits and `_`");
        }
        edits.push(("apiKey", text(&new.api_key_env)));
    }
    if old.is_some_and(|old| old.auth != new.auth) || old.is_none() && new.auth != AuthMode::ApiKey {
        edits.push(("auth", (old.is_some() || new.auth != AuthMode::ApiKey).then(|| ystr(new.auth.as_str()))));
    }
    if old.is_none_or(|old| old.models != new.models) {
        if new.models.iter().any(|m| m.trim().is_empty() || m.contains(char::is_control)) {
            return refuse("model ids must not be empty");
        }
        let kept = models.doc.get(&["providers", new.id.as_str(), "models"]).and_then(Yaml::as_vec).cloned().unwrap_or_default();
        let entry = |id: &String| kept.iter().find(|m| m["id"].as_str() == Some(id.as_str())).cloned().unwrap_or_else(|| ymap([("id", ystr(id.as_str()))]));
        let list: Vec<Yaml> = new.models.iter().map(entry).collect();
        edits.push(("models", (!list.is_empty()).then_some(Yaml::Array(list))));
    }
    let mut doc = models.doc.clone();
    for (key, value) in edits {
        doc.put(&["providers", new.id.as_str(), key], value)?;
    }
    models.doc = doc;
    Ok(())
}

#[cfg(test)]
mod tests;
