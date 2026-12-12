use std::collections::HashSet;
use std::io::ErrorKind;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use napi::{Error, Result, Status};
use napi_derive::napi;
use omgui_projects::model::{DigestState, PinnedFile, ProjectOverview, ProjectSettings, SessionRow};
use omgui_projects::{FileSettingsStore, LiveSessions, ProjectService, ProjectSummary};
use omgui_trust::{GrantStore, Resource};
use serde::{Deserialize, Serialize};

use crate::notes::{require_project, valid_project};
use crate::preferences::{digest, edit_sidebar_project};
use crate::runtime::Lease;
use crate::{operation_error, validate_session_id};

fn validate_source(project: &str) -> Result<()> {
    if !valid_project(project) || project.trim().is_empty() {
        return Err(Error::new(Status::InvalidArg, "Invalid project name"));
    }
    Ok(())
}

fn check_grants(data_dir: &Path, from: &str, to: Option<&str>) -> Result<()> {
    let path = data_dir.join("grants.db");
    match path.symlink_metadata() {
        Err(error) if error.kind() == ErrorKind::NotFound => return Ok(()),
        Err(error) => return Err(operation_error("Inspect peer grant store", error)),
        Ok(metadata) if !metadata.is_file() => return Err(Error::from_reason("Invalid peer grant store")),
        Ok(_) => {}
    }
    let grants = GrantStore::open_read_only(&path).and_then(|store| store.issued())
        .map_err(|error| operation_error("Read peer grants", error))?;
    let now = omgui_util::time::now_ms();
    // A grant can still be renewed after an individual token expires.
    if grants.into_iter().any(|grant| grant.revoked_ms.is_none() && grant.until_ms.is_none_or(|until| now < until)
        && grant.scopes.is_some_and(|scopes| scopes.iter().any(|scope| matches!(&scope.resource,
            Resource::Project { id } if id == from || Some(id.as_str()) == to))))
    {
        return Err(Error::from_reason(if to.is_some() {
            "Revoke peer grants for both project names before renaming"
        } else {
            "Revoke peer grants for this project before deleting it"
        }));
    }
    Ok(())
}

async fn edit_project(data_dir: String, project: String, destination: Option<String>) -> Result<()> {
    Lease::acquire(data_dir).await?.projects(move |lease| {
        let to = destination.as_deref();
        if to != Some(project.as_str()) {
            check_grants(lease.data_dir(), &project, to)?;
        }
        let library = match lease.app() {
            Some(app) => Arc::clone(app.library()),
            None => Arc::clone(lease.open_history()?.library()),
        };
        let service = ProjectService::local(LiveSessions::new(library), FileSettingsStore::in_data_dir(lease.data_dir()));
        edit_sidebar_project(lease.data_dir(), &project, to, || match to {
            Some(to) => service.rename(&project, to).map_err(|error| operation_error("Rename project", error)),
            None => service.delete(&project).map(drop).map_err(|error| operation_error("Delete project", error)),
        })
    }).await
}

#[napi]
async fn rename_project(data_dir: String, from: String, to: String) -> Result<()> {
    validate_source(&from)?;
    let to = to.trim();
    validate_source(to)?;
    if to.chars().any(char::is_control) {
        return Err(Error::new(Status::InvalidArg, "Invalid project name"));
    }
    edit_project(data_dir, from, Some(to.to_owned())).await
}

#[napi]
async fn delete_project(data_dir: String, project: String) -> Result<()> {
    validate_source(&project)?;
    edit_project(data_dir, project, None).await
}

const MAX_SHOWN_DECISIONS: usize = 3;

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
struct ProjectSummaryDto {
    name: String,
    cwd: Option<String>,
    sessions: usize,
    last_active: i64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
struct ProjectSessionDto {
    id: String,
    title: Option<String>,
    harness: Option<String>,
    created: i64,
    last_active: i64,
    turns: usize,
    excluded: bool,
    digest_state: &'static str,
    digest_model: Option<String>,
    digest_summary: Option<String>,
    digest_decisions: Vec<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "camelCase")]
