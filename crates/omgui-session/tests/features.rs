use async_trait::async_trait;
use futures::future::BoxFuture;
use omgui_bus::{Authorize, JournalOptions, NodeKey, SessionId, Store};
use omgui_contracts::Summarize;
use omgui_contracts::harness::{Adapter, Answer, Capabilities, Feature, HarnessSession, Prompt, SessionConfig, SessionState, unsupported};
use omgui_core::{Dom, Draft, ElementKind as K, NodeId, PatchSink, SessionMode, Value, attr};
use omgui_session::hooks::{self, Advisor, TurnHooks};
use omgui_session::library::Library;
use omgui_session::plan::{self, Outcome, Verdict};
use omgui_util::error::{Errc, Result, fail};
use std::path::Path;
use std::sync::{Arc, Mutex};

struct Nobody;
impl Authorize for Nobody {
    fn authorize(&self, _: &SessionId, _: &NodeKey, _: &Draft, _: &Dom) -> Result<()> { fail(Errc::PermissionDenied, "local only") }
}

fn library(dir: &Path) -> Library {
    Library::new(Store::new(dir, JournalOptions::default()).unwrap(), NodeKey([1; 32]), Arc::new(Nobody))
}

#[derive(Default)]
struct Seen {
    modes: Mutex<Vec<SessionMode>>,
    contexts: Mutex<Vec<Option<String>>>,
    forked: Mutex<Vec<Dom>>,
}

struct Echo(Arc<dyn PatchSink>, NodeId, Arc<Seen>);

#[async_trait]
impl HarnessSession for Echo {
    async fn send(&self, prompt: Prompt) -> Result<()> {
        let turn = self.0.commit(Draft::insert(self.1, K::Turn, [(attr::STATUS, Value::from("done"))], ""))?.node;
        self.0.commit(Draft::insert(turn, K::Message, [(attr::ROLE, Value::from("user"))], prompt.text.as_str()))?;
        self.0.commit(Draft::insert(turn, K::Message, [(attr::ROLE, Value::from("assistant"))], format!("echo {}", prompt.text)))?;
        Ok(())
    }
    async fn interrupt(&self) -> Result<()> { Ok(()) }
    async fn answer(&self, _: NodeId, _: Answer) -> Result<()> { Err(unsupported("echo", "answer")) }
    async fn set_mode(&self, mode: SessionMode) -> Result<()> {
        self.2.modes.lock().unwrap().push(mode);
        Err(unsupported("echo", "set_mode"))
    }
    fn harness(&self) -> &'static str { "echo" }
    fn state(&self) -> SessionState { SessionState::Idle }
    async fn wait_idle(&self) -> Result<()> { Ok(()) }
    async fn shutdown(&self) -> Result<()> { Ok(()) }
}

#[derive(Default)]
struct EchoAdapter {
    native_fork: bool,
    seen: Arc<Seen>,
}

#[async_trait]
impl Adapter for EchoAdapter {
    fn harness(&self) -> &'static str { "echo" }
    fn capabilities(&self) -> Capabilities {
        Capabilities { features: if self.native_fork { vec![Feature::Fork] } else { vec![] }, import: true, export: true, ..Default::default() }
    }
    async fn start(&self, config: SessionConfig, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        self.seen.contexts.lock().unwrap().push(config.context.clone());
        let attrs = [(attr::ID, Value::from(config.session_id)), (attr::HARNESS, "echo".into()), (attr::NODE, "me".into()), (attr::CREATED, Value::Int(1))];
        let root = sink.commit(Draft::insert(NodeId::DOCUMENT, K::Session, attrs, ""))?.node;
        Ok(Box::new(Echo(sink, root, self.seen.clone())))
    }
    async fn resume(&self, _: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        Ok(Box::new(Echo(sink, dom.root().unwrap().id, self.seen.clone())))
    }
    async fn fork(&self, config: SessionConfig, dom: &Dom, sink: Arc<dyn PatchSink>) -> Result<Box<dyn HarnessSession>> {
        self.seen.forked.lock().unwrap().push(dom.clone());
        self.resume(config, dom, sink).await
    }
    fn import(&self, native: &Path, sink: &dyn PatchSink) -> Result<()> {
        let text = std::fs::read_to_string(native)?;
        let attrs = [(attr::ID, Value::from("native-7")), (attr::HARNESS, "echo".into()), (attr::NODE, "".into()), (attr::CREATED, Value::Int(5))];
        let root = sink.commit_at(Draft::insert(NodeId::DOCUMENT, K::Session, attrs, ""), 5)?.node;
        for line in text.lines() {
            let turn = sink.commit_at(Draft::insert(root, K::Turn, [(attr::STATUS, Value::from("done"))], ""), 6)?.node;
            sink.commit_at(Draft::insert(turn, K::Message, [(attr::ROLE, Value::from("user"))], line), 6)?;
        }
        Ok(())
    }
    fn export(&self, dom: &Dom, out: &Path) -> Result<()> {
        Ok(std::fs::write(out, dom.iter().filter(|n| n.kind == K::Message).map(|n| n.text.as_str()).collect::<Vec<_>>().join("\n"))?)
    }
}

