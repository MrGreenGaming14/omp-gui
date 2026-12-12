use super::*;
use omgui_util::error::{Errc, fail};

struct Omp(bool);
#[async_trait::async_trait]
impl SettingsValidator for Omp {
    async fn check_config(&self, _: &str, _: &[(String, serde_json::Value)]) -> Result<()> {
        if self.0 { Ok(()) } else { fail(Errc::Rejected, "omp rejected config.yml") }
    }
    async fn check_models(&self, _: &str) -> Result<()> {
        Ok(())
    }
}

const CONFIG: &str = "modelRoles:\n  default: vendor/default\n  DEEP: vendor/model:high\n  OTHER: vendor/other\n";
const DEEP: &str = "## Deep Mode\nWhen the active model role is `DEEP`, act.\n";

fn setup(rules: &str, config: &str) -> (tempfile::TempDir, WorkflowFiles) {
    let dir = tempfile::tempdir().unwrap();
    let files = WorkflowFiles::new(&OmpFiles::new(dir.path()));
    std::fs::write(&files.config, config).unwrap();
    std::fs::write(&files.rules, rules).unwrap();
    (dir, files)
}

fn read(path: &std::path::Path) -> String {
    std::fs::read_to_string(path).unwrap()
}

fn find(files: &WorkflowFiles, role: &str) -> (Workflow, WorkflowSnapshot) {
    let (list, snapshot) = files.load().unwrap();
    (list.into_iter().find(|w| w.role == role).unwrap(), snapshot)
}

fn managed(role: &str, notes: &str, fields: ManagedFields) -> Workflow {
    let rules = Rules::Managed { name: "Research".into(), allowed: vec!["scout".into()], disallowed: vec![], notes: notes.into(), fields };
    Workflow { role: role.into(), models: vec![], rules }
}

fn research(role: &str) -> Workflow {
    managed(role, "Cite sources.", ManagedFields::default())
}

#[tokio::test]
async fn edits_rewrite_only_their_section() {
    let hand = |text: &str| Some(Rules::HandWritten { text: text.into() });
    let mention = "outside `DEEP`\n\n## Deep Mode\nWhen the active model role is `DEEP`, mention `DEEP`.\n\n## Other\noutside `DEEP`\n";
    let crlf = DEEP.replace('\n', "\r\n");
    let mut cases: Vec<(String, &str, Option<Rules>, String)> = vec![
        (mention.into(), "STUDY", None, mention.replacen("`DEEP`, mention `DEEP`", "`STUDY`, mention `STUDY`", 1)),
        (format!("# Rules\r\n\r\n{crlf}"), "DEEP", hand(&format!("{}Typed line.\n", DEEP.replacen('\n', "\r\n", 1))), format!("# Rules\r\n\r\n{crlf}Typed line.\r\n")),
    ];
    for eol in ["\n", "\r\n"] {
        let n = |s: &str| s.replace('\n', eol);
        let section = "## Deep Mode\n\nWhen the active model role is `DEEP`, follow this.\n\n### Nested\ntext\n\n";
        let around = |s: &str| n(&format!("# Rules\n\nBefore\n\n{s}## Other\n\nAfter\n"));
        let changed = section.replace("text", "changed");
        cases.push((around(section), "DEEP", hand(&n(&changed)), around(&changed)));
        let other = n("## Other Mode\nWhen the active model role is `OTHER`, other.\n");
        let changed = n("## Deep Mode\nWhen the active model role is `DEEP`, changed.");
        cases.push((format!("{}{eol}{other}", n(DEEP)), "DEEP", hand(&changed), format!("{changed}{eol}{other}")));
        let body = "Custom preamble\n\nWhen the active model role is `DEEP`, use custom instructions.\nText changed outside.  \n\n";
        let external = |body: &str| n(&format!("before\n  {START}DEEP -->\n{body}  {END}\nafter\n"));
        let edited = body.replace("outside", "inside");
        cases.push((external(body), "DEEP", None, external(body)));
        cases.push((external(body), "DEEP", Some(Rules::External { text: n(&edited) }), external(&edited)));
    }
    for (original, role, rules, expected) in cases {
        let (_dir, files) = setup(&original, CONFIG);
        let (mut workflow, snapshot) = find(&files, "DEEP");
        workflow.role = role.into();
        workflow.rules = rules.unwrap_or(workflow.rules);
        files.save(&workflow, Some("DEEP"), &snapshot, &Omp(true)).await.unwrap();
        assert_eq!(read(&files.rules), expected);
        assert_eq!(find(&files, role).0.models, [Selector::parse("vendor/model:high").unwrap()]);
    }
}