struct ProjectOverviewDto {
    name: String,
    cwd: Option<String>,
    revision: String,
    instructions: String,
    pinned: Vec<PinnedFile>,
    digest_model: Option<String>,
    sessions: Vec<ProjectSessionDto>,
}

#[derive(Clone, Debug, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "camelCase")]
struct ProjectSettingsEditDto {
    revision: String,
    instructions: String,
    pinned: Vec<PinnedFile>,
    digest_model: Option<String>,
}

fn map_project_summary(summary: ProjectSummary) -> ProjectSummaryDto {
    ProjectSummaryDto {
        name: summary.name,
        cwd: summary.cwd,
        sessions: summary.sessions,
        last_active: summary.last_active,
    }
}

fn map_digest_state(state: DigestState) -> &'static str {
    match state {
        DigestState::Missing => "missing",
        DigestState::Fresh => "fresh",
        DigestState::Stale => "stale",
    }
}

fn map_project_session(row: SessionRow) -> ProjectSessionDto {
    let (digest_summary, digest_decisions) = match row.digest {
        Some(digest) => (
            Some(digest.summary),
            digest.decisions.into_iter().take(MAX_SHOWN_DECISIONS).collect(),
        ),
        None => (None, Vec::new()),
    };
    ProjectSessionDto {
        id: row.id,
        title: row.title,
        harness: row.harness,
        created: row.created,
        last_active: row.last_active,
        turns: row.turns,
        excluded: row.excluded,
        digest_state: map_digest_state(row.digest_state),
        digest_model: row.digest_model,
        digest_summary,
        digest_decisions,
    }
}

// Only bind the fields this editor replaces. Folder, Notes and Jam have independent writers.
fn settings_revision(settings: &ProjectSettings) -> String {
    let fields = (&settings.instructions, &settings.pinned, &settings.digest_model);
    digest(&serde_json::to_string(&fields).expect("project settings contain only strings and lists"))
}

fn map_project_overview(overview: ProjectOverview) -> ProjectOverviewDto {
    ProjectOverviewDto {
        name: overview.name,
        cwd: overview.cwd,
        revision: settings_revision(&overview.settings),
        instructions: overview.settings.instructions,
        pinned: overview.settings.pinned,
        digest_model: overview.settings.digest_model,
        sessions: overview.sessions.into_iter().map(map_project_session).collect(),
    }
}

fn apply_project_settings_edit(current: ProjectSettings, edit: ProjectSettingsEditDto) -> ProjectSettings {
    let mut seen = HashSet::new();
    let mut pinned = Vec::new();
    for item in edit.pinned {
        let path = item.path.trim();
        if path.is_empty() || !seen.insert(path.to_owned()) {
            continue;
        }
        let note = item.note.as_deref().map(str::trim).filter(|n| !n.is_empty()).map(str::to_owned);
        pinned.push(PinnedFile { path: path.to_owned(), note });
    }
    let digest_model = edit.digest_model.as_deref().map(str::trim).filter(|m| !m.is_empty()).map(str::to_owned);
    ProjectSettings {
        instructions: edit.instructions.trim_end().to_owned(),
        pinned,
        digest_model,
        folder: current.folder,
        notes_in_context: current.notes_in_context,
        jam: current.jam,
    }
}

pub(crate) fn is_local_absolute(folder: &Path) -> bool {
    // Reject network/device paths before a filesystem lookup.
    #[cfg(windows)]
    if !matches!(folder.components().next(), Some(std::path::Component::Prefix(prefix))
        if matches!(prefix.kind(), std::path::Prefix::Disk(_) | std::path::Prefix::VerbatimDisk(_)))
    {
        return false;
    }
    folder.is_absolute()
}

pub(crate) fn registered_folder_available(folder: &Path) -> bool {
    is_local_absolute(folder)
        && omgui_util::fs::canonicalize(folder).is_ok_and(|real| real == folder && real.is_dir())
}