fn config(id: &str) -> SessionConfig { SessionConfig { session_id: id.to_owned(), node: "me".into(), ..Default::default() } }
fn prompt(text: &str) -> Prompt { Prompt { text: text.into(), by: "me".into(), ..Default::default() } }
fn root_of(lib: &Library, id: &str) -> omgui_core::Node { lib.load(id).unwrap().root().unwrap().clone() }

async fn two_turns(lib: &Library, adapter: &EchoAdapter) -> Vec<NodeId> {
    let session = adapter.start(config("s1"), lib.create("s1").unwrap().writer).await.unwrap();
    session.send(prompt("first")).await.unwrap();
    session.send(prompt("second")).await.unwrap();
    lib.turn_seqs("s1").unwrap().into_iter().map(|(node, _)| node).collect()
}

#[tokio::test]
async fn sessions_persist_fork_import_and_export() {
    let dir = tempfile::tempdir().unwrap();
    let adapter = EchoAdapter { native_fork: true, ..Default::default() };
    let lib = library(&dir.path().join("store"));
    let turns = two_turns(&lib, &adapter).await;
    let dom = Dom::clone(&lib.load("s1").unwrap());
    assert!(lib.close("s1").unwrap());
    let lib = library(&dir.path().join("store"));
    assert_eq!(lib.open("s1").unwrap().writer.with_dom(Dom::clone), dom, "reopens from its journal");

    let source = lib.through_turn("s1", turns[0]).unwrap();
    omgui_session::fork(&adapter, &lib, &source, config("b1")).await.unwrap().send(prompt("third")).await.unwrap();
    let root = root_of(&lib, "b1");
    assert_eq!((root.str_attr(attr::ID), root.str_attr(attr::PARENT_SESSION)), (Some("b1"), Some("s1")));
    assert_eq!(root.int_attr(attr::FORKED_AT), Some(source.seq() as i64));
    assert_eq!(adapter.seen.forked.lock().unwrap()[0].seq(), source.seq() + 3, "native fork relabels the root only");

    let fallback = EchoAdapter::default();
    let target = lib.before_turn("s1", turns[1]).unwrap();
    assert!(target.get(turns[1]).is_none() && target.get(turns[0]).is_some());
    omgui_session::fork(&fallback, &lib, &target, config("r1")).await.unwrap();
    let context = fallback.seen.contexts.lock().unwrap()[0].clone().unwrap();
    assert!(context.contains("user: first") && !context.contains("second"), "{context}");
    assert_eq!(root_of(&lib, "r1").int_attr(attr::FORKED_AT), Some(target.seq() as i64));
    assert_eq!(*lib.load("s1").unwrap(), dom, "the old timeline is untouched");

    let (native, out) = (dir.path().join("native.txt"), dir.path().join("out.txt"));
    std::fs::write(&native, "alpha\nbeta").unwrap();
    lib.import(&adapter, &native, "imp-1", "my-node").unwrap();
    let root = root_of(&lib, "imp-1");
    assert_eq!((root.str_attr(attr::ID), root.str_attr(attr::NATIVE_ID), root.str_attr(attr::NODE)), (Some("imp-1"), Some("native-7"), Some("my-node")));
    lib.export(&adapter, "imp-1", &out).unwrap();
    assert_eq!(std::fs::read_to_string(&out).unwrap(), "alpha\nbeta");
    assert!(lib.import(&adapter, &dir.path().join("missing"), "imp-2", "me").is_err());
    assert!(lib.load("imp-2").is_err(), "a failed import leaves nothing behind");
    lib.delete("s1").unwrap();
    assert!(lib.load("s1").is_err() && lib.live("s1").is_none());
    assert!(lib.export_xml("imp-1", &out).is_ok() && std::fs::read_to_string(&out).unwrap().contains("<session"));
}