#[tokio::test]
async fn create_rename_delete_restores_both_files() {
    let fields = ManagedFields {
        description: "Use for research.\n\nMore detail.".into(),
        routing: vec![RoutingNote { agent: "scout".into(), note: "Gather references.".into() }],
        steps: vec!["Read sources.".into(), "Summarize findings.".into()],
        blocks: vec![RuleBlock { heading: "Guidance".into(), text: "First paragraph.\n\n#### Detail\nKeep context.\n".into() }],
    };
    let marked = format!("{ALLOWED}this is notes\n{FIELD}\n{NOTES_FIELD}\nKeep this.");
    let created = [research("RESEARCH"), managed("RESEARCH", "  \nKeep this indentation.", fields.clone()), managed("RESEARCH", &marked, fields)];
    for (original, workflow) in [("# Rules\n\nUser text.\n\n", &created[0]), ("# Rules\r\n\r\n\r\nkeep\r\n\r\n\r\n", &created[2]), ("", &created[1]), (DEEP, &created[0])] {
        let (_dir, files) = setup(original, CONFIG);
        let (_, snapshot) = files.load().unwrap();
        files.save(workflow, None, &snapshot, &Omp(true)).await.unwrap();
        let text = read(&files.rules);
        let crlf = if original.contains('\r') { text.matches('\n').count() } else { 0 };
        assert!(text.starts_with(original) && text.matches("\r\n").count() == crlf, "{text:?}");
        let (mut loaded, snapshot) = find(&files, "RESEARCH");
        assert_eq!((&loaded.models, &loaded.rules), (&vec![Selector::parse("vendor/default").unwrap()], &workflow.rules));
        files.save(&loaded, Some("RESEARCH"), &snapshot, &Omp(true)).await.unwrap();
        assert_eq!(read(&files.rules), text, "an unchanged save keeps the bytes");
        let (_, snapshot) = files.load().unwrap();
        let Rules::Managed { notes, .. } = &mut loaded.rules else { unreachable!() };
        *notes = "Changed".into();
        loaded.role = "STUDY".into();
        files.save(&loaded, Some("RESEARCH"), &snapshot, &Omp(true)).await.unwrap();
        let (_, snapshot) = files.load().unwrap();
        files.delete("STUDY", &snapshot, &Omp(true)).await.unwrap();
        assert_eq!((read(&files.rules), read(&files.config)), (original.to_owned(), CONFIG.to_owned()));
    }
    let (_dir, files) = setup("", CONFIG);
    std::fs::remove_file(&files.rules).unwrap();
    let (mut workflow, snapshot) = find(&files, "DEEP");
    assert_eq!(workflow.rules, Rules::None);
    workflow.models = vec![Selector::parse("vendor/changed").unwrap()];
    files.save(&workflow, Some("DEEP"), &snapshot, &Omp(true)).await.unwrap();
    let (_, snapshot) = files.load().unwrap();
    assert!(read(&files.config).contains("DEEP: vendor/changed") && !files.rules.exists());
    files.delete("DEEP", &snapshot, &Omp(true)).await.unwrap();
    assert!(!read(&files.config).contains("DEEP") && !files.rules.exists());
}

#[cfg(unix)]
const REPLACEMENT: &str = "modelRoles:\n  default: vendor/default\n  DEEP: vendor/changed\n  OTHER: vendor/other\n";