pub(crate) fn configured_folder(lease: &Lease, store: &FileSettingsStore, project: &str) -> Result<Option<PathBuf>> {
    require_project(lease, store, project)?;
    Ok(store.load(project).map_err(|error| operation_error("Read project folder", error))?.folder)
}

fn validate_project_folder(raw: &str) -> Result<PathBuf> {
    if raw.trim().is_empty() || raw.contains('\0') {
        return Err(Error::new(Status::InvalidArg, "Choose a project folder"));
    }
    let folder = PathBuf::from(raw);
    if !is_local_absolute(&folder) {
        return Err(Error::new(Status::InvalidArg, "Choose an absolute local project folder"));
    }
    let folder = omgui_util::fs::canonicalize(&folder)
        .map_err(|error| operation_error("Open project folder", error))?;
    if !is_local_absolute(&folder) || !folder.is_dir() {
        return Err(Error::from_reason(format!("{} isn't a local folder", folder.display())));
    }
    Ok(folder)
}

#[napi]
async fn list_projects(data_dir: String) -> Result<String> {
    Lease::acquire(data_dir).await?.projects(|lease| {
        lease.with_history(|app| {
            let store = FileSettingsStore::in_data_dir(lease.data_dir());
            let Some(app) = app else {
                let mut rows = Vec::new();
                for name in store.note_projects().map_err(|error| operation_error("List projects", error))? {
                    if !valid_project(&name) {
                        continue;
                    }
                    let cwd = store.load(&name).map_err(|error| operation_error("Load project settings", error))?
                        .folder.map(|dir| dir.to_string_lossy().into_owned());
                    rows.push(ProjectSummaryDto { name, cwd, sessions: 0, last_active: 0 });
                }
                rows.sort_by(|a, b| a.name.cmp(&b.name));
                return serde_json::to_string(&rows).map_err(|error| operation_error("Serialize projects", error));
            };
            let service = ProjectService::local(LiveSessions::new(Arc::clone(app.library())), store);
            let rows: Vec<ProjectSummaryDto> = service.projects()
                .map_err(|error| operation_error("List projects", error))?
                .into_iter()
                .filter(|summary| valid_project(&summary.name))
                .map(map_project_summary)
                .collect();
            serde_json::to_string(&rows).map_err(|error| operation_error("Serialize projects", error))
        })
    }).await
}

#[napi]
async fn project_overview(data_dir: String, project: String) -> Result<String> {
    validate_source(&project)?;
    Lease::acquire(data_dir).await?.projects(move |lease| {
        lease.with_history(|app| {
            let store = FileSettingsStore::in_data_dir(lease.data_dir());
            let has_stored = store.has_project(&project).map_err(|error| operation_error("Find project", error))?;
            let overview = match app {
                Some(app) => {
                    if !has_stored {
                        let has_session = app.list().map_err(|error| operation_error("List session projects", error))?
                            .into_iter().any(|row| row.project.as_deref() == Some(project.as_str()));
                        if !has_session {
                            return Err(Error::from_reason("Project not found"));
                        }
                    }
                    let service = ProjectService::local(LiveSessions::new(Arc::clone(app.library())), store);
                    service.overview(&project).map_err(|error| operation_error("Load project overview", error))?
                }
                None => {
                    if !has_stored {
                        return Err(Error::from_reason("Project not found"));
                    }
                    let settings = store.load(&project).map_err(|error| operation_error("Load project settings", error))?;
                    let cwd = settings.folder.as_ref().map(|dir| dir.to_string_lossy().into_owned());
                    ProjectOverview { name: project, cwd, settings, sessions: Vec::new() }
                }
            };
            serde_json::to_string(&map_project_overview(overview))
                .map_err(|error| operation_error("Serialize project overview", error))
        })
    }).await
}

