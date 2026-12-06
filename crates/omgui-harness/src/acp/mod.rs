mod host;
mod mapper;

use crate::antigravity;
use crate::kit::jsonrpc::METHOD_NOT_FOUND;
use crate::kit::rpc::{STARTUP_TIMEOUT, startup_error};
use crate::kit::{Cmd, Dialect, Engine, Frame, Fut, JsonRpc2, Out, Probe, RpcError, Start};
use host::Host;
use omgui_contracts::harness::{Capabilities, ContextDelivery, Feature, HarnessModel, HarnessSession, McpTransport, ModelSwitch, Prompt, SessionConfig, unsupported};
use omgui_core::{DecisionKind, Dom, DomWriter, SCHEMA_VERSION, attr};
use omgui_util::error::{Errc, Error, Result, fail};
pub(crate) use mapper::AcpMapper;
use mapper::{X_AGENT, select_option, select_values};
use serde_json::{Value as Json, json};
use std::collections::BTreeMap;
use std::path::Path;
use tokio::process::Command;

pub const HARNESS: &str = "acp";
const PROTOCOL_VERSION: u64 = 1;
/// The ACP mode that asks before acting; a delegated child runs in it so its permission requests reach the user.
const ASK_MODE: &str = "default";

pub static DIALECT: Dialect<AcpMapper> = Dialect {
    harness: HARNESS,
    framing: &JsonRpc2 { header: true },
    caps,
    launch,
    setup,
    decode,
    command,
    models: |offered| Ok(offered_models(&offered)),
    ledger: |m| &mut m.ledger,
    quit: None,
    new_mapper: |root, config| {
        let mut mapper = AcpMapper::new(root, config.model.clone(), Host::new(&config.cwd)?);
        mapper.delegated = config.delegated_access.is_some();
        Ok(mapper)
    },
    resume_mapper,
    import: None,
    export: None,
    probe: Probe::Handshake,
    delegation_access: &[],
    launch_review: |_| Ok(Vec::new()),
};

fn caps(m: Option<&AcpMapper>) -> Capabilities {
    let builder = Capabilities::builder().schema(SCHEMA_VERSION).decisions(&[DecisionKind::Approval]);
    let mut caps = builder.context(&[ContextDelivery::McpResource]).mcp_servers().build();
    if m.is_some_and(|m| m.initial_mode.is_some() && m.modes.iter().any(|mode| mode == "plan")) {
        caps.features.push(Feature::PlanMode);
    }
    if m.is_some_and(|m| m.models.is_some() || select_option(&m.config_options, "model").is_some()) {
        caps.model_switch = ModelSwitch::PerTurn;
    }
    caps.effort = m.is_some_and(|m| select_option(&m.config_options, "thought_level").is_some());
    caps
}

fn launch(_: &mut Command, config: &SessionConfig, start: &Start<'_>) -> Result<()> {
    match start {
        _ if !config.host_tools.is_empty() => Err(unsupported(HARNESS, "host tools")),
        Start::Fork(_) => Err(unsupported(HARNESS, "fork")),
        _ => Ok(()),
    }
}

fn resume_mapper(dom: &Dom, config: &SessionConfig) -> Result<AcpMapper> {
    let root = dom.root().ok_or_else(|| Error::new(Errc::Parse, "the session DOM is empty"))?;
    let model = config.model.clone().or_else(|| root.str_attr(attr::MODEL).map(str::to_owned));
    let mut mapper = AcpMapper::new(root.id, model, Host::new(&config.cwd)?);
    mapper.delegated = config.delegated_access.is_some();
    mapper.adopt(dom);
    Ok(mapper)
}

pub(crate) fn initialize_params(capabilities: Json) -> Json {
    json!({
        "protocolVersion": PROTOCOL_VERSION,
        "clientCapabilities": capabilities,
        "clientInfo": { "name": "omgui", "version": env!("CARGO_PKG_VERSION") },
    })
}