#[tokio::test]
async fn plan_mode_denies_tool_approvals_until_the_plan_is_approved() {
    let dir = tempfile::tempdir().unwrap();
    let adapter = EchoAdapter::default();
    let lib = library(dir.path());
    let writer = lib.create("p1").unwrap().writer;
    let session = adapter.start(config("p1"), writer.clone()).await.unwrap();
    let dom = || writer.with_dom(Dom::clone);
    let step = plan::begin(&dom(), writer.as_ref()).unwrap();
    assert!(plan::open_step(&dom()) == Some(step));

    session.send(Prompt { context: vec![omgui_contracts::harness::ContextBlock::Instruction { instruction: plan::PLAN_STEP.into() }], ..prompt("add a cache") }).await.unwrap();
    let turn = lib.turn_seqs("p1").unwrap()[0].0;
    let approval = writer.commit(Draft::insert(turn, K::Decision, [(attr::KIND, Value::from("approval")), (attr::STATUS, Value::from("waiting"))], "rm")).unwrap().node;
    assert_eq!(plan::verdict(dom().get(approval).unwrap()).unwrap().values, ["deny"]);

    let root = dom().root().unwrap().id;
    let review = plan::submit(writer.as_ref(), root, step, plan::plan_text(&dom(), turn).unwrap()).unwrap();
    assert!(plan::is_app_plan(&dom(), review) && !plan::is_app_plan(&dom(), approval));
    let Outcome::Revise { step, prompt: again } = plan::answer_plan(session.as_ref(), &dom(), writer.as_ref(), review, "me", Verdict::Reject("smaller".into())).await.unwrap() else { panic!("reject keeps plan mode") };
    assert!(again.contains("smaller") && !again.contains(plan::PLAN_STEP), "plan mode adds its step as context, not prompt text: {again}");
    let review = plan::submit(writer.as_ref(), root, step, "1. small cache").unwrap();
    let Outcome::Execute { prompt: go } = plan::answer_plan(session.as_ref(), &dom(), writer.as_ref(), review, "me", Verdict::Edit("1. tiny cache".into())).await.unwrap() else { panic!("edit approves") };
    assert!(go.contains("1. tiny cache"));
    assert_eq!(dom().root().unwrap().str_attr(attr::MODE), Some("normal"));
    assert_eq!(dom().get(review).unwrap().attr(attr::ANSWER), Some(&Value::List(vec![Value::from("edit")])));
    assert_eq!(adapter.seen.modes.lock().unwrap().as_slice(), [SessionMode::Normal]);
}

#[tokio::test]
async fn compaction_and_the_advisor_use_the_small_model() {
    let dir = tempfile::tempdir().unwrap();
    let adapter = EchoAdapter::default();
    let lib = library(dir.path());
    let turns = two_turns(&lib, &adapter).await;
    let live = lib.live("s1").unwrap();
    let source = live.writer.with_dom(Dom::clone);
    let running = adapter.resume(config("s1"), &source, live.writer.clone()).await.unwrap();
    let asked = Arc::new(Mutex::new(Vec::new()));
    let answers = Mutex::new(vec!["They said first and second.", "You ignored the rule.", "OK."]);
    let log = asked.clone();
    let model: Summarize = Arc::new(move |_: String, prompt: String| -> BoxFuture<'static, Result<String>> {
        log.lock().unwrap().push(prompt);
        let answer = answers.lock().unwrap().remove(0).to_owned();
        Box::pin(async move { Ok(answer) })
    });
    let request = omgui_session::Compaction { running: running.as_ref(), source: &source, source_sink: live.writer.as_ref(), next: config("s1-c"), smol_model: "smol", instructions: Some("keep it short") };
    omgui_session::compact(&adapter, &lib, &model, request).await.unwrap().unwrap();
    assert!(asked.lock().unwrap()[0].contains("user: first") && asked.lock().unwrap()[0].contains("keep it short"));
    let context = adapter.seen.contexts.lock().unwrap()[1].clone().unwrap();
    assert!(context.contains("They said first and second.") && !context.contains("user: first"), "{context}");
    let dom = lib.load("s1").unwrap();
    let compaction = dom.iter().find(|n| n.kind == K::Compaction).unwrap();
    assert_eq!(compaction.attr(attr::COVERS), Some(&Value::List(turns.iter().map(|t| Value::Int(t.0 as i64)).collect())));
    assert_eq!(root_of(&lib, "s1-c").str_attr(attr::PARENT_SESSION), Some("s1"));

    let advisor = Advisor::new(model);
    let note = advisor.review(&dom, turns[0], Some("Use tabs.")).await.unwrap().unwrap();
    assert!(asked.lock().unwrap()[1].contains("Use tabs.") && asked.lock().unwrap()[1].contains("user: first"));
    assert!(asked.lock().unwrap()[1].contains("runs on the echo harness"), "the advisor must know whose turn it judges");
    let message = hooks::record_note(live.writer.as_ref(), turns[0], &note).unwrap();
    assert_eq!(live.writer.with_dom(|d| d.get(message).unwrap().str_attr(attr::BY).map(str::to_owned)).as_deref(), Some(hooks::ADVISOR));
    assert_eq!(advisor.review(&dom, turns[0], None).await.unwrap(), None, "OK means no note");
}

