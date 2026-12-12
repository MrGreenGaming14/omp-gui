use super::*;

const CONFIG: &str = "# my omp settings\nmodelRoles:\n  default: anthropic/claude-x:high\n  smol: \"@default\"\nretry:\n  fallbackChains:\n    default:\n      - openai/gpt-y\nmodelProviderOrder:\n  - openai\nenabledModels:\n  - anthropic/*\n  - path: ~/work\n    models:\n      - openai/gpt-y\ndisabledProviders:\n  - ollama\n  - paths:\n      - ~/secret\n    providers:\n      - openai\ntheme:\n  dark: titanium\n";
const MODELS: &str = "providers:\n  gw:\n    baseUrl: https://gw.example.com/v1\n    api: openai-completions\n    apiKey: \"!op read op://dev/gw\"\n    headers:\n      X-Team: core\n    models:\n      - id: m1\n        name: Model One\n  anthropic:\n    modelOverrides:\n      claude-x:\n        name: Claude X (team)\n        contextWindow: 200000\n        cost:\n          input: 1\n";

fn load() -> (tempfile::TempDir, OmpConfig, ModelsYml, ModelSettings) {
    let dir = tempfile::tempdir().unwrap();
    std::fs::write(dir.path().join("config.yml"), CONFIG).unwrap();
    std::fs::write(dir.path().join("models.yml"), MODELS).unwrap();
    let config = OmpConfig::load(&dir.path().join("config.yml")).unwrap();
    let models = ModelsYml::load(&dir.path().join("models.yml")).unwrap();
    let s = read(&config, &models);
    (dir, config, models, s)
}

fn read(config: &OmpConfig, models: &ModelsYml) -> ModelSettings {
    let model = |provider: &str, id: &str| -> rpc::ModelInfo { serde_json::from_value(serde_json::json!({"id": id, "name": id, "provider": provider})).unwrap() };
    let available = [model("anthropic", "claude-x"), model("anthropic", "claude-z"), model("openai", "gpt-y")];
    settings(config, models, &available, &HashMap::from([("anthropic".into(), "Anthropic".into())]), Section::All)
}

fn field(key: &str, value: FieldValue) -> OverrideField {
    OverrideField { key: key.into(), value }
}

#[test]
fn reads_every_section() {
    let (_dir, config, _, s) = load();
    let roles = config.model_roles().unwrap();
    assert_eq!(roles[0].candidates[0].to_string(), "anthropic/claude-x:high");
    assert_eq!(config.fallback_chain("default").unwrap().unwrap()[0].to_string(), "openai/gpt-y");
    assert_eq!(roles[1].candidates[0].to_string(), "@default");
    assert_eq!(s.models.iter().map(|t| t.enabled).collect::<Vec<_>>(), [true, true, false]);
    let providers: Vec<_> = s.providers.iter().map(|p| (p.id.as_str(), p.name.as_str(), p.enabled)).collect();
    assert_eq!(providers, [("openai", "", true), ("anthropic", "Anthropic", true), ("ollama", "", false)]);
    let fields = vec![field("name", FieldValue::Text("Claude X (team)".into())), field("contextWindow", FieldValue::Int(200_000))];
    assert_eq!(s.overrides, [ModelOverride { selector: "anthropic/claude-x".into(), fields }]);
    let gw = CustomProvider { id: "gw".into(), base_url: "https://gw.example.com/v1".into(), api: "openai-completions".into(), models: vec!["m1".into()], ..Default::default() };
    assert_eq!(s.custom_providers, [gw]);
}