fn setup<'a>(e: Engine<AcpMapper>, config: &'a SessionConfig, start: &'a Start<'a>) -> Fut<'a, Option<String>> {
    Box::pin(async move {
        let agy = e.harness() == antigravity::HARNESS;
        let label = if agy { "Antigravity" } else { "ACP" };
        let boot = async {
            // A delegated child never gets to write through this client or run its terminals; agy writes nothing
            // through ACP itself, so this mostly denies a misbehaving or malicious agent.
            let capabilities = if config.delegated_access.is_some() {
                json!({ "fs": { "readTextFile": true, "writeTextFile": false }, "terminal": false })
            } else {
                json!({ "fs": { "readTextFile": true, "writeTextFile": true }, "terminal": true })
            };
            let params = initialize_params(capabilities);
            let failed = |stage: &str, error: RpcError| {
                if agy && error.code() == Some(antigravity::AUTH_REQUIRED) {
                    antigravity::sign_in_error()
                } else {
                    startup_error(label, stage, error)
                }
            };
            let mut init = e.request_raw("initialize", params).await.map_err(|error| failed("initialize", error))?;
            let version = init["protocolVersion"].as_u64();
            if version != Some(PROTOCOL_VERSION) {
                return fail(Errc::Unsupported, match version {
                    Some(version) => format!("the agent speaks ACP version {version}, this client speaks {PROTOCOL_VERSION}"),
                    None => format!("the agent didn't report a numeric ACP version; this client speaks {PROTOCOL_VERSION}"),
                });
            }
            let info = &init["agentInfo"];
            if agy {
                antigravity::check_version(info["version"].as_str(), config.delegated_access.is_some())?;
            }
            let name = info["name"].as_str().map(|name| info["version"].as_str().map_or_else(|| name.to_owned(), |version| format!("{name} {version}")));
            if let Start::Probe = start {
                return Ok(Some(name.unwrap_or_else(|| "ACP agent".to_owned())));
            }
            let agent = init["agentCapabilities"].take();
            let cwd = e.with(|m, w| {
                if let Some(name) = name {
                    w.set(m.root(), X_AGENT, name)?;
                }
                Ok(m.host.root().to_string_lossy().into_owned())
            })?;
            let mut params = json!({ "cwd": cwd, "mcpServers": mcp_servers(config, &agent)? });
            let (offered, native) = match start.native() {
                Some(_) if agent["loadSession"] != true => return Err(unsupported(HARNESS, "resume")),
                Some(native) => {
                    params["sessionId"] = native.into();
                    e.with(|m, _| Ok(m.load(native)))?;
                    (e.request_raw("session/load", params).await.map_err(|error| failed("session/load", error))?, None)
                }
                None => {
                    let created = e.request_raw("session/new", params).await.map_err(|error| failed("session/new", error))?;
                    let id = created["sessionId"].as_str().ok_or_else(|| Error::new(Errc::Protocol, "session/new returned no sessionId"))?.to_owned();
                    e.with(|m, _| Ok(m.native = Some(id.clone())))?;
                    (created, Some(id))
                }
            };
            adopt(&e, config, &offered).await.map_err(|error| Error::new(error.code, format!("Could not start {label} (config): {}", error.msg)))?;
            Ok(native)
        };
        match tokio::time::timeout(STARTUP_TIMEOUT, boot).await {
            Ok(result) => result,
            Err(_) => Err(startup_error(label, "startup", RpcError::StartTimeout(STARTUP_TIMEOUT))),
        }
    })
}

async fn adopt(e: &Engine<AcpMapper>, config: &SessionConfig, offered: &Json) -> Result<()> {
    let (models, modes) = (&offered["models"], &offered["modes"]);
    if let Some(current) = models["currentModelId"].as_str() {
        let wanted = config.model.as_deref().filter(|wanted| *wanted != current);
        match wanted {
            Some(model) if legacy_model_values(models).any(|m| m["modelId"] == model) => {
                switch(e, "model", model).await?;
                e.with(|m, w| m.model_changed(w, model))?;
            }
            Some(model) => return fail(Errc::Protocol, format!("the agent doesn't offer model {model}")),
            None => e.with(|m, w| m.model_changed(w, current))?,
        }
    }
    let model = config.model.as_deref().filter(|_| models.is_null());
    if let Some(model) = model
        && e.with(|m, _| Ok(select_option(&m.config_options, "model").is_none()))?
    {
        return fail(Errc::Unsupported, format!("the agent offers no way to select model {model}"));
    }
    for (category, value) in [("model", model), ("thought_level", config.effort.as_deref())] {
        let Some(value) = value else { continue };
        if e.with(|m, _| Ok(select_option(&m.config_options, category).is_some()))? {
            set_config_option(e, category, value).await?;
        }
    }
    let delegated = config.delegated_access.is_some();
    let Some(current) = modes["currentModeId"].as_str() else { return if delegated { ask_unsupported(&[]) } else { Ok(()) } };
    let available = modes["availableModes"].as_array().into_iter().flatten().filter_map(|m| m["id"].as_str().map(str::to_owned));
    let target = e.with(|m, w| {
        m.modes = available.collect();
        m.initial_mode = Some(current.to_owned());
        m.mode_changed(w, current)?;
        if delegated {
            return Ok(Some(m.modes.iter().any(|mode| mode == ASK_MODE).then(|| ASK_MODE.to_owned())));
        }
        Ok(config.mode.map(|mode| m.native_mode(mode)))
    })?;
    match target {
        Some(None) if delegated => e.with(|m, _| ask_unsupported(&m.modes)),
        Some(None) => Err(unsupported(HARNESS, "the configured mode")),
        Some(Some(target)) if target != current => {
            switch(e, "mode", &target).await?;
            e.with(|m, w| m.mode_changed(w, &target))
        }
        _ => Ok(()),
    }
}