#[napi]
async fn create_project(data_dir: String, name: String, folder: String, instructions: String) -> Result<String> {
    if name.chars().any(char::is_control) || instructions.contains('\0') {
        return Err(Error::new(Status::InvalidArg, "Invalid project details"));
    }
    let trimmed = name.trim();
    validate_source(trimmed)?;
    let folder = validate_project_folder(&folder)?;
    let name = trimmed.to_owned();
    Lease::acquire(data_dir).await?.projects(move |lease| {
        let library = match lease.app() {
            Some(app) => Arc::clone(app.library()),
            None => Arc::clone(lease.open_history()?.library()),
        };
        let service = ProjectService::local(LiveSessions::new(library), FileSettingsStore::in_data_dir(lease.data_dir()));
        let settings = ProjectSettings {
            instructions: instructions.trim_end().to_owned(),
            folder: Some(folder),
            ..ProjectSettings::default()
        };
        service.create(&name, &settings).map_err(|error| operation_error("Create project", error))?;
        Ok(name)
    }).await
}

#[napi]
async fn set_project_folder(data_dir: String, project: String, folder: String) -> Result<String> {
    change_project_folder(data_dir, project, folder, FolderChange::Choose).await
}

#[napi]
async fn repair_project_folder(data_dir: String, project: String, expected_folder: Option<String>, folder: String) -> Result<String> {
    change_project_folder(data_dir, project, folder, FolderChange::Repair(expected_folder)).await
}

enum FolderChange {
    Choose,
    Repair(Option<String>),
}

async fn change_project_folder(data_dir: String, project: String, folder: String, change: FolderChange) -> Result<String> {
    validate_source(&project)?;
    Lease::acquire(data_dir).await?.projects(move |lease| {
        let store = FileSettingsStore::in_data_dir(lease.data_dir());
        match change {
            FolderChange::Choose => require_project(lease, &store, &project)?,
            FolderChange::Repair(expected) => {
                let current = configured_folder(lease, &store, &project)?;
                if current.as_deref() != expected.as_deref().map(Path::new)
                    || current.as_deref().is_some_and(registered_folder_available)
                {
                    return Err(Error::from_reason("The project folder changed or is available again. Review it and try again."));
                }
            }
        }
        let folder = validate_project_folder(&folder)?;
        let library = match lease.app() {
            Some(app) => Arc::clone(app.library()),
            None => Arc::clone(lease.open_history()?.library()),
        };
        let service = ProjectService::local(LiveSessions::new(library), store);
        let saved = service.set_folder(&project, folder).map_err(|error| operation_error("Set project folder", error))?;
        Ok(saved.to_string_lossy().into_owned())
    }).await
}

#[napi]
async fn save_project_settings(data_dir: String, project: String, input_json: String) -> Result<String> {
    validate_source(&project)?;
    let edit: ProjectSettingsEditDto = serde_json::from_str(&input_json)
        .map_err(|error| Error::new(Status::InvalidArg, format!("Invalid project settings: {error}")))?;
    if edit.instructions.contains('\0')
        || edit.digest_model.as_deref().is_some_and(|m| m.contains('\0') || m.chars().any(char::is_control))
        || edit.pinned.iter().any(|p| p.path.contains('\0') || p.note.as_deref().is_some_and(|n| n.contains('\0')))
    {
        return Err(Error::new(Status::InvalidArg, "Invalid project settings"));
    }
    Lease::acquire(data_dir).await?.projects(move |lease| {
        let store = FileSettingsStore::in_data_dir(lease.data_dir());
        require_project(lease, &store, &project)?;
        let current = store.load(&project).map_err(|error| operation_error("Load project settings", error))?;
        if settings_revision(&current) != edit.revision {
            return Err(Error::from_reason("Project settings changed. Refresh and review them before saving."));
        }
        let updated = apply_project_settings_edit(current, edit);
        let library = match lease.app() {
            Some(app) => Arc::clone(app.library()),
            None => Arc::clone(lease.open_history()?.library()),
        };
        let service = ProjectService::local(LiveSessions::new(library), store);
        service.save_settings(&project, updated).map_err(|error| operation_error("Save project settings", error))?;
        let overview = service.overview(&project).map_err(|error| operation_error("Load project overview", error))?;
        serde_json::to_string(&map_project_overview(overview))
            .map_err(|error| operation_error("Serialize project overview", error))
    }).await
}