#[test]
fn rules_feed_the_context_and_each_turn() {
    let dir = tempfile::tempdir().unwrap();
    let (home, cwd) = (dir.path().join("home"), dir.path().join("project"));
    for (path, text) in [
        (home.join(".omp/agent/rules/style.md"), "Use tabs."),
        (cwd.join(".omp/rules/style.md"), "---\nalwaysApply: true\n---\nUse four spaces."),
        (cwd.join(".omp/rules/db.md"), "---\ndescription: \"Database migrations\"\nglobs: migrations/**\n---\nNever drop columns."),
    ] {
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        std::fs::write(path, text).unwrap();
    }
    let rules = hooks::discover_rules(&cwd, &home);
    assert_eq!(rules.iter().map(|r| r.name.as_str()).collect::<Vec<_>>(), ["db", "style"]);
    let text = hooks::rules_context(&rules).unwrap();
    assert!(text.contains("Use four spaces.") && !text.contains("Use tabs."), "project overrides global: {text}");
    assert!(text.contains("db: Database migrations") && !text.contains("Never drop"), "{text}");
    let mut config = config("h1");
    let mut turn_hooks = TurnHooks::start(&mut config, Some(text.clone()));
    assert!(config.context.as_deref().unwrap().contains("Use four spaces."));
    assert!(turn_hooks.before_turn(Some(text)).is_empty());
    turn_hooks.advise("Mind the rule.".into());
    assert_eq!(turn_hooks.before_turn(Some("Use tabs only.".into())), ["[The project rules changed]\nUse tabs only.", "[Advisor note on your last turn]\nMind the rule."]);
}

#[test]
fn opening_a_live_session_twice_is_refused() {
    let dir = tempfile::tempdir().unwrap();
    let lib = library(dir.path());
    lib.create("s").unwrap();
    std::fs::remove_dir_all(dir.path().join("s")).unwrap();
    assert_eq!(lib.create("s").err().map(|e| e.code), Some(Errc::AlreadyExists), "one writer per live session");
}