// Swap paths before EOF so each open sees one version, then restore the regular file.
#[cfg(unix)]
fn serve_config(files: &WorkflowFiles, reads: &'static [&str]) -> std::thread::JoinHandle<()> {
    use std::io::Write;

    let config = files.config.clone();
    let last = config.with_extension("last");
    std::fs::rename(&config, &last).unwrap();
    let mut pipes = vec![config.clone()];
    pipes.extend((1..reads.len()).map(|i| config.with_extension(i.to_string())));
    assert!(std::process::Command::new("mkfifo").args(&pipes).status().unwrap().success());
    std::thread::spawn(move || {
        for (replacement, text) in pipes.into_iter().skip(1).chain([last]).zip(reads) {
            let mut pipe = std::fs::OpenOptions::new().write(true).open(&config).unwrap();
            std::fs::rename(replacement, &config).unwrap();
            pipe.write_all(text.as_bytes()).unwrap();
        }
    })
}

#[cfg(unix)]
#[tokio::test]
async fn transient_selector_during_save_cannot_turn_an_edit_into_a_no_op() {
    for with_notes in [false, true] {
        let (_dir, files) = setup("", CONFIG);
        let (mut workflow, snapshot) = find(&files, "DEEP");
        workflow.models = vec![Selector::parse("vendor/changed").unwrap()];
        if with_notes { workflow.rules = research("DEEP").rules; }

        let writer = serve_config(&files, &[CONFIG, REPLACEMENT]);
        let result = files.save(&workflow, Some("DEEP"), &snapshot, &Omp(true)).await;
        writer.join().unwrap();
        assert_eq!(result.unwrap_err().code, Errc::Conflict);
        assert_eq!(read(&files.config), CONFIG);
        assert_eq!(read(&files.rules), "");
        files.save(&workflow, Some("DEEP"), &snapshot, &Omp(true)).await.unwrap();
        assert_eq!(find(&files, "DEEP").0, workflow);
    }
}

#[cfg(unix)]
#[tokio::test]
async fn delete_cannot_adopt_a_replacement_role_as_its_write_baseline() {
    use std::os::unix::fs::FileTypeExt;

    let (_dir, files) = setup(DEEP, CONFIG);
    let (_, snapshot) = find(&files, "DEEP");
    // The replacement appears during Delete, disappears through validation,
    // then returns at the final checked write. Only CONFIG was confirmed.
    std::fs::write(&files.config, REPLACEMENT).unwrap();
    let writer = serve_config(&files, &[CONFIG, REPLACEMENT, CONFIG, CONFIG, CONFIG]);
    let result = files.delete("DEEP", &snapshot, &Omp(true)).await;
    // An early conflict leaves some of the simulated reads unused.
    while files.config.metadata().unwrap().file_type().is_fifo() {
        read(&files.config);
    }
    writer.join().unwrap();
    assert_eq!(result.unwrap_err().code, Errc::Conflict);
    assert_eq!(read(&files.config), REPLACEMENT);
    assert_eq!(read(&files.rules), DEEP);
}

