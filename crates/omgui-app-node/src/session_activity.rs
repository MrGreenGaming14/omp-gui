use std::path::{Path, PathBuf};
use std::sync::Arc;

use napi::{Error, Result, Status};
use napi_derive::napi;
use omgui_app::session_activity::{attr_of, job_kind, job_label, transcript_ref};
use omgui_contracts_base::activity_timeline::TimelineUpdate;
use omgui_contracts_harness::{Availability, AvailabilityStatus, Feature};
use omgui_core::{Dom, JobKind, MemorySink, NodeId, attr};
use omgui_harness::registry::{HARNESSES, Harness, HarnessEnv, find};
use omgui_settings::app::ConfigStore;
use serde::Serialize;
use serde_json::Value;

use crate::runtime::{Lease, blocking, exclusive};
use crate::{not_running, operation_error, preferences, transcript, validate_session_id};

const MAX_QUESTION_BYTES: usize = 65_536;
const MAX_EXECUTABLE_BYTES: usize = 4_096;

fn invalid(message: impl Into<String>) -> Error {
    Error::new(Status::InvalidArg, message.into())
}

fn parse_node_id(text: &str) -> Result<u64> {
    if !text.is_empty()
        && text.len() <= 20
        && text.bytes().all(|b| b.is_ascii_digit())
        && !(text.len() > 1 && text.starts_with('0'))
        && let Ok(id) = text.parse::<u64>()
        && id >= 1
    {
        return Ok(id);
    }
    Err(invalid("Node ID must be a positive unsigned 64-bit integer"))
}

fn validate_btw_record_id(record_id: Option<&str>) -> Result<()> {
    if let Some(id) = record_id
        && (id.is_empty() || id.len() > 128 || id.chars().any(char::is_control))
    {
        return Err(invalid("Invalid side question record ID"));
    }
    Ok(())
}

fn harness_label(id: &str) -> String {
    find(id).map_or_else(|| id.to_owned(), |entry| entry.label.to_owned())
}