#[napi]
async fn set_project_session_included(data_dir: String, session_id: String, included: bool) -> Result<bool> {
    validate_session_id(&session_id)?;
    Lease::acquire(data_dir).await?.projects(move |lease| {
        let store = FileSettingsStore::in_data_dir(lease.data_dir());
        let library = match lease.app() {
            Some(app) => Arc::clone(app.library()),
            None => Arc::clone(lease.open_history()?.library()),
        };
        let service = ProjectService::local(LiveSessions::new(library), store);
        service.set_excluded(&session_id, !included).map_err(|error| operation_error("Update session context", error))
    }).await
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::preferences::{list_project_pins, set_project_pinned};
    use crate::runtime::test_host::{install_local, response, with_workspace};
    use crate::sidebar_sessions::seed_project_history;
    use omgui_projects::model::DigestContent;
    use omgui_settings::app::JamOverrides;
    use omgui_trust::{Action, GrantSpec, NodeIdentity, Scope};
    use serde_json::json;

    #[tokio::test]
    async fn organizing_a_history_project_preserves_settings_and_detaches_chats_on_delete() {
        with_workspace(async |dir| {
            seed_project_history(dir, "Orchard").await;
            let project = "Orchard";
            let summary = response(list_projects(dir.into()).await);
            assert_eq!(summary[0]["name"], project);
            assert_eq!(summary[0]["sessions"], 1);
            assert!(set_project_session_included(dir.into(), "s".into(), false).await.unwrap());
            assert!(!set_project_session_included(dir.into(), "s".into(), false).await.unwrap());
            let history = response(project_overview(dir.into(), project.into()).await);
            assert_eq!(history["sessions"][0]["id"], "s");
            assert_eq!(history["sessions"][0]["excluded"], true);
            assert!(set_project_session_included(dir.into(), "s".into(), true).await.unwrap());

            let folder = tempfile::tempdir_in(dir).unwrap();
            let saved = set_project_folder(dir.into(), project.into(), folder.path().to_str().unwrap().into()).await.unwrap();
            let edit = json!({
                "revision": history["revision"],
                "instructions": "Run the parser tests.\n",
                "pinned": [{"path": " src/lib.rs ", "note": " Entry point "}, {"path": "src/lib.rs"}],
                "digestModel": " @smol "
            });
            let updated = response(save_project_settings(dir.into(), project.into(), edit.to_string()).await);
            assert_eq!(updated["cwd"], saved);
            assert_eq!(updated["pinned"], json!([{"path": "src/lib.rs", "note": "Entry point"}]));
            set_project_pinned(dir.into(), project.into(), true).await.unwrap();
            rename_project(dir.into(), project.into(), "  Garden ".into()).await.unwrap();
            assert_eq!(list_project_pins(dir.into()).await.unwrap(), ["Garden"]);
            assert_eq!(project_overview(dir.into(), project.into()).await.unwrap_err().reason, "Project not found");
            let renamed = response(project_overview(dir.into(), "Garden".into()).await);
            assert_eq!(renamed["instructions"], "Run the parser tests.");
            assert_eq!(renamed["digestModel"], "@smol");
            assert_eq!(renamed["sessions"][0]["excluded"], false);
            assert_eq!(response(crate::list_sessions(dir.into()).await)[0]["project"], "Garden");

            delete_project(dir.into(), "Garden".into()).await.unwrap();
            assert_eq!(response(list_projects(dir.into()).await), json!([]));
            assert!(list_project_pins(dir.into()).await.unwrap().is_empty());
            let sessions = response(crate::list_sessions(dir.into()).await);
            assert_eq!(sessions[0]["id"], "s");
            assert!(sessions[0]["project"].is_null());
            assert!(folder.path().is_dir());
        }).await;
    }

    #[tokio::test]
    async fn folder_repair_only_replaces_the_missing_folder_the_user_reviewed() {
        with_workspace(async |dir| {
            install_local(dir, &NodeIdentity::generate().unwrap()).await;
            let original = tempfile::tempdir_in(dir).unwrap();
            let replacement = tempfile::tempdir_in(dir).unwrap();
            let path = original.path().to_str().unwrap();
            let name = create_project(dir.into(), "  Orchard ".into(), path.into(), "Keep tests green.  ".into()).await.unwrap();
            let duplicate = create_project(dir.into(), "Orchard".into(), path.into(), String::new()).await.unwrap_err();
            assert!(duplicate.reason.contains("already exists"));
            let initial = response(project_overview(dir.into(), name.clone()).await);
            assert_eq!(initial["name"], "Orchard");
            let saved = initial["cwd"].as_str().unwrap();
            let repair = |expected| repair_project_folder(dir.into(), name.clone(), expected, replacement.path().to_str().unwrap().into());
            assert!(repair(Some(saved.into())).await.unwrap_err().reason.contains("available again"));
            original.close().unwrap();
            assert!(repair(None).await.unwrap_err().reason.contains("folder changed"));
            let fixed = repair(Some(saved.into())).await.unwrap();
            assert_eq!(Path::new(&fixed), omgui_util::fs::canonicalize(replacement.path()).unwrap());
            let current = response(project_overview(dir.into(), name).await);
            assert_eq!(current["cwd"], fixed);
            assert_eq!(current["instructions"], "Keep tests green.");
        }).await;
    }

    #[tokio::test]
    async fn renewable_peer_grants_protect_project_names_until_revoked() {
        with_workspace(async |dir| {
            let owner = NodeIdentity::generate().unwrap();
            install_local(dir, &owner).await;
            let folder = tempfile::tempdir_in(dir).unwrap();
            let project = create_project(dir.into(), "Shared".into(), folder.path().to_str().unwrap().into(), String::new()).await.unwrap();
            let grants = GrantStore::open(&Path::new(dir).join("grants.db")).unwrap();
            let peer = NodeIdentity::generate().unwrap();
            let spec = GrantSpec {
                scopes: vec![Scope::new(Resource::Project { id: project.clone() }, [Action::View]).unwrap()],
                ttl_ms: 60_000, until_ms: None, reshare: false,
            };
            // The individual token has expired, but its holder can renew it.
            let now = omgui_util::time::now_ms();
            let grant = grants.issue(&owner, peer.public_key(), spec, now - 120_000).unwrap();
            let rename = || rename_project(dir.into(), project.clone(), "Private".into());
            assert!(rename().await.unwrap_err().reason.contains("Revoke peer grants"));
            assert!(delete_project(dir.into(), project.clone()).await.unwrap_err().reason.contains("Revoke peer grants"));
            grants.revoke(&owner.public_key(), &grant.id, now).unwrap();
            rename().await.unwrap();
            assert_eq!(response(list_projects(dir.into()).await)[0]["name"], "Private");
        }).await;
    }

    #[test]
    fn maps_project_summary_fields_and_digest_states() {
        let dto = map_project_summary(ProjectSummary {
            name: "Orchard".into(),
            cwd: Some("/work/orchard".into()),
            sessions: 4,
            last_active: 1_700_000_000_000,
        });
        assert_eq!(dto, ProjectSummaryDto {
            name: "Orchard".into(),
            cwd: Some("/work/orchard".into()),
            sessions: 4,
            last_active: 1_700_000_000_000,
        });
        assert_eq!(map_digest_state(DigestState::Missing), "missing");
        assert_eq!(map_digest_state(DigestState::Fresh), "fresh");
        assert_eq!(map_digest_state(DigestState::Stale), "stale");
    }

    #[test]
    fn maps_overview_and_limits_shown_decisions() {
        let overview = ProjectOverview {
            name: "Orchard".into(),
            cwd: Some("/work/orchard".into()),
            settings: ProjectSettings {
                instructions: "Keep commits clean.".into(),
                pinned: vec![PinnedFile { path: "README.md".into(), note: Some("Entry".into()) }],
                digest_model: Some("@smol".into()),
                folder: Some(PathBuf::from("/work/orchard")),
                notes_in_context: true,
                jam: JamOverrides::default(),
            },
            sessions: vec![SessionRow {
                id: "s1".into(),
                title: Some("First session".into()),
                harness: Some("omp".into()),
                created: 10,
                last_active: 20,
                turns: 3,
                excluded: false,
                digest_state: DigestState::Fresh,
                digest: Some(DigestContent {
                    summary: "Built parser.".into(),
                    decisions: vec!["d1".into(), "d2".into(), "d3".into(), "d4".into()],
                    files: Vec::new(),
                    open_items: Vec::new(),
                    pointers: Vec::new(),
                }),
                digest_model: Some("smol".into()),
            }],
        };

        let dto = map_project_overview(overview);
        assert_eq!(dto.name, "Orchard");
        assert_eq!(dto.instructions, "Keep commits clean.");
        assert_eq!(dto.digest_model.as_deref(), Some("@smol"));
        assert_eq!(dto.sessions.len(), 1);
        assert_eq!(dto.sessions[0].digest_state, "fresh");
        assert_eq!(dto.sessions[0].digest_summary.as_deref(), Some("Built parser."));
        assert_eq!(dto.sessions[0].digest_decisions, vec!["d1", "d2", "d3"]);
    }

    #[test]
    fn applying_settings_edit_normalizes_fields_and_preserves_folder_notes_and_jam() {
        let mut jam = JamOverrides::default();
        jam.model = Some("claude-sonnet".into());
        let current = ProjectSettings {
            instructions: "Old".into(),
            pinned: vec![],
            digest_model: None,
            folder: Some(PathBuf::from("/work/orchard")),
            notes_in_context: true,
            jam: jam.clone(),
        };
        let edit = ProjectSettingsEditDto {
            revision: settings_revision(&current),
            instructions: "New rules\n  ".into(),
            pinned: vec![
                PinnedFile { path: " ".into(), note: Some("ignored".into()) },
                PinnedFile { path: " src/lib.rs ".into(), note: Some("  core  ".into()) },
                PinnedFile { path: "src/lib.rs".into(), note: Some("duplicate".into()) },
                PinnedFile { path: "Cargo.toml".into(), note: Some("   ".into()) },
            ],
            digest_model: Some("  @smol  ".into()),
        };

        let updated = apply_project_settings_edit(current, edit);
        assert_eq!(updated.instructions, "New rules");
        assert_eq!(updated.pinned, vec![
            PinnedFile { path: "src/lib.rs".into(), note: Some("core".into()) },
            PinnedFile { path: "Cargo.toml".into(), note: None },
        ]);
        assert_eq!(updated.digest_model.as_deref(), Some("@smol"));
        assert_eq!(updated.folder, Some(PathBuf::from("/work/orchard")));
        assert!(updated.notes_in_context);
        assert_eq!(updated.jam, jam);
    }

    #[test]
    fn validate_project_folder_preserves_original_dialog_path_without_trimming() {
        let dir = tempfile::tempdir().unwrap();
        let spaced = dir.path().join(" spaced ");
        std::fs::create_dir(&spaced).unwrap();
        let raw = spaced.to_str().unwrap();
        assert_eq!(validate_project_folder(raw).unwrap(), omgui_util::fs::canonicalize(&spaced).unwrap());
        assert!(validate_project_folder(&format!(" {raw} ")).is_err());
        assert!(validate_project_folder("   ").is_err());
        assert!(validate_project_folder("relative").is_err());
    }
}