#[tokio::test]
async fn rewind_reopens_at_each_journal_boundary_without_resending_or_losing_the_draft() {
    use omgui_contracts::harness::{RewindBinding, RewindReceipt};
    use omgui_session::rewind::{self, Recovery};

    // Model process exit after intent, receipt, cursor, and each suffix removal.
    for boundary in 0..=4 {
        let dir = tempfile::tempdir().unwrap();
        let lib = library(dir.path());
        let turns = two_turns(&lib, &EchoAdapter::default()).await;
        let live = lib.open("s1").unwrap();
        let (root, target) = live.writer.with_dom(|dom| (dom.root().unwrap().id, dom.get(turns[0]).unwrap().children[0]));
        let draft = if boundary % 2 == 0 { "unsent draft" } else { "" };
        let seq = live.writer.seq();
        assert!(rewind::begin(&live, seq - 1, target, draft).is_err());
        assert_eq!(seq, live.writer.seq());
        let op = rewind::begin(&live, seq, target, draft).unwrap();
        assert!(rewind::begin(&live, live.writer.seq(), target, "replacement").is_err());
        let receipt = RewindReceipt {
            binding: RewindBinding { session_id: "s1".into(), operation_id: op.to_string(), target },
            editor_text: "first".into(),
            root_attrs: vec![("x-test-resume-at".into(), Some("cursor".into()))],
        };
        let mut wrong = receipt.clone();
        wrong.binding.target = turns[1];
        assert!(rewind::confirm(&live, op, &wrong).is_err());
        if boundary > 0 {
            rewind::confirm(&live, op, &receipt).unwrap();
            rewind::confirm(&live, op, &receipt).unwrap();
            assert!(rewind::reject(&live, op).is_err());
        }
        if boundary >= 2 { live.writer.commit(Draft::set(root, "x-test-resume-at", "cursor")).unwrap(); }
        if boundary >= 3 { live.writer.commit(Draft::remove(turns[0])).unwrap(); }
        if boundary >= 4 { live.writer.commit(Draft::remove(turns[1])).unwrap(); }
        lib.close("s1").unwrap();

        let live = lib.open("s1").unwrap();
        let result = rewind::recover(&live).unwrap().unwrap();
        if boundary == 0 {
            let Recovery::Unconfirmed { operation, target: recorded, draft: saved, checkpoint } = &result else { panic!("missing intent") };
            assert_eq!((*operation, *recorded, saved.text.as_str()), (op, target, draft));
            assert!(!live.journal.load_at(*checkpoint).unwrap().contains(turns[0]));
            assert!(live.writer.with_dom(|dom| turns.iter().all(|t| dom.contains(*t))));
        } else {
            let restored = if draft.is_empty() { "first" } else { draft };
            assert_eq!(result, Recovery::Completed { operation: op, draft: restored.into() });
            assert!(live.writer.with_dom(|dom| turns.iter().all(|t| !dom.contains(*t))));
            assert_eq!(root_of(&lib, "s1").str_attr("x-test-resume-at"), Some("cursor"));
        }
        let seq = live.writer.seq();
        lib.close("s1").unwrap();
        let reopened = lib.open("s1").unwrap();
        assert_eq!(rewind::recover(&reopened).unwrap(), Some(result));
        assert_eq!(seq, reopened.writer.seq());
        if boundary == 0 {
            assert!(rewind::update_draft(&reopened, op, "foreign replacement").is_err());
            assert!(rewind::consume(&reopened, op).is_err());
            rewind::reject(&reopened, op).unwrap();
        } else {
            rewind::update_draft(&reopened, op, "edited after reopening").unwrap();
            let edited_seq = reopened.writer.seq();
            rewind::update_draft(&reopened, op, "edited after reopening").unwrap();
            assert_eq!(reopened.writer.seq(), edited_seq);
            lib.close("s1").unwrap();
            let edited = lib.open("s1").unwrap();
            assert_eq!(rewind::recover(&edited).unwrap(), Some(Recovery::Completed { operation: op, draft: "edited after reopening".into() }));
            rewind::consume(&edited, op).unwrap();
        }
        lib.close("s1").unwrap();
        assert_eq!(rewind::recover(&lib.open("s1").unwrap()).unwrap(), None);
    }
}

#[tokio::test]
async fn rewind_preserves_concurrent_history_and_its_confirmed_receipt() {
    use omgui_contracts::harness::{RewindBinding, RewindReceipt};
    use omgui_session::rewind;
    let dir = tempfile::tempdir().unwrap();
    let lib = library(dir.path());
    let turns = two_turns(&lib, &EchoAdapter::default()).await;
    let live = lib.open("s1").unwrap();
    let root = live.writer.with_dom(|dom| dom.root().unwrap().id);
    let target = turns[1];
    let op = rewind::begin(&live, live.writer.seq(), target, "draft").unwrap();
    let concurrent = live.writer.commit(Draft::insert(root, K::Turn, [(attr::STATUS, Value::from("done"))], "")).unwrap().node;
    let receipt = RewindReceipt { binding: RewindBinding { session_id: "s1".into(), operation_id: op.to_string(), target }, editor_text: "second".into(), root_attrs: vec![] };
    rewind::confirm(&live, op, &receipt).unwrap();
    let seq = live.writer.seq();
    assert_eq!(rewind::recover(&live).unwrap_err().code, Errc::Conflict);
    let (checkpoint, draft) = rewind::checkpoint(&live).unwrap().unwrap();
    assert_eq!(draft.text, "draft");
    assert!(!live.journal.load_at(checkpoint).unwrap().contains(target));
    assert_eq!(seq, live.writer.seq());
    assert!(live.writer.with_dom(|dom| dom.contains(target) && dom.contains(concurrent)));
    assert!(rewind::reject(&live, op).is_err());
}

