use super::*;

const SCOUT: &str = "---\nname: code-scout\ndescription: Read-only research specialist.\nmodel: anthropic/claude-haiku-5-5\nthinkingLevel: low\ntools:\n  - read\n  - grep\n---\n\nYou are Code Scout.\n";
const PLAN: &str = "---\nname: plan\n# why: planning only\ndescription: \"Software architect: plans\"\nmodel:\n  - \"@slow\"\n  - anthropic/claude-opus-5-5\nspawns:\n  - explore\ntools: [read, grep]\noutput:\n  properties:\n    plan:\n      type: string\n---\nNo trailing newline";

fn strs(items: &[&str]) -> Vec<String> {
    items.iter().map(|s| (*s).to_owned()).collect()
}

#[test]
fn files_round_trip_and_edits_keep_the_rest() {
    for text in [SCOUT.to_owned(), PLAN.to_owned(), SCOUT.replace('\n', "\r\n"), PLAN.replace('\n', "\r\n")] {
        let mut def = parse(&text).unwrap();
        assert_eq!(def.to_text(), text);
        def.set_thinking_level(Some("high")).unwrap();
        def.set_spawns(None).unwrap();
        let edited = def.to_text();
        let back = parse(&edited).unwrap();
        assert_eq!((back.thinking_level(), back.spawns(), back.body(), back.model(), back.tools()), (Some("high"), None, def.body(), def.model(), def.tools()));
        assert!(!text.contains('\r') || edited.matches('\n').count() == edited.matches("\r\n").count(), "{edited:?}");
    }
    let mut plan = parse(PLAN).unwrap();
    assert_eq!((plan.model(), plan.tools()), (Some(ModelSpec::Chain(strs(&["@slow", "anthropic/claude-opus-5-5"]))), Some(strs(&["read", "grep"]))));
    plan.set_tools(Some(strs(&["read", "bash"]))).unwrap();
    assert!(plan.to_text().contains("# why: planning only") && plan.to_text().contains("output:\n  properties:\n    plan:\n      type: string\n"));
    let new = parse(&AgentDefinition::new("helper", "Does things: well").unwrap().to_text()).unwrap();
    assert_eq!((new.name(), new.description(), new.tools()), ("helper", "Does things: well", None));
    assert!(parse("name: x\n").is_err() && parse("---\nname: x\n").is_err());
}

#[test]
fn validate_names_each_bad_field() {
    let scout = parse(SCOUT).unwrap();
    for (tools, fields) in [(vec![], vec![]), (strs(&["read", "grep"]), vec![]), (strs(&["read"]), vec!["tools"])] {
        assert_eq!(validate(&scout, &tools, &[]).iter().map(|e| e.field).collect::<Vec<_>>(), fields);
    }
    let mut bad = AgentDefinition::new("bad name", "").unwrap();
    bad.set_thinking_level(Some("extreme")).unwrap();
    bad.set_spawns(Some(strs(&["bad name", "ghost"]))).unwrap();
    bad.set_model(Some(ModelSpec::Chain(strs(&["a", ""])))).unwrap();
    let fields: Vec<_> = validate(&bad, &[], &strs(&["other"])).iter().map(|e| e.field).collect();
    assert_eq!(fields, ["name", "description", "spawns", "spawns", "thinkingLevel", "model"]);
    for name in ["", ".hidden", "a/b", "../x", "x".repeat(65).as_str()] {
        assert!(validate(&AgentDefinition::new(name, "d").unwrap(), &[], &[]).iter().any(|e| e.field == "name"), "{name}");
    }
}

#[test]
fn files_on_disk() {
    let tmp = tempfile::tempdir().unwrap();
    let (user, project) = (tmp.path().join("agent/agents"), tmp.path().join("proj"));
    std::fs::create_dir_all(&user).unwrap();
    std::fs::create_dir_all(project.join(".omp/agents")).unwrap();
    for (path, text) in [(user.join("plan.md.disabled"), PLAN), (user.join("broken.md"), "none"), (user.join("notes.txt"), "x"), (project.join(".omp/agents/alpha.md"), "---\nname: alpha\ndescription: d\n---\n")] {
        std::fs::write(path, text).unwrap();
    }
    let path = write(&user, &parse(SCOUT).unwrap(), Overwrite::No).unwrap();
    assert_eq!((path.clone(), std::fs::read_to_string(&path).unwrap()), (user.join("code-scout.md"), SCOUT.to_owned()));
    let (files, broken) = list(&tmp.path().join("agent"), Some(&project));
    let seen: Vec<_> = files.iter().map(|f| (f.definition.name(), f.source, f.enabled)).collect();
    assert_eq!(seen, [("alpha", AgentSource::Project, true), ("code-scout", AgentSource::User, true), ("plan", AgentSource::User, false)]);
    assert!(broken.len() == 1 && broken[0].0.ends_with("broken.md"));
    assert_eq!(list(&tmp.path().join("missing"), None).0.len(), 0);

    assert_eq!(write(&user, &parse(SCOUT).unwrap(), Overwrite::No).unwrap_err().code, Errc::AlreadyExists);
    write(&user, &parse(SCOUT).unwrap(), Overwrite::Yes).unwrap();
    let off = set_enabled(&path, false).unwrap();
    assert!(!path.exists() && off.ends_with("code-scout.md.disabled") && set_enabled(&off, false).unwrap() == off);
    assert_eq!(write(&user, &parse(SCOUT).unwrap(), Overwrite::No).unwrap_err().code, Errc::AlreadyExists);
    assert_eq!(set_enabled(&off, true).unwrap(), path);
    delete(&path).unwrap();
    assert!(!path.exists());
    for name in ["../x", "a/b", ".hidden", ""] {
        assert_eq!(write(&user, &AgentDefinition::new(name, "d").unwrap(), Overwrite::Yes).unwrap_err().code, Errc::InvalidArgument, "{name}");
    }
    assert!(!tmp.path().join("agent/x.md").exists());
}

