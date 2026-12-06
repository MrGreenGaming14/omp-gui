pub mod mapper;
pub mod wire;

pub use mapper::Omp2Mapper;

use crate::kit::rpc::{id_key, v1_command, v1_result};
use crate::kit::{Cmd, Dialect, Engine, Frame, Framing, Fut, Incoming, Probe, RpcError, Start};
use omgui_contracts::harness::{Capabilities, Feature, HarnessModel, ModelSwitch, Prompt, SessionConfig, unsupported};
use omgui_core::{DecisionKind, SCHEMA_VERSION, SessionMode, TurnStatus};
use omgui_util::error::{Errc, Error, Result, fail};
use serde::Deserialize;
use serde_json::{Value as Json, json};
use tokio::process::Command;
use wire::{Input, ModelEntry, Reply};

pub const HARNESS: &str = "omp2";
pub const EXECUTABLE: &str = "omp";

struct Frames;

impl Framing for Frames {
    fn request(&self, id: &Json, method: &str, params: Json) -> Json {
        v1_command(Some(id), method, params)
    }

    fn notification(&self, method: &str, params: Json) -> Json {
        v1_command(None, method, params)
    }

    fn response(&self, _: Json, _: &str, result: Result<Json, RpcError>) -> Json {
        result.unwrap_or_default()
    }

    fn classify(&self, msg: Json) -> Option<Incoming> {
        if msg["type"] != "response" {
            return Some(Incoming::Notification { method: String::new(), params: msg });
        }
        Some(Incoming::Response { id: id_key(&msg["id"]), result: v1_result(&msg) })
    }
}

pub static DIALECT: Dialect<Omp2Mapper> = Dialect {
    harness: HARNESS,
    framing: &Frames,
    caps,
    launch,
    setup,
    decode: |m, w, frame| match frame {
        Frame::Note(_, frame) => m.input(w, Input::deserialize(frame)?).map(|()| Vec::new()),
        Frame::Request(..) | Frame::Response(..) | Frame::Closed(_) => Ok(Vec::new()),
    },
    command,
    models,
    ledger: |m| &mut m.ledger,
    quit: Some(|| json!({ "type": "quit", "id": "omgui-quit" })),
    new_mapper: |root, _| Ok(Omp2Mapper::new(root)),
    resume_mapper: |dom, _| Ok(Omp2Mapper::from_dom(dom)),
    import: None,
    export: None,
    probe: Probe::Session,
    delegation_access: &[],
    launch_review: |_| Ok(Vec::new()),
};

fn caps(_: Option<&Omp2Mapper>) -> Capabilities {
    let features = [Feature::Compaction, Feature::Subagents, Feature::OmpTools, Feature::AdvisorRules];
    let builder = Capabilities::builder().schema(SCHEMA_VERSION).features(&features).model_switch(ModelSwitch::PerTurn);
    builder.decisions(&[DecisionKind::Approval, DecisionKind::Question]).effort().build()
}

fn launch(command: &mut Command, config: &SessionConfig, start: &Start<'_>) -> Result<()> {
    let refuse = |what| Err(unsupported(HARNESS, what));
    if matches!(start, Start::Fork(_)) {
        return refuse("fork");
    }
    if !config.mcp_servers.is_empty() || !config.host_tools.is_empty() || !config.disabled_tools.is_empty() {
        return refuse("configuring tools over omp2 RPC");
    }
    if config.context.is_some() {
        return refuse("injecting project context over omp2 RPC");
    }
    if config.instructions.is_some() {
        return refuse("system instructions over omp2 RPC");
    }
    if config.model_role.is_some() || config.mode.is_some_and(|mode| mode != SessionMode::Normal) {
        return refuse("model roles or mode over omp2 RPC");
    }
    command.args(["--mode", "rpc"]);
    for (flag, value) in [("--resume", start.native()), ("--model", config.model.as_deref()), ("--thinking", config.effort.as_deref())] {
        command.args(value.map(|value| [flag, value]).into_iter().flatten());
    }
    Ok(())
}