#[tokio::test]
async fn closed_journal_prevents_native_rewind_dispatch() {
    use omgui_session::rewind;
    let dir = tempfile::tempdir().unwrap();
    let lib = library(dir.path());
    let turns = two_turns(&lib, &EchoAdapter::default()).await;
    let live = lib.open("s1").unwrap();
    let seq = live.writer.seq();
    live.journal.close().unwrap();
    let mut native_calls = 0;
    let result = rewind::begin(&live, seq, turns[1], "draft").map(|_| native_calls += 1);
    assert_eq!(result.unwrap_err().code, Errc::Closed);
    assert_eq!(native_calls, 0);
    assert_eq!(live.writer.seq(), seq);
    assert!(live.writer.with_dom(|dom| dom.contains(turns[1])));
}

#[tokio::test]
async fn staged_destination_draft_survives_restart_without_a_native_rewind() {
    use omgui_session::rewind::{self, Recovery};
    let dir = tempfile::tempdir().unwrap();
    let lib = library(dir.path());
    let turns = two_turns(&lib, &EchoAdapter::default()).await;
    let live = lib.open("s1").unwrap();
    rewind::stage_draft(&live, "fresh destination").unwrap();
    assert!(rewind::stage_draft(&live, "overwrite").is_err());
    lib.fork("s1", live.writer.seq(), "fork").unwrap();
    let published = lib.store().read("fork").unwrap();
    assert!(!rewind::has_recovery_state(&published), "published history must be detached");
    lib.close("fork").unwrap();
    let fork = lib.open("fork").unwrap();
    assert!(rewind::recover(&fork).unwrap().is_none(), "editor state belongs to the original session");
    rewind::stage_draft(&fork, "fork draft").unwrap();
    lib.close("s1").unwrap();
    let reopened = lib.open("s1").unwrap();
    let Some(Recovery::Completed { operation, draft }) = rewind::recover(&reopened).unwrap() else { panic!("missing staged draft") };
    assert_eq!(draft, "fresh destination");
    assert!(rewind::checkpoint(&reopened).unwrap().is_none());
    assert!(reopened.writer.with_dom(|dom| turns.iter().all(|id| dom.contains(*id))));
    rewind::consume(&reopened, operation).unwrap();
    assert_eq!(rewind::recover(&reopened).unwrap(), None);
}