/// Client-side actions a delegated child may never take, whatever it asks for.
fn client_action_refused(method: &str) -> bool {
    method == "fs/write_text_file" || method.starts_with("terminal/")
}

fn ask_unsupported(modes: &[String]) -> Result<()> {
    let offered = if modes.is_empty() { "none".to_owned() } else { modes.join(", ") };
    fail(Errc::Unsupported, format!("target_access_unsupported: the agent offers no ask-first `{ASK_MODE}` mode (it offers {offered})"))
}

async fn switch(e: &Engine<AcpMapper>, what: &str, id: &str) -> Result<Json> {
    let native = e.with(|m, _| Ok(m.native().to_owned()))?;
    let key = if what == "model" { "modelId" } else { "modeId" };
    e.request(&format!("session/set_{what}"), json!({ "sessionId": native, key: id })).await
}

async fn set_config_option(e: &Engine<AcpMapper>, category: &str, wanted: &str) -> Result<Json> {
    let (command, label) = if category == "model" { ("set_model", "model") } else { ("set_effort", "effort") };
    let (value, params) = e.with(|m, _| {
        let option = select_option(&m.config_options, category).ok_or_else(|| unsupported(HARNESS, command))?;
        let value = resolve_choice(option, label, wanted)?;
        let params = (option["currentValue"] != value.as_str()).then(|| json!({ "sessionId": m.native(), "configId": option["id"], "value": value }));
        Ok((value, params))
    })?;
    if let Some(params) = params {
        // The engine hands the reply to the mapper (which stores its `configOptions`) before `request` returns.
        e.request("session/set_config_option", params).await?;
    }
    let current = e.with(|m, _| Ok(select_option(&m.config_options, category).and_then(|option| option["currentValue"].as_str().map(str::to_owned))))?;
    if current.as_deref() == Some(value.as_str()) {
        return Ok(Json::String(value));
    }
    let still = current.map_or_else(String::new, |current| format!(" (it is still {current})"));
    fail(Errc::Protocol, format!("the agent didn't apply {label} {wanted}{still}"))
}

/// Maps a requested value onto one of the option's choices: an exact `value`, else the unique choice whose
/// `value` or `name` matches once case and punctuation are normalized (`gemini-3.8-flash` finds `Gemini 3.8 Flash`).
fn resolve_choice(option: &Json, label: &str, wanted: &str) -> Result<String> {
    let choices: Vec<(&str, &str)> = select_values(option).filter_map(|choice| {
        let value = choice["value"].as_str()?;
        Some((value, choice["name"].as_str().filter(|name| !name.is_empty() && *name != value).unwrap_or("")))
    }).collect();
    let list = |choices: &mut dyn Iterator<Item = &(&str, &str)>| {
        choices.map(|&(value, name)| if name.is_empty() { value.to_owned() } else { format!("{value} ({name})") }).collect::<Vec<_>>().join(", ")
    };
    if let Some(&(value, _)) = choices.iter().find(|(value, _)| *value == wanted) {
        return Ok(value.to_owned());
    }
    let key = normalized(wanted);
    let mut matches = choices.iter().filter(|(value, name)| !key.is_empty() && (normalized(value) == key || normalized(name) == key));
    match (matches.next(), matches.next()) {
        (Some(&(value, _)), None) => Ok(value.to_owned()),
        (Some(first), Some(second)) => {
            let candidates = list(&mut [first, second].into_iter().chain(matches));
            fail(Errc::Protocol, format!("{label} {wanted} is ambiguous, the agent offers {candidates}"))
        }
        _ if choices.is_empty() => fail(Errc::Protocol, format!("the agent doesn't offer {label} {wanted}; it offers no choices")),
        _ => fail(Errc::Protocol, format!("the agent doesn't offer {label} {wanted}; available: {}", list(&mut choices.iter()))),
    }
}