#[test]
fn saves_touch_only_changed_keys_and_read_back() {
    type Edit = fn(&mut ModelSettings);
    let (cfg, yml) = (Edited { config: true, models: false }, Edited { config: false, models: true });
    let cases: [(Edit, Edited, &[&str], &[&str]); 7] = [
        (|_| {}, Edited::default(), &[], &[]),
        (|s| s.models[2].enabled = true, cfg, &["enabledModels:\n  - path: ~/work\n"], &["anthropic/*"]),
        (|s| s.models[1].enabled = false, cfg, &["enabledModels:\n  - anthropic/claude-x\n  - path: ~/work\n"], &["anthropic/*"]),
        (
            |s| { s.providers.swap(0, 1); s.providers[2].enabled = true; s.providers[1].enabled = false },
            cfg,
            &["modelProviderOrder:\n  - anthropic\n  - openai\n  - ollama\n", "    providers:\n      - openai\n  - openai\n"],
            &["  - ollama\n  - path"],
        ),
        (|s| s.custom_providers.clear(), yml, &["providers:\n  anthropic:\n    modelOverrides:"], &["gw:"]),
        (
            |s| {
                s.overrides[0].fields = vec![field("contextWindow", FieldValue::Int(300_000)), field("maxTokens", FieldValue::Int(8_192))];
                s.overrides.push(ModelOverride { selector: "openai/gpt-y".into(), fields: vec![field("reasoning", FieldValue::Bool(true))] });
            },
            yml,
            &["contextWindow: 300000\n", "maxTokens: 8192\n", "cost:", "  openai:\n    modelOverrides:\n      gpt-y:\n        reasoning: true\n"],
            &["Claude X (team)"],
        ),
        (
            |s| {
                s.custom_providers[0].base_url = "https://gw2.example.com/v1".into();
                s.custom_providers[0].models.push("m2".into());
                s.custom_providers.push(CustomProvider { id: "local".into(), base_url: "http://127.0.0.1:8080/v1".into(), api_key_env: "LOCAL_KEY".into(), models: vec!["qwen".into()], ..Default::default() });
            },
            yml,
            &["baseUrl: https://gw2.example.com/v1\n", "apiKey: \"!op read op://dev/gw\"", "X-Team: core", "name: Model One\n      - id: m2\n", "  local:\n    baseUrl: http://127.0.0.1:8080/v1\n    apiKey: LOCAL_KEY\n"],
            &["auth:"],
        ),
    ];
    for (i, (edit, edited, present, absent)) in cases.into_iter().enumerate() {
        let (_dir, mut config, mut models, before) = load();
        let mut after = before.clone();
        edit(&mut after);
        assert_eq!(apply_settings(&mut config, &mut models, &before, &after).unwrap(), edited, "case {i}");
        let text = format!("{}{}", config.text(), models.text());
        assert_eq!(text == format!("{CONFIG}{MODELS}"), edited == Edited::default(), "case {i}");
        present.iter().for_each(|p| assert!(text.contains(p), "case {i}: {p:?} in\n{text}"));
        absent.iter().for_each(|a| assert!(!text.contains(a), "case {i}: {a:?} in\n{text}"));
        assert!(config.text().starts_with(CONFIG.split_once("modelProviderOrder").unwrap().0));
        assert_eq!(read(&config, &models), after, "case {i}");
    }
}

#[test]
fn refused_values_name_their_location() {
    type Edit = fn(&mut ModelSettings);
    let cases: [(Edit, &str); 3] = [
        (|s| s.models.iter_mut().for_each(|t| t.enabled = false), "Enabled models"),
        (|s| s.overrides[0].fields.push(field("temperature", FieldValue::Float(0.2))), "Model overrides › anthropic/claude-x"),
        (|s| s.custom_providers[0].api_key_env = "sk-pasted-secret".into(), "Custom providers › gw"),
    ];
    for (edit, location) in cases {
        let (_dir, mut config, mut models, before) = load();
        let mut after = before.clone();
        edit(&mut after);
        let errors = apply_settings(&mut config, &mut models, &before, &after).unwrap_err();
        assert_eq!(errors.iter().map(|e| e.location.as_str()).collect::<Vec<_>>(), [location]);
    }
}

#[test]
fn globs_match_selectors_and_bare_ids() {
    for (pattern, matches) in [("anthropic/*", true), ("claude-?", true), ("claude-x", true), ("openai/*", false), ("anthropic/claude", false)] {
        assert_eq!(pattern_matches(pattern, "anthropic", "claude-x"), matches, "{pattern}");
    }
}