#[tokio::test]
async fn rewind_fork_publishes_initialized_identity_and_draft_before_launch() {
    use omgui_contracts::harness::{PreparedRewindFork, VerifiedRewindCheckpoint};
    use omgui_session::rewind::{self, Recovery};

    let dir = tempfile::tempdir().unwrap();
    let lib = Arc::new(library(dir.path()));
    two_turns(&lib, &EchoAdapter::default()).await;
    let source = lib.open("s1").unwrap();
    let root = source.writer.with_dom(|dom| dom.root().unwrap().id);
    source.writer.commit(Draft::set(root, attr::NATIVE_ID, "native-source")).unwrap();
    rewind::stage_draft(&source, "source draft").unwrap();
    let seq = source.writer.seq();
    let config = SessionConfig { session_id: "fork".into(), ..Default::default() };

    let observers = Arc::clone(&lib);
    let interrupted = VerifiedRewindCheckpoint::new(move |config, _| {
        assert_eq!(observers.ids().unwrap(), ["s1"]);
        assert_eq!(observers.store().read(&config.session_id).unwrap_err().code, Errc::NotFound);
        fail(Errc::Io, "interrupted fork preparation")
    });
    let error = lib.fork_rewind("s1", seq, &config, &interrupted, "recovered draft").err().unwrap();
    assert_eq!(error.code, Errc::Io);
    assert_eq!(lib.ids().unwrap(), ["s1"]);

    let invalid_draft = VerifiedRewindCheckpoint::new(move |_, _| {
        Ok(PreparedRewindFork::new(
            vec![Draft::clear(NodeId(u64::MAX), attr::NATIVE_ID)],
            |_, _, _| panic!("failed initialization cannot launch"),
        ))
    });
    assert!(lib.fork_rewind("s1", seq, &config, &invalid_draft, "recovered draft").is_err());
    assert_eq!(lib.ids().unwrap(), ["s1"]);

    let initialized = VerifiedRewindCheckpoint::new(move |_, _| {
        Ok(PreparedRewindFork::new(
            vec![Draft::set(root, attr::NATIVE_ID, "native-fork")],
            |_, _, _| panic!("the fork is never launched in this test"),
        ))
    });
    let (fork, _, launch) = lib.fork_rewind("s1", seq, &config, &initialized, "recovered draft").unwrap();
    drop(launch);
    assert_eq!(fork.journal.parent().unwrap().session_id, "s1");
    assert_eq!(fork.journal.parent().unwrap().forked_at, seq);
    lib.close("fork").unwrap();
    let reopened = lib.open("fork").unwrap();
    assert!(reopened.writer.with_dom(|dom| dom.root().unwrap().str_attr(attr::NATIVE_ID) == Some("native-fork")));
    assert!(matches!(rewind::recover(&reopened).unwrap(), Some(Recovery::Completed { draft, .. }) if draft == "recovered draft"));
    assert!(source.writer.with_dom(|dom| dom.root().unwrap().str_attr(attr::NATIVE_ID) == Some("native-source")));
    assert!(matches!(rewind::recover(&source).unwrap(), Some(Recovery::Completed { draft, .. }) if draft == "source draft"));
}

#[tokio::test]
async fn a_torn_rewind_projection_never_exposes_partial_truncation() {
    use omgui_contracts::harness::{RewindBinding, RewindReceipt};
    use omgui_session::rewind::{self, Recovery};

    for after_restart_edit in [false, true] {
        let dir = tempfile::tempdir().unwrap();
        let lib = library(dir.path());
        let turns = two_turns(&lib, &EchoAdapter::default()).await;
        let live = lib.open("s1").unwrap();
        let root = live.writer.with_dom(|dom| dom.root().unwrap().id);
        let operation = rewind::begin(&live, live.writer.seq(), turns[0], "unsent").unwrap();
        let receipt = RewindReceipt {
            binding: RewindBinding { session_id: "s1".into(), operation_id: operation.to_string(), target: turns[0] },
            editor_text: "first".into(),
            root_attrs: vec![("x-test-resume-at".into(), Some("cursor".into()))],
        };
        rewind::confirm(&live, operation, &receipt).unwrap();
        let confirmed = live.writer.with_dom(Dom::clone);
        let path = dir.path().join("s1/journal.loaj");
        let confirmed_len = path.metadata().unwrap().len();
        assert_eq!(rewind::recover(&live).unwrap(), Some(Recovery::Completed { operation, draft: "unsent".into() }));
        lib.close("s1").unwrap();

        let projected_len = path.metadata().unwrap().len();
        assert!(projected_len > confirmed_len);
        let file = std::fs::OpenOptions::new().write(true).open(&path).unwrap();
        file.set_len(projected_len - 1).unwrap();
        drop(file);
        assert_eq!(lib.store().read("s1").unwrap(), confirmed);
        let reopened = lib.open("s1").unwrap();
        assert_eq!(path.metadata().unwrap().len(), confirmed_len);
        assert_eq!(reopened.writer.with_dom(Dom::clone), confirmed);

        if after_restart_edit {
            let another = reopened.writer.commit(Draft::insert(root, K::Turn, [(attr::STATUS, Value::from("done"))], "")).unwrap().node;
            assert_eq!(rewind::recover(&reopened).unwrap_err().code, Errc::Conflict);
            assert!(reopened.writer.with_dom(|dom| turns.iter().chain([&another]).all(|id| dom.contains(*id))));
        } else {
            assert_eq!(rewind::recover(&reopened).unwrap(), Some(Recovery::Completed { operation, draft: "unsent".into() }));
            assert!(reopened.writer.with_dom(|dom| turns.iter().all(|id| !dom.contains(*id))));
        }
    }
}
