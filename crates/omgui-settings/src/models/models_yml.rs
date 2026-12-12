use std::path::Path;

use omgui_util::error::Result;
use omgui_util::fs::Snapshot;

use super::files::SettingsValidator;
use super::yaml::{Yaml, YamlDocument, load_doc};

pub const APIS: [&str; 15] = [
    "openai-completions", "openai-responses", "openai-codex-responses", "azure-openai-responses", "anthropic-messages",
    "bedrock-converse-stream", "google-generative-ai", "google-vertex", "typesafe", "openrouter-decisions", "openai-decisions",
    "google-decisions", "workers-ai-systemone", "liquid-systemone", "nace-systemone",
];

omgui_util::str_enum! {
    #[derive(Default)]
    pub AuthMode { #[default] ApiKey => "apiKey", None => "none", OAuth => "oauth" }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ApiKeySetting { EnvVar(String), Command, Literal }

pub fn is_env_var_name(name: &str) -> bool {
    let mut chars = name.chars();
    matches!(chars.next(), Some(c) if c.is_ascii_uppercase() || c == '_')
        && chars.all(|c| c.is_ascii_uppercase() || c.is_ascii_digit() || c == '_')
}

pub fn is_provider_id(id: &str) -> bool {
    !id.is_empty() && id.chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.'))
}

#[derive(Debug, Clone, PartialEq)]
pub struct ProviderEntry {
    pub id: String,
    pub base_url: Option<String>,
    pub api: Option<String>,
    pub api_key: Option<ApiKeySetting>,
    pub auth: Option<AuthMode>,
    pub discovery: Option<String>,
    pub models: Vec<String>,
}

#[derive(Debug, Clone)]
pub struct ModelsYml {
    pub(crate) doc: YamlDocument,
    snapshot: Snapshot,
}

impl ModelsYml {
    pub fn load(path: &Path) -> Result<Self> {
        let (snapshot, doc) = load_doc(path)?;
        Ok(Self { doc, snapshot })
    }

    pub fn snapshot(&self) -> &Snapshot { &self.snapshot }
    pub fn text(&self) -> &str { self.doc.text() }
    pub fn save(&mut self) -> Result<()> { self.snapshot.save_checked(self.doc.text().as_bytes()) }
    pub async fn validate(&self, validator: &dyn SettingsValidator) -> Result<()> { validator.check_models(self.doc.text()).await }

    pub fn providers(&self) -> Vec<ProviderEntry> {
        let map = self.doc.get(&["providers"]).and_then(Yaml::as_hash);
        map.into_iter().flatten().filter_map(|(k, v)| Some(read_provider(k.as_str()?, v))).collect()
    }

    pub fn provider(&self, id: &str) -> Option<ProviderEntry> {
        self.doc.get(&["providers", id]).map(|v| read_provider(id, v))
    }
}

fn read_provider(id: &str, v: &Yaml) -> ProviderEntry {
    let text = |k: &str| v[k].as_str().map(str::to_owned);
    ProviderEntry {
        id: id.to_owned(),
        base_url: text("baseUrl"),
        api: text("api"),
        api_key: v["apiKey"].as_str().map(|key| match key {
            _ if key.starts_with('!') => ApiKeySetting::Command,
            _ if is_env_var_name(key) => ApiKeySetting::EnvVar(key.to_owned()),
            _ => ApiKeySetting::Literal,
        }),
        auth: v["auth"].as_str().and_then(AuthMode::parse),
        discovery: v["discovery"]["type"].as_str().map(str::to_owned),
        models: v["models"].as_vec().map(|m| m.iter().filter_map(|m| m["id"].as_str().map(str::to_owned)).collect()).unwrap_or_default(),
    }
}