fn normalized(text: &str) -> String {
    let mut out = String::new();
    for c in text.chars().flat_map(char::to_lowercase) {
        if c.is_alphanumeric() {
            out.push(c);
        } else if !out.is_empty() && !out.ends_with('-') {
            out.push('-');
        }
    }
    out.truncate(out.trim_end_matches('-').len());
    out
}

fn legacy_model_values(models: &Json) -> impl Iterator<Item = &Json> {
    models["availableModels"].as_array().into_iter().flatten()
}

fn offered_models(offered: &Json) -> Vec<HarnessModel> {
    let (options, provider) = (&offered["configOptions"], offered["harness"].as_str().unwrap_or(HARNESS));
    let model = |m: &Json, key: &str| {
        let id = m[key].as_str()?;
        let name = m["name"].as_str().filter(|n| !n.is_empty()).unwrap_or(id);
        let efforts = select_option(options, "thought_level").filter(|_| offered["current"] == id).into_iter().flat_map(select_values).filter_map(|o| o["value"].as_str().map(str::to_owned)).collect();
        Some(HarnessModel { name: name.to_owned(), id: id.to_owned(), provider: provider.to_owned(), efforts })
    };
    if !offered["models"].is_null() {
        return legacy_model_values(&offered["models"]).filter_map(|m| model(m, "modelId")).collect();
    }
    select_option(options, "model").into_iter().flat_map(select_values).filter_map(|m| model(m, "value")).collect()
}

fn decode(m: &mut AcpMapper, w: &DomWriter, frame: Frame<'_>) -> Result<Vec<Out>> {
    let frames = match frame {
        Frame::Note("session/update", params) => m.session_update(w, params).map(|()| Vec::new())?,
        Frame::Note(..) => Vec::new(),
        Frame::Request(id, "session/request_permission", params) => m.permission(w, id.clone(), params)?,
        Frame::Request(_, method, params) => {
            if m.delegated && client_action_refused(method) {
                let refused = RpcError::Command { command: "request".into(), message: format!("`{method}` is not available to a delegated session"), code: Some(METHOD_NOT_FOUND.to_string()) };
                return Ok(vec![Out::Answer(Box::pin(std::future::ready(Err(refused))))]);
            }
            let (host, method, params) = (m.host.clone(), method.to_owned(), params.clone());
            return Ok(vec![Out::Answer(Box::pin(async move { host.serve(&method, params).await }))]);
        }
        Frame::Response(id, result) => m.response(w, id, result.as_ref().map_err(ToString::to_string))?,
        Frame::Closed(shutdown) => {
            m.scratch = None;
            m.host.release_all();
            m.closed(w, shutdown)?
        }
    };
    Ok(frames.into_iter().map(Out::Frame).collect())
}

fn command(e: Engine<AcpMapper>, cmd: Cmd) -> Fut<'static, Json> {
    Box::pin(async move {
        match cmd {
            Cmd::Prompt(prompt) => {
                let id = e.next_id();
                let sent = e.with(|m, w| {
                    m.prompt(w, id.to_string(), &prompt)?;
                    let params = json!({ "sessionId": m.native(), "prompt": prompt_blocks(&prompt) });
                    Ok(e.send(&json!({ "jsonrpc": "2.0", "id": id, "method": "session/prompt", "params": params })))
                })?;
                if let Err(error) = sent {
                    e.feed(|m, w| m.response(w, &id.to_string(), Err(error.msg.clone())))?;
                    return Err(error);
                }
            }
            Cmd::Interrupt => e.feed(|m, w| m.interrupt(w))?,
            Cmd::Answer(decision, answer) => e.feed(|m, w| Ok(vec![m.answer(decision, &answer, w)?]))?,
            Cmd::SetModel(selection) => {
                let offered = e.with(|m, _| Ok(m.models.as_ref().map(|models| legacy_model_values(models).any(|m| m["modelId"] == selection.model))))?;
                match (offered, &selection.role) {
                    (_, Some(_)) => return Err(unsupported(HARNESS, "model roles")),
                    (None, None) => return set_config_option(&e, "model", &selection.model).await,
                    (Some(false), None) => return fail(Errc::Protocol, format!("the agent doesn't offer model {}", selection.model)),
                    (Some(true), None) => {
                        switch(&e, "model", &selection.model).await?;
                        e.with(|m, _| Ok(m.model = Some(selection.model)))?;
                    }
                }
            }
            Cmd::SetMode(mode) => {
                let (target, current) = e.with(|m, _| Ok((m.native_mode(mode), m.mode_id().map(str::to_owned))))?;
                let target = target.ok_or_else(|| unsupported(HARNESS, "set_mode"))?;
                if current.as_deref() != Some(target.as_str()) {
                    switch(&e, "mode", &target).await?;
                    e.with(|m, w| m.mode_changed(w, &target))?;
                }
            }
            Cmd::Models => return e.with(|m, _| {
                if m.models.is_none() && select_option(&m.config_options, "model").is_none() {
                    return Err(unsupported(HARNESS, "listing models"));
                }
                Ok(json!({ "harness": e.harness(), "current": m.model, "models": m.models, "configOptions": m.config_options }))
            }),
            Cmd::SetEffort(effort) => return set_config_option(&e, "thought_level", &effort).await,
            Cmd::Compact(_) => return Err(unsupported(HARNESS, "compact")),
        }
        Ok(Json::Null)
    })
}