#[tokio::test]
async fn refused_edits_write_nothing() {
    type Make = fn(Option<Workflow>) -> (Workflow, Option<&'static str>);
    let new: [Make; 4] = [|_| (research("Default"), None), |_| (research("deep"), None), |_| (research("OTHER"), None), |_| (research("NEW"), None)];
    let two = "## Deep Mode\nWhen the active model role is `DEEP`, act.\n\n## Other Mode\nWhen the active model role is `OTHER`, other.\n";
    let cases: [(&str, &str, Make, bool); 10] = [
        ("", CONFIG, new[0], true),
        ("", CONFIG, new[1], true),
        ("", CONFIG, new[2], true),
        ("# Rules\n", CONFIG, new[3], false),
        ("", "modelRoles: {default: vendor/default}\n", new[3], true),
        ("", "modelRoles:\n  OTHER: vendor/model\n", new[3], true),
        ("", CONFIG, |_| (managed("NEW", END, ManagedFields::default()), None), true),
        (DEEP, CONFIG, |w| (Workflow { rules: research("DEEP").rules, ..w.unwrap() }, Some("DEEP")), true),
        (two, CONFIG, |w| (Workflow { rules: Rules::HandWritten { text: "# Deep Mode\nWhen the active model role is `DEEP`, act.\n\n".into() }, ..w.unwrap() }, Some("DEEP")), true),
        ("<!-- omp-gui:workflow DEEP -->\nbody\n<!-- /omp-gui:workflow -->\n", CONFIG, |w| (Workflow { role: "STUDY".into(), ..w.unwrap() }, Some("DEEP")), true),
    ];
    for (rules, config, make, accept) in cases {
        let (_dir, files) = setup(rules, config);
        let (list, snapshot) = files.load().unwrap();
        let (workflow, previous) = make(list.into_iter().find(|w| w.role == "DEEP"));
        assert!(files.save(&workflow, previous, &snapshot, &Omp(accept)).await.is_err(), "{rules:?} {config:?}");
        assert_eq!((read(&files.rules), read(&files.config)), (rules.to_owned(), config.to_owned()));
    }
    for change_config in [false, true] {
        let (_dir, files) = setup(DEEP, CONFIG);
        let (mut workflow, snapshot) = find(&files, "DEEP");
        let path = if change_config { &files.config } else { &files.rules };
        let changed = format!("{}# external\n", read(path));
        std::fs::write(path, &changed).unwrap();
        assert_eq!(files.delete("DEEP", &snapshot, &Omp(true)).await.unwrap_err().code, Errc::Conflict);
        workflow.role = "STUDY".into();
        assert_eq!(files.save(&workflow, Some("DEEP"), &snapshot, &Omp(true)).await.unwrap_err().code, Errc::Conflict);
        assert_eq!(read(path), changed);
    }
}

#[test]
fn markers_and_reserved_text_are_checked() {
    let canonical = render("DEEP", &research("DEEP").rules, false).unwrap();
    let bad = [
        "<!-- omp-gui:workflow X -->\n".to_owned(),
        "<!-- /omp-gui:workflow -->\n".into(),
        "<!-- omp-gui:workflow -->\n".into(),
        canonical.replace("workflow DEEP", "workflow WRONG"),
        canonical.replace("role is `DEEP`", "role is `OTHER`"),
        format!("{canonical}\n{canonical}\n"),
        canonical.replace(END, "<!-- /omp-gui:workflow bad -->"),
        format!("{START}OUTER -->\n{canonical}\n{END}"),
    ];
    bad.iter().for_each(|text| assert!(parse(text).is_err(), "{text}"));
    let external = [
        canonical.replace("Route work only to these agents.", "Use discretion."),
        canonical.replace("## Research Mode", "## Changed header"),
        canonical.replace("When the active model role is `DEEP`,", "This role"),
        canonical.replace(END, &format!("\n{FIELD}\n### Routing\n\n- `scout`: a\n- `scout`: b\n{END}")),
    ];
    external.iter().for_each(|text| assert!(matches!(parse(text).unwrap().blocks[0].rules, Rules::External { .. }), "{text}"));
    let note = |agent: &str| RoutingNote { agent: agent.into(), note: "Look up.".into() };
    let block = |heading: &str, text: &str| RuleBlock { heading: heading.into(), text: text.into() };
    for fields in [
        ManagedFields { routing: vec![note("scout"), note("scout")], ..Default::default() },
        ManagedFields { routing: vec![note("other")], ..Default::default() },
        ManagedFields { blocks: vec![block("Routing", "Text")], ..Default::default() },
        ManagedFields { blocks: vec![block("Notes", &format!("Before\n{FIELD}\nAfter"))], ..Default::default() },
    ] {
        assert!(render("DEEP", &managed("DEEP", "", fields).rules, false).is_err());
    }
    assert_eq!((role_for("Deep Research").unwrap().as_str(), role_for("  my  weird!!name-1 ").unwrap().as_str()), ("DEEP_RESEARCH", "MY_WEIRD_NAME-1"));
    assert!(role_for("!!!").is_err());
}