fn sanitize_readonly_transcript(dom: &Dom) -> Value {
    let mut projected = transcript::project(dom);
    projected["working"] = Value::Bool(false);
    projected["decisions"] = Value::Array(Vec::new());
    if let Some(map) = projected.as_object_mut() {
        map.remove("composerActivity");
    }
    projected
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
struct HarnessDiagnostic {
    id: String,
    label: String,
    program: String,
    server_url: bool,
    is_default: bool,
    available: bool,
    status: &'static str,
    version: Option<String>,
    detail: Option<String>,
    executable: Option<String>,
    configured: Option<String>,
    recovery_hint: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
struct HarnessesOverview {
    default_id: String,
    harnesses: Vec<HarnessDiagnostic>,
}

fn availability_status_key(status: AvailabilityStatus) -> &'static str {
    match status {
        AvailabilityStatus::Ready => "ready",
        AvailabilityStatus::NotInstalled => "notInstalled",
        AvailabilityStatus::Unreachable => "unreachable",
        AvailabilityStatus::Incompatible => "incompatible",
        AvailabilityStatus::Failed => "failed",
        AvailabilityStatus::Unknown => "unknown",
    }
}

fn recovery_hint(entry: &Harness, availability: &Availability, omp_ready: bool) -> Option<String> {
    if availability.is_ready() || availability.status == AvailabilityStatus::Unknown {
        return None;
    }
    match entry.id {
        "claude-code" | "codex" => {
            let action = if availability.status == AvailabilityStatus::NotInstalled {
                "Install"
            } else {
                "Update or reinstall"
            };
            Some(format!(
                "{action} the {} CLI, or set its executable in Harnesses. Then choose Recheck.",
                entry.label
            ))
        }
        "omp2" => {
            let fallback = if omp_ready {
                " Use regular omp for now."
            } else {
                ""
            };
            Some(format!(
                "Use an omp build with RPC DOM streaming. Set its executable in Harnesses, then choose Recheck.{fallback}"
            ))
        }
        _ => None,
    }
}

async fn probe_harnesses_overview(lease: &Lease) -> Result<HarnessesOverview> {
    let app = lease.app().cloned();
    let data_dir = lease.data_dir().to_owned();
    let (default_id, targets) = blocking(move || {
        let settings = ConfigStore::in_dir(&data_dir)
            .load()
            .map_err(|error| operation_error("Load harness settings", error))?
            .harness;
        let default_id = if let Some(app) = &app {
            app.refresh_harnesses()
                .map_err(|error| operation_error("Load harness settings", error))?
        } else {
            settings.default.clone()
        };
        let env = HarnessEnv::default();
        let targets: Vec<_> = HARNESSES
            .iter()
            .map(|entry| {
                let configured = settings.executables.get(entry.id).cloned();
                let adapter = app
                    .as_ref()
                    .and_then(|loaded| loaded.adapter(entry.id))
                    .unwrap_or_else(|| (entry.build)(&env, configured.clone()));
                (entry, configured, adapter)
            })
            .collect();
        Ok((default_id, targets))
    })
    .await?;

    let probed = futures::future::join_all(targets.into_iter().map(
        |(entry, configured, adapter)| async move {
            let availability = adapter.availability().await;
            (entry, configured, availability)
        },
    ))
    .await;

    let omp_ready = probed
        .iter()
        .any(|(entry, _, availability)| entry.id == "omp" && availability.is_ready());

    let harnesses = probed
        .into_iter()
        .map(|(entry, configured, availability)| {
            let available = availability.is_ready();
            let status = availability_status_key(availability.status);
            let version = availability.version.clone();
            let detail = availability
                .detail
                .as_deref()
                .filter(|d| Some(*d) != version.as_deref())
                .map(str::to_owned);
            let hint = recovery_hint(entry, &availability, omp_ready);
            HarnessDiagnostic {
                id: entry.id.to_owned(),
                label: entry.label.to_owned(),
                program: entry.program.to_owned(),
                server_url: entry.traits.server_url,
                is_default: entry.id == default_id,
                available,
                status,
                version,
                detail,
                executable: availability.executable.map(|p| p.display().to_string()),
                configured: configured.map(|p| p.display().to_string()),
                recovery_hint: hint,
            }
        })
        .collect();

    Ok(HarnessesOverview {
        default_id,
        harnesses,
    })
}

#[napi]
pub(crate) async fn session_activity(data_dir: String, session_id: String) -> Result<String> {
    validate_session_id(&session_id)?;
    Lease::acquire(data_dir)
        .await?
        .history(move |app| {
            let app = app.ok_or_else(|| Error::from_reason(format!("Session {session_id} doesn't exist")))?;
            let snapshot = app
                .session_activity(&session_id)
                .map_err(|error| operation_error("Read session activity", error))?;
            serde_json::to_string(&snapshot)
                .map_err(|error| operation_error("Serialize session activity", error))
        })
        .await
}

/// Find a subagent job's transcript through its delegated session, recorded reference or live agent.
async fn agent_transcript(data_dir: String, session_id: String, node_id: String) -> Result<(String, Arc<Dom>)> {
    validate_session_id(&session_id)?;
    let node_id = parse_node_id(&node_id)?;
    let lease = Lease::acquire(data_dir).await?;
    let history = lease
        .history_app()?
        .ok_or_else(|| Error::from_reason(format!("Session {session_id} doesn't exist")))?;
    let snapshot = |id: String| {
        let app = history.clone();
        blocking(move || app.snapshot(&id).map_err(|error| operation_error("Read subagent transcript", error)))
    };
    let parent = snapshot(session_id.clone()).await?;
    let job = parent
        .get(NodeId(node_id))
        .filter(|node| job_kind(node) == Some(JobKind::Subagent))
        .ok_or_else(|| Error::from_reason("Subagent job not found"))?;
    let title = {
        let run = omgui_app::session_activity::agent_title(job, None);
        if run.is_empty() {
            job_label(job).to_owned()
        } else {
            run.to_owned()
        }
    };
    let dom = if job.attr(attr::DELEGATED_ACCESS).is_some() {
        let child = attr_of(job, attr::SESSION)
            .ok_or_else(|| Error::from_reason("Delegated subagent session is unavailable"))?;
        validate_session_id(child)?;
        snapshot(child.to_owned()).await?
    } else if let Some(reference) = transcript_ref(job) {
        let known = history
            .library()
            .ids()
            .map_err(|error| operation_error("List sessions", error))?
            .iter()
            .any(|id| id == reference);
        if known {
            snapshot(reference.to_owned()).await?
        } else {
            let path = PathBuf::from(reference);
            if !path.is_file() {
                return Err(Error::from_reason("The subagent's transcript isn't on this machine"));
            }
            let app = lease.load().await?;
            let harness = parent
                .root()
                .and_then(|root| root.str_attr(attr::HARNESS))
                .ok_or_else(|| Error::from_reason("The parent session has no recorded harness"))?;
            let adapter = app
                .adapter(harness)
                .ok_or_else(|| Error::from_reason("The parent session's harness isn't supported here"))?;
            blocking(move || {
                let sink = MemorySink::new();
                adapter
                    .import(&path, &sink)
                    .map_err(|error| operation_error("Read subagent transcript", error))?;
                Ok(Arc::new(sink.dom()))
            })
            .await?
        }
    } else if let Some(agent_id) = attr_of(job, attr::ID) {
        let app = lease
            .app()
            .ok_or_else(|| Error::from_reason("No transcript is available for this subagent"))?;
        let running = app
            .binding(&session_id)
            .ok_or_else(|| Error::from_reason("No transcript is available for this subagent"))?;
        let supported = app.adapter(running.harness()).is_some_and(|adapter| {
            let caps = adapter.capabilities();
            caps.has(Feature::SubagentTranscripts) || caps.has(Feature::SubagentMessages)
        });
        if !supported {
            return Err(Error::from_reason("This harness does not expose subagent transcripts"));
        }
        let read = running
            .subagent_transcript(agent_id)
            .await
            .map_err(|error| operation_error("Read subagent transcript", error))?;
        Arc::new(read.dom)
    } else {
        return Err(Error::from_reason("No transcript is available for this subagent"));
    };
    Ok((title, dom))
}

#[derive(Serialize)]
struct TimelineResponse {
    #[serde(flatten)]
    update: TimelineUpdate,
    live: bool,
}

#[napi]
pub(crate) async fn session_timeline(data_dir: String, session_id: String, revision: Option<String>) -> Result<String> {
    validate_session_id(&session_id)?;
    let after = revision.as_deref().map(|value| match value {
        "0" => Ok(0),
        other => parse_node_id(other),
    }).transpose()?;
    Lease::acquire(data_dir).await?.history(move |app| {
        let app = app.ok_or_else(|| Error::from_reason(format!("Session {session_id} doesn't exist")))?;
        // Same local-journal boundary as Chat. Never dispatch to a grant or child stream.
        let update = app.library().activity_timeline(&session_id, after)
            .map_err(|error| operation_error("Read session activity timeline", error))?;
        let live = app.binding(&session_id).is_some_and(|binding|
            binding.state() != omgui_contracts_harness::SessionState::Closed);
        serde_json::to_string(&TimelineResponse { update, live })
            .map_err(|error| operation_error("Serialize session activity timeline", error))
    }).await
}

#[napi]
pub(crate) async fn session_agent_transcript(
    data_dir: String,
    session_id: String,
    node_id: String,
) -> Result<String> {
    let (title, dom) = agent_transcript(data_dir, session_id, node_id).await?;
    Ok(serde_json::json!({ "title": title, "transcript": sanitize_readonly_transcript(&dom) }).to_string())
}

/// The Live Agents card shows only this tail, so the rest of the transcript never leaves native code.
#[napi]
pub(crate) async fn session_agent_transcript_preview(
    data_dir: String,
    session_id: String,
    node_id: String,
) -> Result<String> {
    let (_, dom) = agent_transcript(data_dir, session_id, node_id).await?;
    Ok(transcript::preview(&dom).to_string())
}

#[napi]
pub(crate) async fn session_agent_detach(
    data_dir: String,
    session_id: String,
    node_id: String,
) -> Result<String> {
    validate_session_id(&session_id)?;
    let node_id = parse_node_id(&node_id)?;
    let lease = Lease::acquire(data_dir).await?;
    let app = lease.app().ok_or_else(|| not_running(&session_id))?.clone();
    blocking(move || {
        app.detach_session_agent(&session_id, node_id)
            .map_err(|error| operation_error("Detach subagent", error))
    })
    .await
}

#[napi]
pub(crate) async fn session_job_stop(
    data_dir: String,
    session_id: String,
    node_id: String,
) -> Result<()> {
    validate_session_id(&session_id)?;
    let node_id = parse_node_id(&node_id)?;
    let lease = Lease::acquire(data_dir).await?;
    let app = lease.app().ok_or_else(|| not_running(&session_id))?;
    app.stop_session_job(&session_id, node_id)
        .await
        .map_err(|error| operation_error("Stop job", error))
}

#[napi]
pub(crate) async fn session_tree(data_dir: String, session_id: String) -> Result<String> {
    validate_session_id(&session_id)?;
    Lease::acquire(data_dir)
        .await?
        .history(move |app| {
            let app = app.ok_or_else(|| Error::from_reason(format!("Session {session_id} doesn't exist")))?;
            let snapshot = app
                .session_tree(&session_id, harness_label)
                .map_err(|error| operation_error("Read session tree", error))?;
            serde_json::to_string(&snapshot)
                .map_err(|error| operation_error("Serialize session tree", error))
        })
        .await
}

#[napi]
pub(crate) async fn session_tree_fork(
    data_dir: String,
    session_id: String,
    node_id: String,
) -> Result<String> {
    validate_session_id(&session_id)?;
    let node_id = parse_node_id(&node_id)?;
    let lease = Lease::acquire(data_dir).await?;
    let _projects = lease.lock_projects().await;
    let app = lease.load().await?;
    blocking({
        let app = app.clone();
        move || {
            app.refresh_harnesses()
                .map_err(|error| operation_error("Load harness settings", error))
                .map(drop)
        }
    })
    .await?;
    app.fork_at_turn(&session_id, node_id)
        .await
        .map_err(|error| operation_error("Fork session", error))
}

#[napi]
pub(crate) async fn session_tree_rewind(
    data_dir: String,
    session_id: String,
    node_id: String,
) -> Result<String> {
    validate_session_id(&session_id)?;
    let node_id = parse_node_id(&node_id)?;
    let lease = Lease::acquire(data_dir).await?;
    let _projects = lease.lock_projects().await;
    let app = lease.load().await?;
    blocking({
        let app = app.clone();
        move || {
            app.refresh_harnesses()
                .map_err(|error| operation_error("Load harness settings", error))
                .map(drop)
        }
    })
    .await?;
    let outcome = app
        .rewind_to_turn(&session_id, node_id)
        .await
        .map_err(|error| operation_error("Rewind session", error))?;
    serde_json::to_string(&outcome)
        .map_err(|error| operation_error("Serialize rewind result", error))
}

#[napi]
pub(crate) async fn session_btw(data_dir: String, session_id: String) -> Result<String> {
    validate_session_id(&session_id)?;
    Lease::acquire(data_dir)
        .await?
        .history(move |app| {
            let app = app.ok_or_else(|| Error::from_reason(format!("Session {session_id} doesn't exist")))?;
            let snapshot = app
                .btw_snapshot(&session_id)
                .map_err(|error| operation_error("Read side questions", error))?;
            serde_json::to_string(&snapshot)
                .map_err(|error| operation_error("Serialize side questions", error))
        })
        .await
}

#[napi]
pub(crate) async fn session_btw_ask(
    data_dir: String,
    session_id: String,
    question: String,
    record_id: Option<String>,
) -> Result<String> {
    validate_session_id(&session_id)?;
    validate_btw_record_id(record_id.as_deref())?;
    if question.len() > MAX_QUESTION_BYTES || question.contains('\0') || question.trim().is_empty() {
        return Err(invalid("Enter a valid side question"));
    }
    let lease = Lease::acquire(data_dir).await?;
    let app = lease
        .app()
        .ok_or_else(|| Error::from_reason("Send a message first to start this session"))?;
    let record = app
        .btw_ask(&session_id, question, record_id)
        .await
        .map_err(|error| operation_error("Ask side question", error))?;
    serde_json::to_string(&record)
        .map_err(|error| operation_error("Serialize side question", error))
}

#[napi]
pub(crate) async fn session_btw_cancel(
    data_dir: String,
    session_id: String,
    record_id: Option<String>,
) -> Result<bool> {
    validate_session_id(&session_id)?;
    validate_btw_record_id(record_id.as_deref())?;
    let lease = Lease::acquire(data_dir).await?;
    let app = lease.app().ok_or_else(|| not_running(&session_id))?;
    app.btw_cancel(&session_id, record_id)
        .await
        .map_err(|error| operation_error("Cancel side question", error))
}

#[napi]
pub(crate) async fn harnesses_overview(data_dir: String) -> Result<String> {
    let lease = Lease::acquire(data_dir).await?;
    let overview = probe_harnesses_overview(&lease).await?;
    serde_json::to_string(&overview)
        .map_err(|error| operation_error("Serialize harnesses", error))
}

#[napi]
pub(crate) async fn harnesses_set_default(data_dir: String, id: String) -> Result<String> {
    let entry = find(&id).ok_or_else(|| invalid(format!("Unknown harness {id:?}")))?;
    let lease = Lease::acquire(data_dir.clone()).await?;
    let data_for_probe = lease.data_dir().to_owned();
    let app_for_probe = lease.app().cloned();
    let adapter = blocking(move || {
        if let Some(app) = &app_for_probe {
            app.refresh_harnesses()
                .map_err(|error| operation_error("Load harness settings", error))?;
            Ok(app.adapter(entry.id).unwrap_or_else(|| (entry.build)(&HarnessEnv::default(), None)))
        } else {
            let settings = ConfigStore::in_dir(&data_for_probe)
                .load()
                .map_err(|error| operation_error("Load harness settings", error))?
                .harness;
            Ok((entry.build)(&HarnessEnv::default(), settings.executables.get(entry.id).cloned()))
        }
    })
    .await?;
    let availability = adapter.availability().await;
    if !availability.is_ready() {
        return Err(Error::from_reason(format!("{} is unavailable", entry.label)));
    }
    drop(lease);

    let id_for_edit = id.clone();
    exclusive(data_dir.clone(), move |path, app, _| async move {
        blocking(move || {
            preferences::set_harness_default(&path, &id_for_edit)?;
            if let Some(app) = app {
                app.refresh_harnesses()
                    .map_err(|error| operation_error("Reload harness settings", error))?;
            }
            Ok(())
        })
        .await
    })
    .await?;

    let lease = Lease::acquire(data_dir).await?;
    let overview = probe_harnesses_overview(&lease).await?;
    serde_json::to_string(&overview)
        .map_err(|error| operation_error("Serialize harnesses", error))
}

#[napi]
pub(crate) async fn harnesses_set_executable(
    data_dir: String,
    id: String,
    executable: Option<String>,
) -> Result<String> {
    let entry = find(&id).ok_or_else(|| invalid(format!("Unknown harness {id:?}")))?;
    if entry.traits.server_url {
        return Err(invalid("Server-based harnesses do not use a local executable path"));
    }
    // The host passes only a path the user picked in a native file dialog, or none to reset.
    if let Some(value) = executable.as_deref()
        && (value.is_empty() || value.len() > MAX_EXECUTABLE_BYTES || value.chars().any(char::is_control)
            || !Path::new(value).is_absolute() || !Path::new(value).is_file())
    {
        return Err(invalid("Choose an existing program file"));
    }
    let path_value = executable.map(PathBuf::from);
    let id_for_edit = id.clone();
    exclusive(data_dir.clone(), move |path, app, _| async move {
        blocking(move || {
            preferences::set_harness_executable(&path, &id_for_edit, path_value.as_deref())?;
            if let Some(app) = app {
                app.refresh_harnesses()
                    .map_err(|error| operation_error("Reload harness settings", error))?;
            }
            Ok(())
        })
        .await
    })
    .await?;

    let lease = Lease::acquire(data_dir).await?;
    let overview = probe_harnesses_overview(&lease).await?;
    serde_json::to_string(&overview)
        .map_err(|error| operation_error("Serialize harnesses", error))
}

#[cfg(test)]
mod tests {
    use super::*;
    use omgui_core::{Draft, ElementKind};

    #[tokio::test]
    async fn session_timeline_rejects_grant_only_session_ids() {
        let dir = tempfile::tempdir().unwrap();
        let data_dir = dir.path().to_str().unwrap().to_owned();
        let app = Lease::acquire(data_dir.clone()).await.unwrap().open_history().unwrap();
        let journal = app.library().create("shared").unwrap();
        let w = omgui_core::DomWriter::new(&*journal.writer).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, "shared".into()), (attr::HARNESS, "omp".into()),
            (attr::NODE, "local".into()), (attr::CREATED, omgui_core::Value::Int(1)),
        ], "").unwrap();
        w.insert(root, ElementKind::Turn, [(attr::STATUS, "done")], "").unwrap();
        let peer = omgui_app::remote::key("peer-a", "shared");
        let err = session_timeline(data_dir.clone(), peer.to_string(), None).await.unwrap_err();
        assert_eq!(err.status, Status::InvalidArg);
        let response = session_timeline(data_dir.clone(), "shared".into(), None).await.unwrap();
        let response: Value = serde_json::from_str(&response).unwrap();
        assert_eq!(response["rows"][0]["kind"], "turn");
        assert_eq!(response["harness"], "omp");
        app.library().close("shared").unwrap();
        crate::runtime::shutdown(data_dir).await.unwrap();
    }

    #[tokio::test]
    async fn session_timeline_live_deltas_reopen_fork_and_rewind() {
        let dir = tempfile::tempdir().unwrap();
        let data_dir = dir.path().to_str().unwrap().to_owned();
        let app = Lease::acquire(data_dir.clone()).await.unwrap().open_history().unwrap();
        let journal = app.library().create("source").unwrap();
        let w = omgui_core::DomWriter::new(&*journal.writer).at(10);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, "source".into()), (attr::HARNESS, "codex".into()),
            (attr::NODE, "local".into()), (attr::CREATED, omgui_core::Value::Int(1)),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, "running")], "").unwrap();
        let call = w.insert(turn, ElementKind::Call, [(attr::TOOL, "shell")], "").unwrap();
        let user = w.insert(turn, ElementKind::Message, [(attr::ROLE, "user")], "inspect").unwrap();
        let fork_at = journal.writer.seq();
        let read = |id: &'static str, after: Option<u64>| {
            let data_dir = data_dir.clone();
            async move {
                let response = session_timeline(data_dir, id.into(), after.map(|n| n.to_string())).await.unwrap();
                serde_json::from_str::<Value>(&response).unwrap()
            }
        };
        let baseline = read("source", None).await;
        assert_eq!(baseline["rows"][0]["chat"], user.to_string());

        let answer = w.insert(turn, ElementKind::Message, [(attr::ROLE, "assistant")], "answer").unwrap();
        w.append(answer, " continued").unwrap();
        w.set(call, attr::STATUS, "error").unwrap();
        let changed = read("source", Some(fork_at)).await;
        assert_eq!(changed["reset"], false);
        assert_eq!(changed["rows"][0]["id"], call.to_string());
        assert_eq!(changed["rows"][0]["status"], "error");
        assert_eq!(changed["rows"][1]["id"], answer.to_string());
        assert_eq!(changed["rows"].as_array().unwrap().len(), 2);
        let before_stream = journal.writer.seq();
        let current = read("source", Some(before_stream)).await;
        assert_eq!(current["reset"], false);
        assert_eq!(current["rows"], serde_json::json!([]));

        journal.writer.commit_batch_if_revision(before_stream, (0..513).map(|_| Draft::append(answer, "x"))).unwrap();
        assert_eq!(read("source", Some(before_stream)).await["reset"], true);
        assert_eq!(read("source", Some(u64::MAX)).await["reset"], true);
        let active = read("source", None).await;
        app.library().close("source").unwrap();
        let reopened = read("source", None).await;
        assert_eq!(reopened["rows"], active["rows"]);
        assert_eq!(reopened["revision"], active["revision"]);

        app.library().fork("source", fork_at, "fork").unwrap();
        assert_eq!(read("fork", None).await["rows"], baseline["rows"]);
        let source = app.library().open("source").unwrap();
        let before_rewind = source.writer.seq();
        source.writer.commit_batch_if_revision(before_rewind, [
            Draft::remove(turn),
            Draft::insert(root, ElementKind::Turn, [(attr::STATUS, "running")], ""),
        ]).unwrap();
        let replacement = read("source", Some(before_rewind)).await;
        assert_eq!(replacement["reset"], true);
        assert_eq!(replacement["rows"].as_array().unwrap().len(), 1);
        assert_ne!(replacement["rows"][0]["id"], turn.to_string());
        assert_eq!(read("fork", None).await["rows"], baseline["rows"]);
        app.library().close("source").unwrap();
        app.library().close("fork").unwrap();
        crate::runtime::shutdown(data_dir).await.unwrap();
    }

    #[test]
    fn parse_node_id_accepts_positive_u64_and_rejects_malformed() {
        assert_eq!(parse_node_id("1").unwrap(), 1);
        assert_eq!(parse_node_id("18446744073709551615").unwrap(), u64::MAX);
        for bad in ["", "0", "01", "-1", "abc", "18446744073709551616", "1\n"] {
            assert!(parse_node_id(bad).is_err(), "{bad}");
        }
    }

    #[test]
    fn sanitize_readonly_transcript_clears_working_decisions_and_composer_activity() {
        let mut dom = Dom::new();
        let root = dom
            .commit(
                Draft::insert(
                    NodeId::DOCUMENT,
                    ElementKind::Session,
                    [
                        (attr::ID, omgui_core::Value::from("child")),
                        (attr::HARNESS, "omp".into()),
                        (attr::NODE, "n".into()),
                        (attr::CREATED, 1_i64.into()),
                    ],
                    "",
                ),
                0,
            )
            .unwrap()
            .node;
        let turn = dom
            .commit(
                Draft::insert(root, ElementKind::Turn, [(attr::STATUS, "running")], ""),
                0,
            )
            .unwrap()
            .node;
        dom.commit(
            Draft::insert(turn, ElementKind::Message, [(attr::ROLE, "assistant")], "Hello"),
            0,
        )
        .unwrap();

        let projected = sanitize_readonly_transcript(&dom);
        assert_eq!(projected["working"], Value::Bool(false));
        assert_eq!(projected["decisions"], Value::Array(Vec::new()));
        assert!(projected.get("composerActivity").is_none());
        assert_eq!(projected["messages"].as_array().unwrap().len(), 1);
    }

    #[test]
    fn recovery_hint_matches_expected_harnesses() {
        let codex = find("codex").unwrap();
        let missing = Availability::unavailable(AvailabilityStatus::NotInstalled, "`codex` not found");
        assert!(recovery_hint(codex, &missing, true).unwrap().contains("Install the Codex CLI"));
        let failed = Availability::unavailable(AvailabilityStatus::Failed, "bad");
        assert!(recovery_hint(codex, &failed, true).unwrap().contains("Update or reinstall"));
        let ready = Availability::ready(None, Some("1.0.0".into()));
        assert!(recovery_hint(codex, &ready, true).is_none());
    }
}