fn setup<'a>(e: Engine<Omp2Mapper>, _: &'a SessionConfig, _: &'a Start<'a>) -> Fut<'a, Option<String>> {
    Box::pin(async move {
        e.request("set_dom_subscription", json!({ "enabled": true })).await.map_err(|error| match error.code {
            Errc::Rejected => Error::new(Errc::Unsupported, format!("doesn't stream omp2's DOM: {}", error.msg)),
            _ => error,
        })?;
        Ok(e.request("get_state", json!({})).await?["sessionId"].as_str().map(str::to_owned))
    })
}

fn command(e: Engine<Omp2Mapper>, cmd: Cmd) -> Fut<'static, Json> {
    Box::pin(async move {
        match cmd {
            Cmd::Prompt(prompt) => {
                let params = prompt_params(&prompt).await?;
                e.with(|m, w| m.begin(w, &prompt).map(drop))?;
                let sent = e.request("prompt", params).await;
                if sent.is_err() {
                    e.with(|m, w| m.finish(w, TurnStatus::Error))?;
                }
                sent
            }
            Cmd::Interrupt => e.request("abort", json!({})).await,
            Cmd::Answer(decision, answer) => {
                let reply = e.with(|m, w| m.answer(decision, &answer, w))?;
                let frame = serde_json::to_value(&reply)?;
                match reply {
                    Reply::Approve { .. } => e.request("approve", frame).await,
                    Reply::ExtensionUiResponse { .. } => e.send(&frame).map(|()| Json::Null),
                }
            }
            Cmd::SetModel(selection) => {
                if selection.role.is_some() {
                    return Err(unsupported(HARNESS, "setting a model role over RPC"));
                }
                let Some((provider, model)) = omgui_settings::models::selector::ModelRef::split(&selection.model) else {
                    return fail(Errc::InvalidArgument, format!("omp2 models are `provider/model`, got `{}`", selection.model));
                };
                e.request("set_model", json!({ "provider": provider, "modelId": model })).await
            }
            Cmd::SetEffort(level) => e.request("set_thinking_level", json!({ "level": level })).await,
            Cmd::Compact(instructions) => e.request("compact", instructions.map_or_else(|| json!({}), |text| json!({ "customInstructions": text }))).await,
            Cmd::Models => e.request("get_available_models", json!({})).await,
            Cmd::SetMode(_) => Err(unsupported(HARNESS, "set_mode")),
        }
    })
}

async fn prompt_params(prompt: &Prompt) -> Result<Json> {
    let (mut params, mut images) = (json!({ "message": prompt.text }), Vec::new());
    // Bound the inline RPC payload locally. Upstream may set tighter provider limits.
    let mut remaining_image_bytes = 20 * 1024 * 1024;
    for attachment in &prompt.attachments {
        let (mime, data) = crate::kit::attachment::image_base64(attachment, &mut remaining_image_bytes).await?.ok_or_else(|| unsupported(HARNESS, "attachments other than images"))?;
        images.push(json!({ "data": data, "mimeType": mime }));
    }
    if !images.is_empty() {
        params["images"] = images.into();
    }
    Ok(params)
}

fn models(data: Json) -> Result<Vec<HarnessModel>> {
    let models = Vec::<ModelEntry>::deserialize(&data["models"]).map_err(|e| Error::new(Errc::Protocol, format!("get_available_models: {e}")))?;
    let efforts = |reasoning: bool| if reasoning { omgui_settings::models::selector::EFFORTS.map(str::to_owned).to_vec() } else { Vec::new() };
    Ok(models.into_iter().map(|m| HarnessModel { id: format!("{}/{}", m.provider, m.id), name: if m.name.is_empty() { m.id } else { m.name }, efforts: efforts(m.reasoning), provider: m.provider }).collect())
}