fn mcp_servers(config: &SessionConfig, agent: &Json) -> Result<Vec<Json>> {
    let pairs = |map: &BTreeMap<String, String>| map.iter().map(|(name, value)| json!({ "name": name, "value": value })).collect::<Vec<_>>();
    let http = agent["mcpCapabilities"]["http"] == true;
    let mut servers = Vec::new();
    for server in &config.mcp_servers {
        let entry = match &server.transport {
            McpTransport::Stdio { command, args, env } => json!({ "name": server.name, "command": command, "args": args, "env": pairs(env) }),
            McpTransport::Http { url, headers } if http => json!({ "type": "http", "name": server.name, "url": url, "headers": pairs(headers) }),
            McpTransport::Http { url, headers } if server.name == "loa" => {
                let exe = std::env::current_exe()?;
                let authorization = headers.get("Authorization").ok_or_else(|| Error::new(Errc::InvalidArgument, "loa needs a session token"))?;
                json!({
                    "name": server.name, "command": exe, "args": ["mcp-bridge"],
                    "env": [{"name":"OMGUI_LOA_URL","value":url},{"name":"OMGUI_LOA_AUTH","value":authorization}]
                })
            }
            McpTransport::Http { .. } => {
                tracing::warn!(server = %server.name, "the agent doesn't support HTTP MCP servers; starting without it");
                continue;
            }
        };
        servers.push(entry);
    }
    Ok(servers)
}

fn file_uri(path: &Path) -> String {
    let mut uri = String::from("file://");
    for &byte in path.as_os_str().as_encoded_bytes() {
        match byte {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'.' | b'_' | b'~' | b'/' => uri.push(char::from(byte)),
            other => uri.push_str(&format!("%{other:02X}")),
        }
    }
    uri
}

fn prompt_blocks(prompt: &Prompt) -> Vec<Json> {
    let mut blocks = vec![json!({ "type": "text", "text": prompt.text })];
    for attachment in &prompt.attachments {
        let name = attachment.path.file_name().unwrap_or(attachment.path.as_os_str()).to_string_lossy();
        let mut block = json!({ "type": "resource_link", "name": name, "uri": file_uri(&attachment.path) });
        if let Some(mime) = &attachment.mime {
            block["mimeType"] = json!(mime);
        }
        blocks.push(block);
    }
    blocks
}


#[cfg(test)]
mod mcp_tests {
    use super::*;
    use omgui_contracts::harness::McpServerSpec;

    #[test]
    fn loa_transport_negotiates_http_or_stdio() {
        let config = SessionConfig {
            mcp_servers: vec![McpServerSpec {
                name: "loa".into(),
                transport: McpTransport::Http {
                    url: "http://127.0.0.1:32123/loa".into(),
                    headers: BTreeMap::from([("Authorization".into(), "Bearer fixture".into())]),
                },
            }],
            ..Default::default()
        };
        let http = mcp_servers(&config, &json!({"mcpCapabilities":{"http":true}})).unwrap();
        assert_eq!(http[0]["type"], "http");
        assert_eq!(http[0]["headers"][0]["value"], "Bearer fixture");
        let stdio = mcp_servers(&config, &json!({})).unwrap();
        assert_eq!(stdio[0]["args"], json!(["mcp-bridge"]));
        assert_eq!(stdio[0]["env"][1], json!({"name":"OMGUI_LOA_AUTH","value":"Bearer fixture"}));
    }
}
