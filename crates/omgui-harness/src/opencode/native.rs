use super::mapper::{EXT_MESSAGE, EXT_PART, HARNESS, Mapper, X_FILE, X_MESSAGE, X_OC, X_PART, int_at, parse_object, str_at};
use crate::kit::{NativeCodec, NativeSession};
use omgui_contracts::harness::SessionConfig;
use omgui_core::{CallStatus, Dom, DomWriter, ElementKind as K, Node, NodeId, PatchSink, attr};
use omgui_util::LockExt;
use omgui_util::error::{Errc, Error, Result, fail};
use serde::Deserialize;
use serde_json::{Map, Value as Json, json};
use std::hash::{BuildHasher, Hasher};
use std::path::Path;
use std::sync::Mutex;

pub(super) fn ascending(prefix: &str, now_ms: i64) -> String {
    const BASE62: &[u8; 62] = b"0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    static CLOCK: Mutex<(i64, u64)> = Mutex::new((0, 0));
    let counter = {
        let mut clock = CLOCK.locked();
        if clock.0 != now_ms {
            *clock = (now_ms, 0);
        }
        clock.1 += 1;
        clock.1
    };
    let value = u64::try_from(now_ms).unwrap_or(0).wrapping_mul(0x1000).wrapping_add(counter) & 0xffff_ffff_ffff;
    let state = std::collections::hash_map::RandomState::new();
    let tail = (0..14u64).map(|i| {
        let mut h = state.build_hasher();
        h.write_u64(value ^ (counter << 16) ^ i);
        char::from(BASE62[usize::try_from(h.finish() % 62).unwrap_or(0)])
    });
    format!("{prefix}_{value:012x}{}", tail.collect::<String>())
}

#[derive(Deserialize)]
struct WithParts {
    info: Json,
    #[serde(default)]
    parts: Vec<Json>,
}

#[derive(Deserialize)]
struct ExportFile {
    info: Json,
    messages: Vec<WithParts>,
}

pub struct OpenCodeNative;

impl NativeCodec for OpenCodeNative {
    fn import(path: &Path, sink: &dyn PatchSink) -> Result<()> {
        let file: ExportFile = serde_json::from_str(&std::fs::read_to_string(path)?)?;
        let Some(id) = str_at(&file.info, "/id").map(str::to_owned) else { return fail(Errc::Parse, "the session has no id") };
        let Some(created) = int_at(&file.info, "/time/created") else { return fail(Errc::Parse, "the session has no time.created") };
        let w = DomWriter::new(sink);
        let mut mapper = Mapper::start(&w.at(created), &SessionConfig { session_id: id, ..SessionConfig::default() }, file.info)?;
        let mut last = created;
        for message in &file.messages {
            let at = int_at(&message.info, "/time/created").unwrap_or(last);
            mapper.message_updated(&w.at(at), &message.info)?;
            for part in &message.parts {
                let part_at = int_at(part, "/time/start").or_else(|| int_at(part, "/state/time/start")).unwrap_or(at);
                mapper.part_updated(&w.at(part_at), part)?;
            }
            last = int_at(&message.info, "/time/completed").unwrap_or(at).max(last);
        }
        mapper.finish(&w.at(last))
    }

    fn export(dom: &Dom, out: &Path) -> Result<()> {
        Ok(std::fs::write(out, serde_json::to_string_pretty(&export_value(dom)?)?)?)
    }

    fn discover(_home: &Path) -> Vec<NativeSession> {
        Vec::new()
    }
}

fn object(text: &str, node: &Node) -> Result<Json> {
    parse_object(text).map_err(|e| Error::new(Errc::Parse, format!("node {}: {e}", node.id)))
}

fn oc(node: &Node) -> Result<Json> {
    object(node.str_attr(X_OC).unwrap_or_default(), node)
}