#[test]
fn routing_matches_editor_order_and_parse_failures() {
    let tmp = tempfile::tempdir().unwrap();
    let dir = tmp.path().join("agents");
    std::fs::create_dir(&dir).unwrap();
    for (file, text) in [
        ("a.md.disabled", "---\r\nname: scout\r\n---\r\nhidden"),
        ("b.md", "---\nname: Scout\n---\nvisible"),
        ("c.md", "---\nname: alpha\n---\nfirst"),
        ("d.md", "---\nname: scout\n---\nvisible"),
        ("bad.md", "---\nname: [invalid\n---\n"),
    ] {
        std::fs::write(dir.join(file), text).unwrap();
    }
    let (files, errors) = list(tmp.path(), None);
    let (rows, broken) = discover(tmp.path(), None).load();
    let names: Vec<_> = rows.iter().map(|row| (row.name.as_str(), row.enabled)).collect();
    assert_eq!(names, [("alpha", true), ("scout", false), ("Scout", true), ("scout", true)]);
    assert!(rows.iter().map(|row| &row.path).eq(files.iter().map(|file| &file.path)));
    assert_eq!(broken.len(), 1);
    assert_eq!(broken[0].0, dir.join("bad.md"));
    assert_eq!(broken[0].1.to_string(), errors[0].1.to_string());
}

#[test]
fn draft_selection_only_matches_regular_files() {
    let tmp = tempfile::tempdir().unwrap();
    let ignored = tmp.path().join("agents/ignored.md");
    let project = tmp.path().join("project");
    let local = project.join(".omp/agents");
    std::fs::create_dir_all(&ignored).unwrap();
    std::fs::create_dir_all(&local).unwrap();
    let draft = local.join("scout.md.disabled");
    std::fs::write(&draft, SCOUT).unwrap();

    // Select the first candidate, not the first Markdown-shaped entry.
    let (selected, complete) = find_path(tmp.path(), Some(&project), |_| true).unwrap();
    assert_eq!(selected, draft);
    std::fs::remove_dir(ignored).unwrap();
    assert!(complete());
}

#[test]
fn discovery_does_not_relist_after_a_concurrent_disable() {
    let tmp = tempfile::tempdir().unwrap();
    let root = tmp.path();
    let user = root.join("agents");
    std::fs::create_dir(&user).unwrap();
    let path = write(&user, &parse(SCOUT).unwrap(), Overwrite::No).unwrap();
    let before = discover(root, None);
    let disabled = set_enabled(&path, false).unwrap();
    assert_eq!(before.metadata().unwrap().next().unwrap().0, path);
    let (files, broken) = before.load();
    assert!(files.is_empty());
    assert_eq!(broken[0].0, path);
    let (files, broken) = discover(root, None).load();
    assert!(broken.is_empty());
    assert_eq!(files[0].path, disabled);
    assert!(!files[0].enabled);
}

#[cfg(unix)]
#[test]
fn replacing_a_discovered_agent_with_a_symlink_cannot_supply_its_body() {
    let tmp = tempfile::tempdir().unwrap();
    let user = tmp.path().join("agents");
    std::fs::create_dir(&user).unwrap();
    let path = write(&user, &parse(SCOUT).unwrap(), Overwrite::No).unwrap();
    let before = discover(tmp.path(), None);
    let target = tmp.path().join("other.md");
    std::fs::write(&target, PLAN).unwrap();
    std::fs::remove_file(&path).unwrap();
    std::os::unix::fs::symlink(target, &path).unwrap();
    let (files, broken) = before.load();
    assert!(files.is_empty());
    assert_eq!(broken[0].0, path);
    assert!(list(tmp.path(), None).0.is_empty());
}