fn fill(v: &mut Json, fields: impl IntoIterator<Item = (&'static str, Json)>) {
    for (ptr, value) in fields {
        let mut cur = &mut *v;
        let mut keys = ptr.split('/').skip(1).peekable();
        while let Some(key) = keys.next() {
            if !cur.is_object() {
                *cur = Json::Object(Map::new());
            }
            let Json::Object(map) = cur else { break };
            if keys.peek().is_none() {
                map.insert(key.to_owned(), value);
                break;
            }
            cur = map.entry(key.to_owned()).or_insert_with(|| Json::Object(Map::new()));
        }
    }
}

fn put(v: &mut Json, ptr: &'static str, value: Json) {
    fill(v, [(ptr, value)]);
}

fn split_model(model: &str) -> (&str, &str) {
    model.split_once('/').unwrap_or(("", model))
}

fn export_value(dom: &Dom) -> Result<Json> {
    let Some(root) = dom.root() else { return fail(Errc::Parse, "the session DOM is empty") };
    let created = root.int_attr(attr::CREATED).unwrap_or(0);
    let session_id = root.str_attr(attr::NATIVE_ID).map_or_else(|| ascending("ses", created), str::to_owned);
    let (title, cwd) = (root.str_attr(attr::TITLE), root.str_attr(attr::CWD));
    let mut info = oc(root)?;
    put(&mut info, "/id", json!(session_id));
    fill(&mut info, title.map(|t| ("/title", json!(t))).into_iter().chain(cwd.map(|c| ("/directory", json!(c)))));
    put(&mut info, "/time/created", json!(created));
    if root.attr(X_OC).is_none() {
        fill(&mut info, [("/slug", json!(session_id)), ("/projectID", json!("global")), ("/version", json!("omgui")), ("/time/updated", json!(created))]);
        fill(&mut info, [("/title", title.is_none()), ("/directory", cwd.is_none())].into_iter().filter(|(_, missing)| *missing).map(|(ptr, _)| (ptr, json!(""))));
    }
    let ctx = Ctx { session_id: &session_id, model: root.str_attr(attr::MODEL).unwrap_or_default(), cwd: cwd.unwrap_or_default() };
    let mut messages = Vec::new();
    for turn in dom.children_of_kind(root.id, K::Turn) {
        ctx.turn(dom, turn, &mut messages)?;
    }
    Ok(json!({ "info": info, "messages": messages }))
}

struct Ctx<'a> {
    session_id: &'a str,
    model: &'a str,
    cwd: &'a str,
}

struct Out {
    id: String,
    info: Json,
    parts: Vec<Json>,
}

impl Ctx<'_> {
    fn turn(&self, dom: &Dom, turn: &Node, messages: &mut Vec<Json>) -> Result<()> {
        let started = turn.int_attr(attr::STARTED).unwrap_or(0);
        let user_id = turn.str_attr(attr::ID).map_or_else(|| ascending("msg", started), str::to_owned);
        let mut user = oc(turn)?;
        fill(&mut user, [("/id", json!(user_id)), ("/sessionID", json!(self.session_id)), ("/role", json!("user")), ("/time/created", json!(started))]);
        if turn.attr(X_OC).is_none() {
            let (provider, model) = split_model(self.model);
            fill(&mut user, [("/agent", json!("build")), ("/model", json!({ "providerID": provider, "modelID": model }))]);
        }
        let mut out = vec![Out { id: user_id.clone(), info: user, parts: Vec::new() }];
        let mut synthetic = None;
        for node in dom.children(turn.id) {
            let owner = node.str_attr(X_MESSAGE);
            let mut owner_of = |out: &mut Vec<Out>| self.owner(out, &mut synthetic, owner, &user_id, started, node.id);
            let (message, mut part) = match node.kind {
                K::Ext if node.str_attr(attr::HARNESS) == Some(HARNESS) && node.str_attr(attr::TYPE) == Some(EXT_MESSAGE) => {
                    // Projected envelopes have no native identity. The ordinary
                    // assistant nodes below reconstruct their shared conversation.
                    let Some(id) = owner else {
                        if node.text == "{}" { continue }
                        return fail(Errc::Parse, format!("message ext {} has no x-message", node.id));
                    };
                    let mut info = object(&node.text, node)?;
                    fill(&mut info, [("/id", json!(id)), ("/sessionID", json!(self.session_id))]);
                    out.push(Out { id: id.to_owned(), info, parts: Vec::new() });
                    continue;
                }
                K::Ext if matches!(node.str_attr(attr::TYPE), Some(EXT_PART | super::CONTEXT_PART)) && node.str_attr(attr::HARNESS) == Some(HARNESS) => {
                    // A projected part is a label without an exportable payload.
                    let Some(id) = node.str_attr(X_PART) else { continue };
                    let mut part = object(node.str_attr(X_FILE).unwrap_or(&node.text), node)?;
                    put(&mut part, "/id", json!(id));
                    (owner_of(&mut out), part)
                }
                K::Message => {
                    let message = if node.str_attr(attr::ROLE) == Some("user") && owner.is_none() { 0 } else { owner_of(&mut out) };
                    let thinking = node.is_thinking();
                    let mut part = oc(node)?;
                    let id = node.str_attr(attr::ID).map_or_else(|| ascending("prt", started), str::to_owned);
                    fill(&mut part, [("/id", json!(id)), ("/type", json!(if thinking { "reasoning" } else { "text" })), ("/text", json!(node.text))]);
                    if thinking && node.attr(X_OC).is_none() {
                        put(&mut part, "/time/start", json!(started));
                    }
                    (message, part)
                }
                K::Call => (owner_of(&mut out), call(dom, node)?),
                _ => continue,
            };
            fill(&mut part, [("/sessionID", json!(self.session_id)), ("/messageID", json!(out[message].id))]);
            out[message].parts.push(part);
            if node.is_user_message() && node.attr(attr::PROMPT_CONTEXT).is_some() {
                use omgui_contracts::harness::{message_context, with_context};
                let context = message_context(node)?;
                let record = &mut out[message];
                if record.info.get("system").is_none() {
                    let system = with_context("", context.iter().filter_map(|block| block.instruction()));
                    if !system.is_empty() { put(&mut record.info, "/system", json!(system)); }
                }
                let echoed = owner.is_some() && dom.children_of_kind(turn.id, K::Ext).any(|part|
                    part.str_attr(attr::TYPE) == Some(super::CONTEXT_PART) && part.str_attr(X_MESSAGE) == owner);
                if !echoed && let Some(mut note) = super::context_notes(&context) {
                    fill(&mut note, [("/id", json!(ascending("prt", started))), ("/sessionID", json!(self.session_id)), ("/messageID", json!(record.id))]);
                    record.parts.push(note);
                }
            }
        }
        messages.extend(out.into_iter().map(|m| json!({ "info": m.info, "parts": m.parts })));
        Ok(())
    }

    fn owner(&self, out: &mut Vec<Out>, synthetic: &mut Option<usize>, owner: Option<&str>, user_id: &str, started: i64, node: NodeId) -> usize {
        if let Some(i) = owner.and_then(|o| out.iter().position(|m| m.id == o)).or(*synthetic) {
            return i;
        }
        let (provider, model) = split_model(self.model);
        let id = ascending("msg", started + i64::try_from(node.0).unwrap_or(0));
        let info = json!({
            "id": id, "sessionID": self.session_id, "role": "assistant", "time": { "created": started }, "parentID": user_id,
            "modelID": model, "providerID": provider, "mode": "build", "agent": "build", "path": { "cwd": self.cwd, "root": self.cwd },
            "cost": 0, "tokens": { "input": 0, "output": 0, "reasoning": 0, "cache": { "read": 0, "write": 0 } },
        });
        out.push(Out { id, info, parts: Vec::new() });
        *synthetic = Some(out.len() - 1);
        out.len() - 1
    }
}

fn call(dom: &Dom, node: &Node) -> Result<Json> {
    let mut part = oc(node)?;
    let started = node.int_attr(attr::STARTED);
    let id = node.str_attr(X_PART).map_or_else(|| ascending("prt", started.unwrap_or(0)), str::to_owned);
    let status = str_at(&part, "/state/status").map_or_else(
        || match node.str_attr(attr::STATUS).and_then(CallStatus::parse) {
            Some(CallStatus::Pending) => "pending".to_owned(),
            Some(CallStatus::Running) => "running".to_owned(),
            Some(CallStatus::Error | CallStatus::Cancelled) => "error".to_owned(),
            _ => "completed".to_owned(),
        },
        str::to_owned,
    );
    let call_id = node.str_attr(attr::CALL_ID).unwrap_or(&id).to_owned();
    fill(&mut part, [("/id", json!(id)), ("/type", json!("tool")), ("/callID", json!(call_id)), ("/tool", json!(node.str_attr(attr::TOOL).unwrap_or(""))), ("/state/status", json!(status))]);
    let text = |kind| dom.children_of_kind(node.id, kind).next().map_or("", |n| n.text.as_str());
    let input = text(K::Input);
    match status.as_str() {
        "pending" => put(&mut part, "/state/raw", json!(input)),
        _ => put(&mut part, "/state/input", parse_object(input).unwrap_or_else(|_| json!({ "raw": input }))),
    }
    if let Some(title) = node.str_attr(attr::TITLE) {
        put(&mut part, "/state/title", json!(title));
    }
    match status.as_str() {
        "completed" => put(&mut part, "/state/output", json!(text(K::Result))),
        "error" => put(&mut part, "/state/error", json!(text(K::Result))),
        _ => {}
    }
    if node.attr(X_OC).is_none() {
        let start = started.unwrap_or(0);
        match status.as_str() {
            "pending" => put(&mut part, "/state/input", Json::Object(Map::new())),
            "running" => put(&mut part, "/state/time/start", json!(start)),
            _ => fill(&mut part, [("/state/time/start", json!(start)), ("/state/time/end", json!(node.int_attr(attr::ENDED).unwrap_or(start)))]),
        }
        if status == "completed" {
            if node.str_attr(attr::TITLE).is_none() {
                put(&mut part, "/state/title", json!(""));
            }
            put(&mut part, "/state/metadata", Json::Object(Map::new()));
        }
    }
    Ok(part)
}
