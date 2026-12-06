use omgui_contracts::agent_run::{Activity, RunDetails};
use omgui_contracts::harness::{Adapter, Answer, AudioCommand, AudioEvent, AudioResponse, BtwRecord, DraftAttachments, HarnessAccount, LivePhase, LiveRole, LoginControl, LoginUpdate, ModelSettings, Prompt, RewindBinding, RewindOutcome, RewindReceipt, SessionConfig, SessionEvent, SessionState, UrlOpener};
use omgui_core::{Dom, DomWriter, Draft, ElementKind, MemorySink, Node, NodeId, PatchSink, attr};
use omgui_harness::kit::NativeCodec;
use omgui_harness::omp::account::{OmpAccount, OmpLaunch, OmpService};
use omgui_harness::omp::history::{delete_project_session, project_history, project_session};
use omgui_harness::omp::mapper::{Input, Mapper};
use omgui_harness::omp::rpc::Incoming;
use omgui_harness::omp::{MEMORY_OFF, OmpAdapter, OmpAdapterConfig, OmpNative, OneShot};
use omgui_harness::testing::{FakeProcess, WatchSink, handshake_v2, round_trip};
use omgui_settings::models::login::OmpProviderAccount;
use omgui_settings::models::rpc::{LoginProvider, LogoutAccount, OmpRpc};
use omgui_util::error::Errc;
use serde_json::{Value, json};
use std::path::Path;
use std::sync::{Arc, Mutex};
use std::time::Duration;

fn feed(mapper: impl FnOnce(NodeId) -> Mapper, lines: &[Value]) -> (Mapper, Dom) {
    let (mapper, sink) = feed_into(mapper, lines);
    (mapper, sink.dom())
}

fn feed_into(mapper: impl FnOnce(NodeId) -> Mapper, lines: &[Value]) -> (Mapper, MemorySink) {
    let sink = MemorySink::new();
    let attrs: Vec<(&str, omgui_core::Value)> = vec![(attr::ID, "s".into()), (attr::HARNESS, "omp".into()), (attr::NODE, "owner".into()), (attr::CREATED, 1_i64.into()), (attr::SCHEMA, 1_i64.into())];
    let mut mapper = mapper(sink.commit(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, attrs, "")).unwrap().node);
    let w = DomWriter::new(&sink);
    for line in lines.iter().cloned() {
        let input = match line["$"].as_str() {
            Some("send") => Input::Sent { id: line["id"].as_str().unwrap().into(), prompt: Prompt { text: line["text"].as_str().unwrap().into(), by: "owner".into(), ..Default::default() } },
            _ => Input::Frame(Incoming::from_json(line)),
        };
        mapper.apply(input, &w).unwrap();
    }
    (mapper, sink)
}

fn turn(status: &str) -> Vec<Value> {
    vec![json!({"$": "send", "id": "p", "text": "read a.rs"}), json!({"type": "agent_start"}), json!({"type": "prompt_result", "id": "p", "agentInvoked": true, "status": status})]
}

const RUN_DETAILS: &str = attr::RUN_DETAILS;

fn job<'a>(dom: &'a Dom, id: &str) -> &'a Node {
    dom.iter().find(|n| n.kind == ElementKind::Job && n.str_attr(attr::ID) == Some(id)).expect("job card")
}

fn details<'a>(dom: &'a Dom, id: &str) -> (&'a Node, RunDetails) {
    let node = job(dom, id);
    (node, RunDetails::from_job(node).expect("run details snapshot"))
}

// Envelope and nested field names follow the pinned OMP task RPC types.
fn lifecycle(id: &str, status: &str, owner: &[(&str, Value)]) -> Value {
    let mut payload = json!({"id": id, "agent": "builder", "index": 0, "status": status});
    for (key, value) in owner {
        payload[key] = value.clone();
    }
    json!({"type": "subagent_lifecycle", "payload": payload})
}

fn progress(index: i64, id: &str, status: &str, owner: &[(&str, Value)], fields: &[(&str, Value)]) -> Value {
    let mut payload = json!({
        "index": index, "agent": "builder", "agentSource": "bundled", "task": "",
        "progress": json!({"id": id, "agent": "builder", "status": status}),
    });
    for (key, value) in owner {
        payload[key] = value.clone();
    }
    let p = payload.get_mut("progress").unwrap();
    for (key, value) in fields {
        p[key] = value.clone();
    }
    json!({"type": "subagent_progress", "payload": payload})
}

#[test]
fn turns_record_their_times_and_only_an_untitled_completed_one_asks_for_a_title_once() {
    let (_, dom) = feed(Mapper::new, &turn("completed")[..2]);
    let turn_node = |dom: &Dom| dom.iter().find(|n| n.kind == ElementKind::Turn).map(|t| (t.int_attr(attr::STARTED).is_some(), t.int_attr(attr::ENDED).is_some()));
    assert_eq!(turn_node(&dom), Some((true, false)));
    assert_eq!(turn_node(&feed(Mapper::new, &turn("completed")).1), Some((true, true)));
    let renames = |mapper: fn(NodeId) -> Mapper, lines: Vec<Value>| {
        let (mut m, _) = feed(mapper, &lines);
        (m.take_rename(), m.take_rename())
    };
    assert_eq!(renames(Mapper::new, turn("completed")), (true, false));
    assert_eq!(renames(Mapper::new, turn("aborted")), (false, false));
    assert_eq!(renames(|root| Mapper::new(root).titled(true), turn("completed")), (false, false));
    let titled = [vec![json!({"type": "session_info_update", "title": "Named", "sessionId": "n"})], turn("completed")].concat();
    assert_eq!(renames(Mapper::new, titled), (false, false));
    let queued = [turn("completed"), vec![json!({"$": "send", "id": "q", "text": "next"})]].concat();
    assert_eq!(renames(Mapper::new, queued), (false, false), "waits until nothing runs");
}

#[test]
fn a_cancelled_turn_keeps_running_subagents_and_late_lifecycles_update_the_same_card() {
    let lifecycle = |id: &str, status: &str| json!({"type": "subagent_lifecycle", "payload": {"id": id, "agent": "code-builder", "status": status, "description": "build it"}});
    let start = vec![
        json!({"$": "send", "id": "p1", "text": "go"}), json!({"type": "agent_start"}),
        lifecycle("sub-a", "started"), lifecycle("sub-b", "started"),
        json!({"type": "subagent_progress", "payload": {"index": 0, "progress": {"id": "sub-a", "currentTool": "grep"}}}),
        json!({"type": "prompt_result", "id": "p1", "agentInvoked": true, "status": "aborted"}),
    ];
    let cards = |dom: &Dom| dom.iter().filter(|n| n.kind == ElementKind::Job && n.str_attr(attr::ID).is_some()).map(|n| (n.str_attr(attr::ID).unwrap_or("").to_owned(), n.str_attr(attr::STATUS).unwrap_or("").to_owned(), n.text.clone())).collect::<Vec<_>>();
    let (_, dom) = feed(Mapper::new, &start);
    assert_eq!(cards(&dom), vec![("sub-a".into(), "running".into(), "build it".into()), ("sub-b".into(), "running".into(), "build it".into())]);
    for (status, expected) in [("completed", "done"), ("failed", "error"), ("aborted", "cancelled")] {
        let lines = [start.clone(), vec![lifecycle("sub-a", status), json!({"type": "session_settled"})]].concat();
        let (_, dom) = feed(Mapper::new, &lines);
        assert_eq!(cards(&dom), vec![("sub-a".into(), expected.into(), "build it".into()), ("sub-b".into(), "running".into(), "build it".into())], "{status}");
        assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Turn).count(), 1, "{status}: a carried-over card opens no turn");
    }
}

#[test]
fn background_subagent_progress_updates_the_original_job() {
    let lifecycle = |status| json!({"type": "subagent_lifecycle", "payload": {"id": "sub-a", "agent": "builder", "status": status}});
    let mut frames = vec![
        json!({"$": "send", "id": "p1", "text": "go"}),
        json!({"type": "agent_start"}),
        lifecycle("started"),
        json!({"type": "session_settled"}),
        json!({"type": "subagent_progress", "payload": {"progress": {"id": "sub-a", "currentTool": "grep"}}}),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    let original = dom.iter().find(|node| node.kind == ElementKind::Job).unwrap();
    assert_eq!(original.str_attr(attr::CURRENT_TOOL), Some("grep"));

    assert_eq!(original.str_attr(attr::STATUS), Some("running"));

    frames.push(json!({"type": "subagent_progress", "payload": {"progress": {"id": "sub-a"}}}));
    let (mapper, dom) = feed(Mapper::new, &frames);
    let job = dom.iter().find(|node| node.kind == ElementKind::Job).unwrap();
    assert_eq!(job.str_attr(attr::CURRENT_TOOL), None);
    assert_eq!(job.str_attr(attr::STATUS), Some("running"));
    assert_eq!(mapper.state(), SessionState::Idle);

    frames.extend([lifecycle("completed"), json!({"type": "session_settled"}), lifecycle("completed")]);
    let (_, dom) = feed(Mapper::new, &frames);
    let jobs: Vec<_> = dom.iter().filter(|n| n.kind == ElementKind::Job).collect();
    assert_eq!(jobs.len(), 1);
    assert_eq!(jobs[0].id, original.id);
    assert_eq!(jobs[0].parent, original.parent);
    assert_eq!(jobs[0].str_attr(attr::STATUS), Some("done"));
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Turn).count(), 1);
}

#[test]
fn subagent_progress_records_model_tokens_and_context_once_per_change() {
    let lifecycle = |status| json!({"type": "subagent_lifecycle", "payload": {"id": "sub-a", "agent": "builder", "status": status}});
    let progress = |tokens: i64, ctx: i64| json!({"type": "subagent_progress", "payload": {"index": 0, "progress": {"id": "sub-a", "resolvedModel": "anthropic/claude-sonnet-4-5:high", "tokens": tokens, "contextTokens": ctx, "contextWindow": 200000, "cost": 0.042, "durationMs": 1500}}});
    let snapshot = |dom: &Dom| {
        let job = dom.iter().find(|n| n.kind == ElementKind::Job).unwrap();
        let usage: Vec<_> = dom.children_of_kind(job.id, ElementKind::Usage).collect();
        assert_eq!(usage.len(), 1, "exactly one usage child");
        (job.str_attr(attr::MODEL).map(str::to_owned), job.int_attr(attr::CONTEXT_TOKENS), job.int_attr(attr::CONTEXT_WINDOW), usage[0].int_attr(attr::TOTAL_TOKENS), usage[0].attr(attr::COST).and_then(|c| c.as_float()), usage[0].int_attr(attr::DURATION_MS))
    };
    let mut frames = vec![json!({"$": "send", "id": "p1", "text": "go"}), json!({"type": "agent_start"}), lifecycle("started"), progress(1200, 900)];
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(snapshot(&dom), (Some("anthropic/claude-sonnet-4-5:high".into()), Some(900), Some(200000), Some(1200), Some(0.042), Some(1500)));
    let nodes = dom.iter().count();
    frames.push(progress(1200, 900));
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.iter().count(), nodes, "an identical tick adds nothing");
    frames.extend([progress(5000, 170000), lifecycle("completed"), json!({"type": "session_settled"}), progress(9999, 1)]);
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.iter().count(), nodes, "later ticks update in place");
    assert_eq!(snapshot(&dom), (Some("anthropic/claude-sonnet-4-5:high".into()), Some(170000), Some(200000), Some(5000), Some(0.042), Some(1500)), "values persist after completion");
}

#[test]
fn live_tool_calls_shell_jobs_and_subagents_record_start_and_end_times() {
    let lines = vec![
        json!({"$": "send", "id": "p1", "text": "go"}), json!({"type": "agent_start"}),
        json!({"type": "tool_execution_start", "toolCallId": "t1", "toolName": "bash", "args": {"command": "sleep 1"}}),
        json!({"type": "subagent_lifecycle", "payload": {"id": "sub-a", "agent": "builder", "status": "started"}}),
        json!({"type": "tool_execution_end", "toolCallId": "t1", "result": {"content": []}, "isError": false}),
        json!({"type": "subagent_lifecycle", "payload": {"id": "sub-a", "agent": "builder", "status": "completed"}}),
    ];
    let (_, dom) = feed(Mapper::new, &lines);
    let timed: Vec<_> = dom.iter().filter(|n| matches!(n.kind, ElementKind::Call | ElementKind::Job)).map(|n| (n.kind, n.int_attr(attr::STARTED).zip(n.int_attr(attr::ENDED)).is_some_and(|(s, e)| e >= s))).collect();
    assert_eq!(timed, [(ElementKind::Call, true), (ElementKind::Job, true), (ElementKind::Job, true)]);
}

#[test]
fn a_steered_message_lands_in_the_running_turn() {
    let said = |id: &str, text: &str| json!({"type": "message_start", "messageId": id, "message": {"role": "user", "content": text}});
    let lines = vec![
        json!({"$": "send", "id": "p1", "text": "go"}), json!({"type": "agent_start"}), said("m1", "go"),
        json!({"$": "send", "id": "p2", "text": "steer now"}), said("m2", "steer now"),
        json!({"type": "prompt_result", "id": "p2", "agentInvoked": true, "status": "completed"}),
        json!({"type": "prompt_result", "id": "p1", "agentInvoked": true, "status": "completed"}),
    ];
    let (_, dom) = feed(Mapper::new, &lines);
    let turns: Vec<_> = dom.iter().filter(|n| n.kind == ElementKind::Turn).collect();
    assert_eq!(turns.len(), 1);
    let users: Vec<&str> = dom.children_of_kind(turns[0].id, ElementKind::Message).filter(|m| m.str_attr(attr::ROLE) == Some("user")).map(|m| m.text.as_str()).collect();
    assert_eq!(users, ["go", "steer now"]);
}

#[test]
fn retry_compaction_and_notice_events_map_to_dom_rows() {
    let cases: &[(&str, Vec<Value>, bool, Option<&str>, &str, &str)] = &[
        ("retry_ok", vec![json!({"type": "auto_retry_start", "attempt": 1, "maxAttempts": 3, "delayMs": 2000, "errorMessage": "503"}), json!({"type": "auto_retry_end", "success": true, "attempt": 1})], false, None, "done", "Retry succeeded on attempt 1"),
        ("retry_err", vec![json!({"type": "auto_retry_start", "attempt": 2, "maxAttempts": 2, "delayMs": 500, "errorMessage": "503"}), json!({"type": "auto_retry_end", "success": false, "attempt": 2, "finalError": "exhausted"})], false, None, "error", "Retry failed after attempt 2: exhausted"),
        ("fallback_applied", vec![json!({"type": "retry_fallback_applied", "from": "a/m1", "to": "b/m2", "role": "default", "reason": "429"})], false, Some("warning"), "done", "Fallback (default): a/m1 -> b/m2 (429)"),
        ("fallback_ok", vec![json!({"type": "retry_fallback_succeeded", "model": "b/m2", "role": "default"})], false, None, "done", "Fallback (default) succeeded with b/m2"),
        ("ttsr", vec![json!({"type": "ttsr_triggered", "rules": [{"name": "no-eval"}, {"name": "no-todo"}]})], false, None, "done", "TTSR triggered: no-eval, no-todo"),
        ("irc", vec![json!({"type": "irc_message", "message": {"content": "hello from irc"}})], false, None, "done", "hello from irc"),
        ("ext_err", vec![json!({"type": "extension_error", "extensionPath": "ext.ts", "event": "turn_end", "error": "boom"})], false, None, "error", "Extension error (ext.ts on turn_end): boom"),
        ("config_warn", vec![json!({"type": "config_warnings_changed"})], false, Some("warning"), "done", "Configuration warnings updated"),
        ("notice_warn", vec![json!({"type": "notice", "level": "warning", "message": "heads up", "source": "cli"})], false, Some("warning"), "done", "heads up"),
        ("compact_run", vec![json!({"type": "auto_compaction_start", "reason": "threshold", "action": "context-full"})], true, Some("threshold"), "running", ""),
        ("compact_done", vec![json!({"type": "manual_compaction_start", "mode": "handoff"}), json!({"type": "manual_compaction_end", "aborted": false, "result": {"summary": "sum", "tokensBefore": 1000}})], true, Some("handoff"), "done", "sum"),
        ("compact_skip", vec![json!({"type": "manual_compaction_start"}), json!({"type": "manual_compaction_end", "aborted": false, "skipped": true, "errorMessage": "nothing to compact"})], true, Some("skipped"), "done", "nothing to compact"),
        ("compact_err", vec![json!({"type": "auto_compaction_start", "reason": "overflow", "action": "compact"}), json!({"type": "auto_compaction_end", "aborted": false, "errorMessage": "model failed"})], true, Some("overflow"), "error", "model failed"),
        ("compact_shake_ok", vec![json!({"type": "auto_compaction_end", "aborted": false})], true, None, "done", ""),
    ];
    for (name, lines, compact, tag, status, text) in cases {
        let (_, dom) = feed(Mapper::new, lines);
        let elem = if *compact { ElementKind::Compaction } else { ElementKind::Message };
        let nodes: Vec<_> = dom.iter().filter(|n| n.kind == elem).collect();
        assert_eq!(nodes.len(), 1, "{name}: count");
        assert_eq!(nodes[0].str_attr(if *compact { attr::REASON } else { attr::KIND }), *tag, "{name}: tag");
        assert_eq!(nodes[0].str_attr(attr::STATUS), Some(*status), "{name}: status");
        assert_eq!(nodes[0].text, *text, "{name}: text");
    }
}

#[test]
fn native_sessions_round_trip() {
    let dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("fixtures/omp/native");
    for fixture in std::fs::read_dir(dir).unwrap() {
        round_trip::<OmpNative>(&fixture.unwrap().path());
    }
}

fn native_calls(path: &Path) -> (Vec<(Option<String>, i64)>, usize) {
    let sink = MemorySink::new();
    <OmpNative as NativeCodec>::import(path, &sink).unwrap();
    let dom = sink.dom();
    let calls = dom.iter().filter(|n| n.kind == ElementKind::Call).map(|n| (n.str_attr(attr::CALL_ID).map(Into::into), n.int_attr(attr::ENDED).unwrap() - n.int_attr(attr::STARTED).unwrap())).collect();
    (calls, dom.iter().filter(|n| n.kind == ElementKind::Ext && n.text.contains("tool_execution_start")).count())
}

#[test]
fn native_import_times_calls_from_omp_start_and_result_stamps() {
    let fixture = Path::new(env!("CARGO_MANIFEST_DIR")).join("fixtures/omp/native/call_timing.jsonl");
    let (calls, starts) = native_calls(&fixture);
    assert_eq!(calls, ["a", "b", "c", "d"].map(|id| (Some(id.to_owned()), 3000)));
    assert_eq!(starts, 2);

    let sink = MemorySink::new();
    let session = sink.commit(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, vec![(attr::ID, omgui_core::Value::from("s")), (attr::HARNESS, "omp".into()), (attr::NODE, "n".into()), (attr::CREATED, 1_000_i64.into())], "")).unwrap().node;
    let turn = sink.commit(Draft::insert(session, ElementKind::Turn, vec![(attr::STARTED, omgui_core::Value::from(1_000_i64))], "")).unwrap().node;
    sink.commit(Draft::insert(turn, ElementKind::Message, vec![(attr::ROLE, omgui_core::Value::from("user"))], "go")).unwrap();
    let call = sink.commit(Draft::insert(turn, ElementKind::Call, vec![(attr::CALL_ID, omgui_core::Value::from("x")), (attr::TOOL, "bash".into()), (attr::STARTED, 2_000_i64.into()), (attr::ENDED, 7_000_i64.into())], "")).unwrap().node;
    sink.commit(Draft::insert(call, ElementKind::Result, Vec::<(&str, omgui_core::Value)>::new(), "ok")).unwrap();
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("fresh.jsonl");
    <OmpNative as NativeCodec>::export(&sink.dom(), &out).unwrap();
    assert_eq!(native_calls(&out), (vec![(Some("x".to_owned()), 5000)], 1));
    round_trip::<OmpNative>(&out);
}

#[test]
fn project_history_lists_titles_newest_first_once_and_deletes_with_sidecars() {
    let dir = tempfile::tempdir().unwrap();
    let (agent, project, other) = (dir.path().join("agent"), dir.path().join("p"), dir.path().join("o"));
    std::fs::create_dir_all(project.join("sub")).unwrap();
    std::fs::create_dir_all(&other).unwrap();
    let write = |rel: &str, lines: &[Value], secs: u64| {
        let path = agent.join("sessions").join(rel);
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        std::fs::write(&path, lines.iter().map(|l| format!("{l}\n")).collect::<String>()).unwrap();
        std::fs::File::options().write(true).open(&path).unwrap().set_modified(std::time::UNIX_EPOCH + Duration::from_secs(secs)).unwrap();
        path
    };
    let header = |id: &str, cwd: &Path| json!({"type": "session", "id": id, "cwd": cwd.join("sub/..").to_string_lossy()});
    let titled = write("a/t.jsonl", &[json!({"type": "title", "title": "Prefix"}), header("t", &project)], 30);
    write("a/dup-old.jsonl", &[header("dup", &project)], 10);
    let dup = write("b/dup-new.jsonl", &[header("dup", &project)], 40);
    std::fs::create_dir_all(dup.with_extension("").join("subagents")).unwrap();
    write("a/foreign.jsonl", &[header("foreign", &other)], 50);
    write("a/bad.jsonl", &[json!({"type": "message"}), header("bad", &project)], 50);
    write("a/relative.jsonl", &[json!({"type": "session", "id": "rel", "cwd": "p"})], 50);
    write("a/nested/deep.jsonl", &[header("deep", &project)], 50);
    let listed = |agent: &Path| project_history(agent, &project).unwrap().into_iter().map(|s| (s.id, s.title)).collect::<Vec<_>>();
    assert_eq!(listed(&agent), [("dup".into(), "dup-new".into()), ("t".into(), "Prefix".into())]);
    assert_eq!(project_session(&titled, &project).unwrap().unwrap().modified, 30_000);
    assert!(project_history(&dir.path().join("none"), &project).unwrap().is_empty());
    delete_project_session(&agent, &project, "dup").unwrap();
    assert!(!dup.exists() && !dup.with_extension("").exists());
    assert_eq!(listed(&agent), [("t".into(), "Prefix".into())]);
    assert_eq!(delete_project_session(&agent, &project, "foreign").unwrap_err().code, Errc::NotFound);
}

#[tokio::test]
async fn one_shot_runs_a_role_without_session_or_memory_and_reports_failures() {
    let dir = tempfile::tempdir().unwrap();
    let d = dir.path().display().to_string().replace('\\', "/");
    let script = format!(
        "#!/bin/sh\nprintf '%s\\n' \"$@\" > '{d}/args'\ncat > '{d}/stdin'\n\
         while [ $# -gt 0 ]; do if [ \"$1\" = --config ]; then cp \"$2\" '{d}/overlay'; fi; shift; done\n\
         if grep -q fail '{d}/stdin'; then echo 'no smol model configured' >&2; exit 2; fi\n\
         if grep -q echo '{d}/stdin'; then cat '{d}/stdin'; exit 0; fi\nprintf answer\n"
    );
    omgui_util::exec::write_executable(&dir.path().join("omp"), script).unwrap();
    let omp = OneShot::new(omgui_util::exec::resolve(&dir.path().join("omp")), dir.path());
    assert_eq!((omp.summarize())("Summarize: ".into(), "the input".into()).await.unwrap(), "answer");
    let read = |name: &str| std::fs::read_to_string(dir.path().join(name)).unwrap();
    let args = read("args");
    let args: Vec<&str> = args.lines().collect();
    assert!(["-p", "--no-session", "--no-tools", "--no-title"].iter().all(|f| args.contains(f)), "{args:?}");
    assert_eq!(args[args.iter().position(|a| *a == "--model").unwrap() + 1], "@smol");
    assert_eq!((read("overlay"), read("stdin")), (MEMORY_OFF.to_owned(), "Summarize: the input".to_owned()));
    assert_eq!(omp.pick(Some(" a/b ")), "a/b");
    assert!(omp.ask("@smol", "fail").await.unwrap_err().msg.contains("no smol model configured"));
    let echoed = (omp.summarize())("".into(), "echo mail@host and @local://x".into()).await.unwrap();
    assert_eq!(read("stdin"), "echo mail@\u{200B}host and @\u{200B}local://x", "omp sees no `@path` mentions in the input");
    assert_eq!(echoed, "echo mail@host and @local://x", "the reply comes back without the guard");
    assert!(OneShot::new(dir.path().join("absent"), dir.path()).ask("@smol", "hi").await.unwrap_err().msg.contains("can't run"));
}

#[tokio::test]
async fn an_existing_summarizer_follows_omp_activation_and_fallback() {
    let dir = tempfile::tempdir().unwrap();
    let install = |name: &str| {
        let path = dir.path().join(name);
        omgui_util::exec::write_executable(&path, format!("#!/bin/sh\ncat >/dev/null\nprintf '%s' '{name}'\n")).unwrap();
        omgui_util::exec::resolve(&path)
    };
    let program = omgui_harness::omp::OmpProgram::from(install("configured"));
    let summarize = OneShot::with_program(program.clone(), dir.path()).summarize();
    let ask = || summarize("Summarize: ".into(), "input".into());
    assert_eq!(ask().await.unwrap(), "configured");
    program.set_managed(Some(install("managed")));
    assert_eq!(ask().await.unwrap(), "managed");
    program.set_managed(None);
    assert_eq!(ask().await.unwrap(), "configured");
}

fn reply(command: &str, data: &str) -> String {
    format!("< {command} {command}\n> {{\"type\":\"response\",\"id\":\"{{{{{command}}}}}\",\"command\":\"{command}\",\"success\":true,\"data\":{data}}}\n")
}

fn failure(command: &str, error: &str) -> String {
    format!("< {command} {command}\n> {{\"type\":\"response\",\"id\":\"{{{{{command}}}}}\",\"command\":\"{command}\",\"success\":false,\"error\":\"{error}\"}}\n")
}

fn session_script(state: &str, audio: bool) -> String {
    let mut script = handshake_v2();
    for command in ["set_event_filter", "set_subagent_subscription", "set_ask_dialog"] {
        script.push_str(&reply(command, "{}"));
    }
    script.push_str(&reply("get_state", state));
    if audio {
        script.push_str(&reply("live_stop", "null"));
    } else {
        script.push_str(&failure("live_stop", "Unknown command: live_stop"));
    }
    script
}

fn adapter(dir: &Path, fake: &FakeProcess) -> OmpAdapter {
    OmpAdapter::new(OmpAdapterConfig { executable: fake.executable().to_owned(), ..OmpAdapterConfig::new("owner", dir.join("state")) })
}

const REWIND_TREE: &str = r#"[{"entry":{"id":"e1","parentId":null,"type":"message","message":{"role":"user","content":"target"}},"children":[]}]"#;

fn rewind_tree(leaf: Value) -> String {
    json!({"leafId":leaf, "tree":serde_json::from_str::<Value>(REWIND_TREE).unwrap()}).to_string()
}

#[tokio::test]
async fn omp_rewind_requires_a_matched_tree_entry_and_verified_destination() {
    for (response, leaf, error) in [
        (r#"{"cancelled":false,"editorText":"wrong draft"}"#, Some(Value::Null), None),
        (r#"{"cancelled":true}"#, Some(json!("e1")), Some(Errc::Cancelled)),
        (r#"{"cancelled":false}"#, Some(json!("wrong-leaf")), Some(Errc::Protocol)),
        (r#"{}"#, None, Some(Errc::Protocol)),
    ] {
        let mut script = session_script(r#"{"sessionId":"native-1","isStreaming":false}"#, false);
        script.push_str(&reply("get_tree", &rewind_tree(json!("e1"))));
        script.push_str(&reply("navigate_tree", response));
        if let Some(leaf) = leaf {
            script.push_str(&reply("get_tree", &rewind_tree(leaf)));
        }
        let dir = tempfile::tempdir().unwrap();
        let fake = FakeProcess::install(dir.path(), &script).unwrap();
        let sink = Arc::new(WatchSink::default());
        let config = SessionConfig { session_id: "app-1".into(), cwd: dir.path().to_owned(), ..Default::default() };
        let session = adapter(dir.path(), &fake).start(config, sink.clone()).await.unwrap();
        let writer = DomWriter::new(&sink.inner);
        let root = sink.inner.dom().root().unwrap().id;
        let turn = writer.insert(root, ElementKind::Turn, [] as [(&str, &str); 0], "").unwrap();
        let target = writer.insert(turn, ElementKind::Message, [(attr::ROLE, "user"), ("x-omp-entry", r#"{"id":"e1"}"#)], "target").unwrap();
        let source = sink.inner.dom();
        let binding = RewindBinding { session_id: "app-1".into(), operation_id: "fixture".into(), target };
        let bound = binding.clone();
        let record_sink = sink.clone();
        let record = move |receipt: &RewindReceipt| {
            assert!(error.is_none());
            assert_eq!(receipt.binding, bound);
            assert_eq!(receipt.root_attrs, vec![("x-rewind-entry".to_owned(), Some("e1".to_owned()))]);
            assert!(record_sink.inner.with_dom(|dom| dom.root().unwrap().str_attr("x-rewind-entry").is_none()));
            Ok(())
        };
        let wrong = session.rewind_in_place(&binding, &source, 0, "wrong prompt", &record).await;
        assert!(matches!(wrong, RewindOutcome::Unchanged(error) if error.code == Errc::InvalidArgument));
        let outcome = session.rewind_in_place(&binding, &source, 0, "target", &record).await;
        match error {
            None => assert!(matches!(outcome, RewindOutcome::Confirmed(receipt) if receipt.editor_text == "target")),
            Some(Errc::Cancelled) => assert!(matches!(outcome, RewindOutcome::Unchanged(error) if error.code == Errc::Cancelled)),
            Some(code) => assert!(matches!(outcome, RewindOutcome::Unknown(error) if error.code == code)),
        }
        assert!(sink.inner.with_dom(|dom| dom.root().unwrap().str_attr("x-rewind-entry").is_none()));
        session.shutdown().await.unwrap();
    }
}

#[tokio::test]
async fn omp_rewind_matches_file_mentions_and_context_without_restoring_either_as_text() {
    let mut script = session_script(r#"{"sessionId":"native-1","isStreaming":false}"#, false);
    let tree = |leaf| rewind_tree(leaf).replace(r#""target""#, r#""target\n\n@notes.txt @\"my report.pdf\"\n\nPlan context""#);
    script.push_str(&reply("get_tree", &tree(json!("e1"))));
    script.push_str(&reply("navigate_tree", r#"{"cancelled":false}"#));
    script.push_str(&reply("get_tree", &tree(Value::Null)));
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let sink = Arc::new(WatchSink::default());
    let config = SessionConfig { session_id: "app-1".into(), cwd: dir.path().to_owned(), ..Default::default() };
    let session = adapter(dir.path(), &fake).start(config, sink.clone()).await.unwrap();
    let writer = DomWriter::new(&sink.inner);
    let root = sink.inner.dom().root().unwrap().id;
    let turn = writer.insert(root, ElementKind::Turn, [] as [(&str, &str); 0], "").unwrap();
    let target = writer.insert(turn, ElementKind::Message, [
        (attr::ROLE, "user"),
        (attr::EDITOR_FILES, r#"{"mentions":[],"images":{},"files":["notes.txt","my report.pdf"]}"#),
        (attr::PROMPT_CONTEXT, r#"["Plan context"]"#),
    ], "target").unwrap();
    let source = sink.inner.dom();
    let binding = RewindBinding { session_id: "app-1".into(), operation_id: "fixture".into(), target };
    let outcome = session.rewind_in_place(&binding, &source, 0, "target", &|_| Ok(())).await;
    assert!(matches!(outcome, RewindOutcome::Confirmed(receipt) if receipt.editor_text == "target"));
    session.shutdown().await.unwrap();
}

#[tokio::test]
async fn omp_reopen_checks_that_the_saved_rewind_reaches_the_expected_leaf() {
    for (initial_leaf, restored_leaf, verified) in [
        (json!("e1"), Some(Value::Null), true),
        (json!("e1"), Some(json!("different-leaf")), false),
        (Value::Null, None, true),
    ] {
        let mut script = session_script(r#"{"sessionId":"native-1","isStreaming":false}"#, false);
        script.push_str(&reply("get_tree", &rewind_tree(initial_leaf)));
        let should_navigate = restored_leaf.is_some();
        if let Some(leaf) = restored_leaf {
            script.push_str(&reply("navigate_tree", r#"{"cancelled":false}"#));
            script.push_str(&reply("get_tree", &rewind_tree(leaf)));
        }
        let dir = tempfile::tempdir().unwrap();
        let fake = FakeProcess::install(dir.path(), &script).unwrap();
        let sink = Arc::new(WatchSink::default());
        let writer = DomWriter::new(&sink.inner);
        let cfg = SessionConfig { session_id: "app-1".into(), node: "owner".into(), cwd: dir.path().to_owned(), ..Default::default() };
        let attrs: Vec<(&str, omgui_core::Value)> = vec![
            (attr::ID, "app-1".into()), (attr::HARNESS, "omp".into()), (attr::NODE, "owner".into()),
            (attr::CREATED, 1_i64.into()), (attr::SCHEMA, 1_i64.into()),
            ("x-rewind-entry", "e1".into()), ("x-omp-session-file", "native.jsonl".into()),
        ];
        writer.insert(NodeId::DOCUMENT, ElementKind::Session, attrs, "").unwrap();
        let dom = sink.inner.dom();
        match adapter(dir.path(), &fake).resume(cfg, &dom, sink.clone()).await {
            Ok(session) if verified => session.shutdown().await.unwrap(),
            Err(error) if !verified => assert_eq!(error.code, Errc::Protocol),
            _ => panic!("unexpected reopen result for verified={verified}"),
        }
        assert_eq!(fake.received().iter().any(|frame| frame["type"] == "navigate_tree" && frame["entryId"] == "e1"), should_navigate);
        assert!(!fake.received().iter().any(|frame| frame["type"] == "prompt"), "reopening never prompts");
        if verified {
            sink.inner.with_dom(|dom| assert_eq!(dom.root().unwrap().str_attr(attr::NATIVE_ID), Some("native-1")));
        }
    }
}

#[tokio::test]
async fn startup_errors_name_the_stage_and_hide_omp_output() {
    let rejected = {
        let mut script = handshake_v2();
        for command in ["set_event_filter", "set_subagent_subscription", "set_ask_dialog"] {
            script.push_str(&reply(command, "{}"));
        }
        script.push_str(&failure("get_state", "private-startup-value"));
        script
    };
    let cases = [
        ("spawn", String::new(), Errc::NotFound, true),
        ("ready", "stderr private-startup-value\nexit 3\n".to_owned(), Errc::Closed, false),
        ("get_state", rejected, Errc::Rejected, false),
    ];
    for (stage, script, code, missing) in cases {
        let dir = tempfile::tempdir().unwrap();
        let fake = FakeProcess::install(dir.path(), &script).unwrap();
        let mut config = SessionConfig { session_id: "app-1".into(), cwd: dir.path().to_owned(), ..Default::default() };
        if missing {
            config.executable = Some(dir.path().join("no-such-omp"));
        }
        let error = adapter(dir.path(), &fake).start(config, Arc::new(WatchSink::default())).await.err().unwrap();
        assert_eq!(error.code, code, "{stage}");
        assert!(error.msg.contains(stage), "{stage}: {error}");
        assert!(!error.msg.contains("private-startup-value"), "{stage}: {error}");
    }
}

#[tokio::test]
async fn dormant_omp_rewind_checks_the_native_identity_and_only_navigates_the_requested_target() {
    for actual_id in ["native-1", "wrong-session"] {
        let matches = actual_id == "native-1";
        let state = json!({"sessionId":actual_id, "sessionFile":"native.jsonl", "isStreaming":false});
        let mut script = session_script(&state.to_string(), false);
        if matches {
            script.push_str(&reply("get_tree", &rewind_tree(json!("e1"))));
            script.push_str(&reply("navigate_tree", r#"{"cancelled":false}"#));
            script.push_str(&reply("get_tree", &rewind_tree(Value::Null)));
        }
        let dir = tempfile::tempdir().unwrap();
        let fake = FakeProcess::install(dir.path(), &script).unwrap();
        let sink = Arc::new(WatchSink::default());
        let writer = DomWriter::new(&sink.inner);
        let config = SessionConfig { session_id: "app-1".into(), node: "owner".into(), cwd: dir.path().to_owned(), ..Default::default() };
        let attrs: Vec<(&str, omgui_core::Value)> = vec![
            (attr::ID, "app-1".into()), (attr::HARNESS, "omp".into()), (attr::NODE, "owner".into()),
            (attr::CREATED, 1_i64.into()), (attr::SCHEMA, 1_i64.into()), (attr::NATIVE_ID, "native-1".into()),
            ("x-rewind-entry", "prior-rewind-entry".into()), ("x-omp-session-file", "native.jsonl".into()),
        ];
        let root = writer.insert(NodeId::DOCUMENT, ElementKind::Session, attrs, "").unwrap();
        let turn = writer.insert(root, ElementKind::Turn, [] as [(&str, &str); 0], "").unwrap();
        let target = writer.insert(turn, ElementKind::Message, [(attr::ROLE, "user"), ("x-omp-entry", "e1")], "target").unwrap();
        let source = sink.inner.dom();
        let reopened = adapter(dir.path(), &fake).resume_for_rewind(config, &source, sink.clone()).await;
        if matches {
            let reopened = reopened.expect("the native session matches the journal");
            assert!(!fake.received().iter().any(|frame| frame["type"] == "navigate_tree"));
            let binding = RewindBinding { session_id: "app-1".into(), operation_id: "dormant".into(), target };
            let record = |_: &RewindReceipt| Ok(());
            let outcome = reopened.rewind_in_place(&binding, &source, 0, "target", &record).await;
            assert!(matches!(outcome, RewindOutcome::Confirmed(receipt) if receipt.binding == binding));
            reopened.shutdown().await.unwrap();
        } else {
            let error = reopened.err().expect("a different native session must fail before rewinding");
            assert_eq!(error.code, Errc::Conflict);
            assert_eq!(sink.inner.dom().seq(), source.seq());
        }
        let received = fake.received();
        let navigated: Vec<_> = received.iter().filter(|frame| frame["type"] == "navigate_tree")
            .map(|frame| frame["entryId"].as_str().unwrap()).collect();
        assert_eq!(navigated, if matches { vec!["e1"] } else { Vec::new() });
    }
}

#[tokio::test]
async fn a_session_streams_asks_and_settles_against_a_fake_omp() {
    let mut script = session_script(r#"{"sessionId":"native-1","sessionFile":"/tmp/native-1.jsonl","isStreaming":false}"#, false);
    script.push_str(&reply("prompt", r#"{"agentInvoked":true}"#));
    let update = |event: &str| format!("> {{\"type\":\"message_update\",\"messageId\":\"m1\",\"message\":{{\"role\":\"assistant\"}},\"assistantMessageEvent\":{event}}}\n");
    script.push_str("> {\"type\":\"agent_start\"}\n");
    script.push_str(&update(r#"{"type":"text_start","contentIndex":0}"#));
    script.push_str(&update(r#"{"type":"text_delta","contentIndex":0,"delta":"Working"}"#));
    script.push_str("> {\"type\":\"tool_execution_start\",\"toolCallId\":\"call-1\",\"toolName\":\"read\",\"args\":{\"path\":\"a.rs\"}}\n");
    script.push_str("> {\"type\":\"tool_execution_end\",\"toolCallId\":\"call-1\",\"toolName\":\"read\",\"result\":\"file text\"}\n");
    script.push_str("> {\"type\":\"extension_ui_request\",\"id\":\"approval\",\"method\":\"confirm\",\"title\":\"Run?\",\"message\":\"write files\",\"timeout\":1000}\n< extension_ui_response\n");
    script.push_str(&update(r#"{"type":"text_end","contentIndex":0,"content":"Working"}"#));
    script.push_str("> {\"type\":\"prompt_result\",\"status\":\"completed\",\"agentInvoked\":true}\n");
    script.push_str("< prompt rename\n> {\"type\":\"response\",\"id\":\"{{rename}}\",\"command\":\"prompt\",\"success\":true,\"data\":{\"agentInvoked\":false}}\n");
    script.push_str("> {\"type\":\"session_info_update\",\"title\":\"Read a file\",\"sessionId\":\"native-1\"}\n");
    script.push_str("> {\"type\":\"command_output\",\"text\":\"Session renamed to Read a file.\"}\n");
    script.push_str("> {\"type\":\"thinking_level_changed\",\"thinkingLevel\":\"low\"}\n");
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let sink = Arc::new(WatchSink::default());
    let start = SessionConfig { session_id: "app-1".into(), cwd: dir.path().to_owned(), context: Some("Digest".into()), instructions: Some("Role".into()), ..Default::default() };
    let session = adapter(dir.path(), &fake).start(start, sink.clone()).await.unwrap();
    assert!(!session.supports_live_voice());
    assert!(matches!(session.audio_request(AudioCommand::StartLive), Err(error) if error.code == Errc::Unsupported));
    let editor_files = DraftAttachments { files: vec!["a.rs".into(), "my notes.txt".into()], ..Default::default() };
    session.send(Prompt { text: "Please read".into(), by: "owner".into(), editor_files: editor_files.clone(), context: vec![omgui_contracts::harness::ContextBlock::Note("Review context".into())], ..Default::default() }).await.unwrap();
    let waiting = |dom: &Dom| dom.iter().find(|n| n.kind == ElementKind::Decision).map(|n| n.id);
    sink.until("the approval", |dom| waiting(dom).is_some()).await;
    assert_eq!(session.state(), SessionState::Waiting);
    let decision = sink.inner.with_dom(waiting).unwrap();
    sink.inner.with_dom(|dom| {
        let card = dom.get(decision).unwrap();
        assert_eq!(card.int_attr(attr::TIMEOUT_MS), Some(1000));
        assert!(card.attr(attr::DEFAULT).is_none(), "OMP confirm has no provider-selected timeout answer");
    });
    session.answer(decision, Answer { values: vec!["allow_once".into()], by: "owner".into(), reason: None }).await.unwrap();
    tokio::time::timeout(Duration::from_secs(20), session.wait_idle()).await.unwrap().unwrap();
    sink.until("the effort", |dom| dom.root().and_then(|r| r.str_attr(attr::EFFORT)) == Some("low")).await;
    let dom = sink.inner.dom();
    let root = dom.root().unwrap();
    assert_eq!((root.str_attr(attr::TITLE), root.str_attr(attr::NATIVE_ID)), (Some("Read a file"), Some("native-1")));
    assert!(!dom.iter().any(|n| n.text.contains("Session renamed") || n.text == "/rename"), "the rename stays out of the transcript");
    let user = dom.iter().find(|n| n.is_user_message()).unwrap();
    assert_eq!(user.text, "Please read");
    assert_eq!(omgui_contracts::harness::message_context(user).unwrap()[0].text(), "Review context");
    assert_eq!(DraftAttachments::from_message(user).unwrap(), editor_files);
    assert!(dom.iter().any(|n| n.kind == ElementKind::Message && n.text == "Working"));
    assert!(dom.iter().any(|n| n.kind == ElementKind::Result && n.text == "file text"));
    assert!(dom.iter().any(|n| n.kind == ElementKind::Turn && n.str_attr(attr::STATUS) == Some("done")));
    session.shutdown().await.unwrap();
    let frames = fake.received();
    assert_eq!(frames.iter().find(|frame| frame["id"] == "approval").unwrap()["confirmed"], json!(true));
    let prompts: Vec<_> = frames.iter().filter(|frame| frame["type"] == "prompt").map(|frame| frame["message"].as_str().unwrap()).collect();
    assert_eq!(prompts, ["Please read\n\n@a.rs @\"my notes.txt\"\n\nReview context", "/rename"]);
    let args = fake.args();
    let file = |flag: &str| std::fs::read_to_string(&args[args.iter().position(|arg| arg == flag).unwrap() + 1]).unwrap();
    assert_eq!((&args[..2], file("--config"), file("--append-system-prompt")), (&["--mode".to_owned(), "rpc-ui".to_owned()][..], MEMORY_OFF.to_owned(), "Digest\n\nRole".to_owned()));
}

#[tokio::test]
async fn live_voice_events_stay_ephemeral() {
    let mut script = session_script(r#"{"sessionId":"audio","isStreaming":false}"#, true);
    script.push_str(&reply("live_start", r#"{"voice":"sol"}"#));
    script.push_str(r#"> {"type":"live_phase","phase":"listening"}
> {"type":"live_levels","input":0.5,"output":0.25}
> {"type":"live_transcript","role":"assistant","turn":2,"text":"private live speech","final":true}
> {"type":"live_transcript","role":"future-role","turn":3,"text":"private unknown audio","final":true}
"#);
    script.push_str(&reply("live_mute", r#"{"muted":true}"#));
    script.push_str(r#"> {"type":"live_phase","phase":"muted"}
< live_stop stop
> {"type":"live_end"}
> {"id":"{{stop}}","type":"response","command":"live_stop","success":true}
"#);
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let sink = Arc::new(MemorySink::new());
    let config = SessionConfig { session_id: "audio".into(), cwd: dir.path().to_owned(), ..Default::default() };
    let session = adapter(dir.path(), &fake).start(config, sink.clone()).await.unwrap();
    assert!(session.supports_live_voice());
    let mut events = session.audio_events().unwrap();
    let seen = tokio::time::timeout(Duration::from_secs(5), async {
        let mut seen = Vec::new();
        assert_eq!(session.audio_request(AudioCommand::StartLive).unwrap().await.unwrap(), AudioResponse::LiveStarted { voice: "sol".into() });
        assert_eq!(session.audio_request(AudioCommand::MuteLive(true)).unwrap().await.unwrap(), AudioResponse::LiveMuted { muted: true });
        assert_eq!(session.audio_request(AudioCommand::StopLive).unwrap().await.unwrap(), AudioResponse::LiveStopped);

        loop {
            let event = events.recv().await.unwrap();
            let terminal = matches!(&event, AudioEvent::LiveEnd { .. });
            seen.push(event);
            if terminal { break }
        }
        seen
    }).await.unwrap();
    assert_eq!(seen, [
        AudioEvent::LivePhase { phase: LivePhase::Listening },
        AudioEvent::LiveLevels { input: 0.5, output: 0.25 },
        AudioEvent::LiveTranscript { role: LiveRole::Assistant, turn: 2, text: "private live speech".into(), is_final: true },
        AudioEvent::LivePhase { phase: LivePhase::Muted },
        AudioEvent::LiveEnd { error: None },
    ]);
    session.shutdown().await.unwrap();
    assert!(sink.dom().iter().all(|node| !node.text.contains("private")));
    let frames = fake.received();
    assert!(frames.iter().any(|frame| frame["type"] == "live_mute" && frame["muted"] == true));
    assert!(frames.iter().all(|frame| frame["type"] != "prompt"));
}

#[tokio::test]
async fn shutdown_cancels_only_unfinished_background_agents() {
    let mut script = session_script(r#"{"sessionId":"parent","isStreaming":false}"#, false);
    for (id, status) in [("alpha", "started"), ("beta", "started"), ("beta", "completed")] {
        let event = json!({"type": "subagent_lifecycle", "payload": {"id": id, "agent": "builder", "status": status}});
        script.push_str(&format!("> {event}\n"));
    }
    script.push_str("> {\"type\":\"session_settled\"}\n");
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let sink = Arc::new(WatchSink::default());
    let config = SessionConfig { session_id: "app".into(), cwd: dir.path().to_owned(), ..Default::default() };
    let session = adapter(dir.path(), &fake).start(config, sink.clone()).await.unwrap();
    sink.until("the foreground settles", |dom| dom.iter().any(|node| node.kind == ElementKind::Turn && !node.is_open_turn())).await;
    session.shutdown().await.unwrap();
    let dom = sink.inner.dom();
    for (id, expected) in [("alpha", "cancelled"), ("beta", "done")] {
        let job = dom.iter().find(|node| node.kind == ElementKind::Job && node.str_attr(attr::ID) == Some(id)).unwrap();
        assert_eq!(job.str_attr(attr::STATUS), Some(expected));
    }
}

#[tokio::test]
async fn interrupt_closes_a_turn_that_omp_already_settled() {
    let mut script = session_script(r#"{"sessionId":"native-2","isStreaming":false}"#, false);
    script.push_str(&reply("prompt", r#"{"agentInvoked":true}"#));
    script.push_str("> {\"type\":\"agent_start\"}\n");
    script.push_str(&reply("abort_and_restore_queue", r#"{"steering":[],"followUp":[]}"#));
    script.push_str(&reply("get_state", r#"{"sessionId":"native-2","isStreaming":false}"#));
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let sink = Arc::new(WatchSink::default());
    let config = SessionConfig { session_id: "app-2".into(), cwd: dir.path().to_owned(), ..Default::default() };
    let session = adapter(dir.path(), &fake).start(config, sink.clone()).await.unwrap();
    session.send(Prompt { text: "go".into(), by: "owner".into(), ..Default::default() }).await.unwrap();
    sink.until("the turn opens", |dom| dom.iter().any(|node| node.kind == ElementKind::Turn && node.is_open_turn())).await;
    session.interrupt().await.unwrap();
    let dom = sink.inner.dom();
    let turn = dom.iter().find(|node| node.kind == ElementKind::Turn).expect("a turn");
    assert_eq!((turn.str_attr(attr::STATUS), turn.is_open_turn()), (Some("cancelled"), false));
    assert_eq!(session.state(), SessionState::Idle);
    session.shutdown().await.unwrap();
}

#[tokio::test]
async fn subagent_transcripts_and_messages_use_the_parent_rpc() {
    let mut script = session_script(r#"{"sessionId":"parent","isStreaming":false}"#, false);
    let header = json!({"type":"session","version":3,"id":"child"});
    let message = json!({"type":"message","id":"5de0cb6e","parentId":null,"timestamp":"2026-11-26T04:18:15.732Z","message":{"role":"user","content":[{"type":"text","text":"PINEAPPLE-307"}]}});
    let second = json!({"type":"message","id":"second","parentId":"5de0cb6e","message":{"role":"user","content":[{"type":"text","text":"SECOND"}]}});
    for (agents, entries, next, reset) in [
        (json!([{"id":"alpha","status":"running"}]), json!([header, message]), 100, false),
        (json!([{"id":"alpha","status":"running"}]), json!([second]), 200, false),
        (json!([]), json!([header, message]), 80, true),
    ] {
        script.push_str(&reply("get_subagents", &json!({"subagents":agents}).to_string()));
        script.push_str(&reply("get_subagent_messages", &json!({"nextByte":next,"reset":reset,"entries":entries}).to_string()));
    }
    script.push_str(&reply("steer_subagent", r#"{"success":true}"#));
    script.push_str(&failure("steer_subagent", "Subagent not running: alpha"));
    script.push_str(&failure("steer_subagent", "Subagent refused the message: busy"));
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let config = SessionConfig { session_id: "parent".into(), cwd: dir.path().to_owned(), ..Default::default() };
    let session = adapter(dir.path(), &fake).start(config, Arc::new(MemorySink::new())).await.unwrap();
    let has = |dom: &Dom, text: &str| dom.iter().any(|node| node.kind == ElementKind::Message && node.text == text);
    let first = session.subagent_transcript("alpha").await.unwrap();
    assert!(first.addressable && has(&first.dom, "PINEAPPLE-307"));
    assert!(has(&session.subagent_transcript("alpha").await.unwrap().dom, "SECOND"));
    let reset = session.subagent_transcript("alpha").await.unwrap();
    assert!(!reset.addressable && !has(&reset.dom, "SECOND"));
    session.message_subagent("alpha", "hello".into()).await.unwrap();
    for (code, msg) in [(Errc::Closed, "alpha has finished, so omp no longer accepts messages for it"), (Errc::Rejected, "alpha refused the message: busy")] {
        let error = session.message_subagent("alpha", "again".into()).await.unwrap_err();
        assert_eq!((error.code, error.msg.as_str()), (code, msg));
    }
    assert_eq!(session.message_subagent("alpha", "  ".into()).await.unwrap_err().code, Errc::InvalidArgument);
    session.shutdown().await.unwrap();
    let frames = fake.received();
    let reads: Vec<_> = frames.iter().filter(|frame| frame["type"] == "get_subagent_messages").map(|frame| frame["fromByte"].as_u64().unwrap()).collect();
    assert_eq!(reads, [0, 100, 200]);
    let steer = frames.iter().find(|frame| frame["type"] == "steer_subagent").unwrap();
    assert_eq!((&steer["subagentId"], &steer["message"]), (&json!("alpha"), &json!("hello")));
}

#[tokio::test]
async fn queued_messages_stream_to_the_host_and_can_be_promoted_against_a_fake_omp() {
    let mut script = session_script(r#"{"sessionId":"native-q","isStreaming":false}"#, false);
    script.push_str("> {\"type\":\"queue_update\",\"steering\":[\"steer\"],\"followUp\":[\"next\"]}\n");
    script.push_str(&reply("promote_queued_message", r#"{"promoted":true}"#));
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let (tx, mut rx) = tokio::sync::mpsc::unbounded_channel();
    let config = SessionConfig { session_id: "app-q".into(), cwd: dir.path().to_owned(), session_events: Some(tx), ..Default::default() };
    let session = adapter(dir.path(), &fake).start(config, Arc::new(MemorySink::new())).await.unwrap();
    let update = tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().unwrap();
    assert_eq!(update, SessionEvent::QueueUpdate { steering: vec!["steer".into()], follow_up: vec!["next".into()] });
    assert!(session.promote_queued("next".into()).await.unwrap());
    session.shutdown().await.unwrap();
    assert!(tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().is_none(), "the harness releases the event stream on shutdown");
    assert!(fake.received().iter().any(|frame| frame["type"] == "promote_queued_message" && frame["message"] == "next"));
}

#[tokio::test]
async fn dictation_frames_reach_the_host_and_stop_returns_the_text() {
    let mut script = session_script(r#"{"sessionId":"native-d","isStreaming":false}"#, false);
    script.push_str("< dictation_start ds\n");
    script.push_str("> {\"type\":\"dictation_state\",\"captureId\":\"cap-1\",\"state\":\"starting\"}\n");
    script.push_str("> {\"type\":\"dictation_transcript\",\"captureId\":\"cap-1\",\"text\":\"hello there\"}\n");
    script.push_str("> {\"type\":\"dictation_end\",\"captureId\":\"cap-1\",\"text\":\"hello there\"}\n");
    script.push_str("> {\"type\":\"response\",\"id\":\"{{ds}}\",\"command\":\"dictation_start\",\"success\":true,\"data\":{}}\n");
    script.push_str("< dictation_stop stop\n");
    script.push_str("> {\"type\":\"response\",\"id\":\"{{stop}}\",\"command\":\"dictation_stop\",\"success\":true,\"data\":{\"text\":\"hello there\"}}\n");
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let (tx, mut rx) = tokio::sync::mpsc::unbounded_channel();
    let config = SessionConfig { session_id: "app-d".into(), cwd: dir.path().to_owned(), session_events: Some(tx), ..Default::default() };
    let session = adapter(dir.path(), &fake).start(config, Arc::new(MemorySink::new())).await.unwrap();
    session.dictation_start("cap-1".into()).await.unwrap();
    let state = tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().unwrap();
    assert_eq!(state, SessionEvent::DictationState { capture_id: "cap-1".into(), state: "starting".into() });
    let transcript = tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().unwrap();
    assert_eq!(transcript, SessionEvent::DictationTranscript { capture_id: "cap-1".into(), text: "hello there".into() });
    let end = tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().unwrap();
    assert_eq!(end, SessionEvent::DictationEnd { capture_id: "cap-1".into(), text: "hello there".into(), error: None });
    assert_eq!(session.dictation_stop().await.unwrap(), "hello there");
    session.shutdown().await.unwrap();
    let frames = fake.received();
    assert!(frames.iter().any(|frame| frame["type"] == "dictation_start" && frame["captureId"] == "cap-1"));
    assert!(frames.iter().any(|frame| frame["type"] == "dictation_stop"));
}

#[tokio::test]
async fn side_questions_stream_records_and_deltas_against_a_fake_omp() {
    let started = r#"{"id":"r1","leafId":null,"question":"why","answer":"","status":"running","updatedAt":1}"#;
    let done = r#"{"id":"r1","leafId":null,"question":"why","answer":"Two ","status":"complete","updatedAt":3}"#;
    let mut script = session_script(r#"{"sessionId":"native-btw","isStreaming":false}"#, false);
    script.push_str("< btw btw\n");
    script.push_str(&format!("> {{\"type\":\"btw_record\",\"record\":{started}}}\n"));
    script.push_str(&format!("> {{\"type\":\"response\",\"id\":\"{{{{btw}}}}\",\"command\":\"btw\",\"success\":true,\"data\":{{\"record\":{started}}}}}\n"));
    script.push_str("> {\"type\":\"btw_delta\",\"recordId\":\"r1\",\"delta\":\"Two \"}\n");
    script.push_str(&format!("> {{\"type\":\"btw_record\",\"record\":{done}}}\n"));
    script.push_str("> {\"type\":\"notice\",\"level\":\"error\",\"source\":\"btw-history\",\"message\":\"side question answer was lost\"}\n");
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let (tx, mut rx) = tokio::sync::mpsc::unbounded_channel();
    let config = SessionConfig { session_id: "app-btw".into(), cwd: dir.path().to_owned(), session_events: Some(tx), ..Default::default() };
    let sink = Arc::new(MemorySink::new());
    let session = adapter(dir.path(), &fake).start(config, sink.clone()).await.unwrap();
    let asked = session.btw("why".into(), None).await.unwrap();
    assert_eq!(asked, BtwRecord { id: "r1".into(), question: "why".into(), status: "running".into(), updated_at: 1.0, ..BtwRecord::default() });
    let first = tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().unwrap();
    assert_eq!(first, SessionEvent::BtwRecord(asked.clone()));
    let second = tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().unwrap();
    assert_eq!(second, SessionEvent::BtwDelta { record_id: "r1".into(), delta: "Two ".into() });
    let third = tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().unwrap();
    assert_eq!(third, SessionEvent::BtwRecord(BtwRecord { answer: "Two ".into(), status: "complete".into(), updated_at: 3.0, ..asked.clone() }));
    let fourth = tokio::time::timeout(Duration::from_secs(20), rx.recv()).await.unwrap().unwrap();
    assert_eq!(fourth, SessionEvent::Notice("side question answer was lost".into()));
    assert!(!sink.dom().iter().any(|node| node.text.contains("answer was lost")), "the notice stays out of the transcript");
    session.shutdown().await.unwrap();
    assert!(fake.received().iter().any(|frame| frame["type"] == "btw" && frame["question"] == "why"));
}

#[derive(Default)]
struct Opener(Mutex<Vec<String>>);

impl UrlOpener for Opener {
    fn open_url(&self, url: &str) -> omgui_util::error::Result<()> {
        self.0.lock().unwrap().push(url.to_owned());
        Ok(())
    }
}

#[tokio::test]
async fn the_service_logs_in_lists_models_logs_out_and_dismisses_stray_dialogs() {
    let mut script = handshake_v2();
    script.push_str("< login login\n");
    script.push_str("> {\"type\":\"extension_ui_request\",\"id\":\"u1\",\"method\":\"open_url\",\"url\":\"https://auth.example/authorize\",\"launchUrl\":\"http://127.0.0.1:9/l\"}\n");
    script.push_str("> {\"type\":\"extension_ui_request\",\"id\":\"u2\",\"method\":\"input\",\"title\":\"Paste the callback URL\"}\n< extension_ui_response\n");
    script.push_str("> {\"type\":\"response\",\"id\":\"{{login}}\",\"command\":\"login\",\"success\":true}\n");
    script.push_str("< get_available_models gm\n> {\"type\":\"extension_ui_request\",\"id\":\"d1\",\"method\":\"confirm\",\"title\":\"Trust?\"}\n< extension_ui_response\n");
    script.push_str("> {\"type\":\"response\",\"id\":\"{{gm}}\",\"command\":\"get_available_models\",\"success\":true,\"data\":{\"models\":[{\"id\":\"m1\",\"name\":\"M One\",\"provider\":\"gw\"}]}}\n");
    let accounts = r#"{"accounts":[{"credentialId":7,"provider":"anthropic","label":"me@example.com","detail":"Claude Max","type":"oauth","active":true}]}"#;
    script.push_str(&reply("get_logout_accounts", accounts));
    script.push_str(&reply("logout", r#"{"remainingSource":"ANTHROPIC_API_KEY"}"#));
    script.push_str(&reply("logout", "{}"));
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let launch = OmpLaunch { executable: fake.executable().to_owned().into(), ..OmpLaunch::default() };
    let service = Arc::new(OmpService::new(launch.clone()));
    let opener = Arc::new(Opener::default());
    let account = OmpAccount { rpc: service.clone(), opener: opener.clone(), launch };
    let provider = LoginProvider { id: "anthropic".into(), name: "Anthropic".into(), available: true, authenticated: false };
    let (control_tx, control_rx) = tokio::sync::mpsc::channel(16);
    let (state_tx, mut state_rx) = tokio::sync::mpsc::channel(16);
    let answer = async {
        let mut updates = Vec::new();
        while let Some(update) = state_rx.recv().await {
            if matches!(update, LoginUpdate::Prompt { .. }) {
                control_tx.send(LoginControl::SubmitInput("http://127.0.0.1:9/cb?code=1".into())).await.unwrap();
            }
            updates.push(update);
        }
        updates
    };
    let (_, updates) = tokio::join!(account.login_provider(provider).unwrap().run(control_rx, state_tx), answer);
    assert_eq!(updates.last(), Some(&LoginUpdate::Succeeded { account: None }));
    assert_eq!(*opener.0.lock().unwrap(), ["https://auth.example/authorize"]);
    assert_eq!(service.get_available_models().await.unwrap()[0].id, "m1");
    let account = |credential_id, label: &str| LogoutAccount { credential_id, provider: "anthropic".into(), label: label.into(), detail: "Claude Max".into(), kind: "oauth".into(), active: true };
    assert_eq!(service.get_logout_accounts("anthropic").await.unwrap(), [account(7, "me@example.com")]);
    assert_eq!(service.logout("anthropic", 7).await.unwrap().as_deref(), Some("ANTHROPIC_API_KEY"));
    assert_eq!(service.logout("anthropic", 9).await.unwrap(), None);
    let sent = fake.received();
    assert!(sent.iter().any(|f| f["type"] == "extension_ui_response" && f["id"] == "u2" && f["value"] == "http://127.0.0.1:9/cb?code=1"));
    assert!(sent.iter().any(|f| f["type"] == "extension_ui_response" && f["id"] == "d1" && f["cancelled"] == true));
    assert!(sent.iter().any(|f| f["type"] == "logout" && f["credentialId"] == 9));
}

#[test]
fn the_account_edits_the_default_role_without_losing_other_candidates() {
    let dir = tempfile::tempdir().unwrap();
    let program = dir.path().join("omp");
    let body = "#!/bin/sh\nif [ \"$1 $2\" = 'config path' ]; then printf '%s\\n' \"$TEST_AGENT_DIR\"; exit 0; fi\nexit 64\n";
    omgui_util::exec::write_executable(&program, body).unwrap();
    let config = dir.path().join("config.yml");
    std::fs::write(&config, "# keep\nmodelRoles:\n  default: old/model:low,other/model\n").unwrap();
    let launch = OmpLaunch { executable: omgui_util::exec::resolve(&program).into(), cwd: None, env: vec![("TEST_AGENT_DIR".into(), dir.path().as_os_str().into())] };
    let account = OmpAccount { rpc: Arc::new(OmpService::new(launch.clone())), opener: Arc::new(Opener::default()), launch };
    assert_eq!(account.read_model().unwrap(), ModelSettings { model: Some("old/model".into()), effort: Some("low".into()) });
    let after = ModelSettings { model: Some("new/model".into()), effort: Some("high".into()) };
    account.write_model(&after).unwrap();
    assert_eq!(account.read_model().unwrap(), after);
    let text = std::fs::read_to_string(config).unwrap();
    assert!(text.contains("# keep") && text.contains("new/model:high,other/model"));
}

#[tokio::test]
async fn the_validator_runs_omp_in_a_temporary_agent_dir_and_reports_refusals() {
    use omgui_settings::models::files::SettingsValidator;
    let dir = tempfile::tempdir().unwrap();
    let body = "#!/bin/sh\n[ -d \"$PI_CODING_AGENT_DIR\" ] || exit 9\n\
                if grep -q bad config.yml 2>/dev/null; then echo 'bad key' >&2; exit 1; fi\n\
                printf '{\"modelRoles\":{\"value\":{\"smol\":\"openai/gpt\"}}}'\n";
    omgui_util::exec::write_executable(&dir.path().join("omp"), body).unwrap();
    let validator = omgui_harness::omp::account::OmpSettingsValidator::new(omgui_util::exec::resolve(&dir.path().join("omp")).into());
    let roles = |smol: &str| [("modelRoles".to_owned(), json!({"smol": smol}))];
    validator.check_config("modelRoles:\n  smol: openai/gpt\n", &roles("openai/gpt")).await.unwrap();
    assert_eq!(validator.check_config("", &roles("x/y")).await.unwrap_err().code, Errc::Rejected);
    assert!(validator.check_config("bad: 1\n", &roles("openai/gpt")).await.unwrap_err().msg.contains("bad key"));
}

#[tokio::test]
async fn a_launch_missing_some_built_in_tools_retries_with_the_rest_and_never_prompts() {
    let state = r#"{"sessionId":"native-1","isStreaming":false}"#;
    let script = format!("stderr Built-in tool wait is unavailable in this session: wait, todo.\nexit 3\n{}", session_script(state, false));
    let dir = tempfile::tempdir().unwrap();
    let fake = FakeProcess::install(dir.path(), &script).unwrap();
    let config = SessionConfig { session_id: "app-retry".into(), cwd: dir.path().to_owned(), disabled_tools: vec!["web_search".into()], ..Default::default() };
    let error = adapter(dir.path(), &fake).start(config, Arc::new(WatchSink::default())).await.err().unwrap();
    assert_eq!(error.code, Errc::Closed);
    let tools = fake.args().iter().find_map(|arg| arg.strip_prefix("--tools=").map(str::to_owned)).unwrap();
    assert!(tools.split(',').any(|tool| tool == "read"), "{tools}");
    assert!(!tools.split(',').any(|tool| tool == "wait" || tool == "todo"), "{tools}");
    assert!(!fake.received().iter().any(|frame| frame["type"] == "prompt"));
}

#[test]
fn run_details_sparse_snapshot_preserves_real_zeros_and_omits_absent_fields() {
    let old_style = json!({"type": "subagent_progress", "payload": {
        "index": 0,
        "progress": {"id": "sub-a", "agent": "builder", "status": "running",
            "description": "build it", "tokens": 0, "cost": 0.0,
            "requests": 0, "toolCount": 0, "completionPercent": 0},
    }});
    let frames = vec![lifecycle("sub-a", "started", &[]), old_style];
    let (_, dom) = feed(Mapper::new, &frames);
    let (node, d) = details(&dom, "sub-a");
    let raw: Value = serde_json::from_str(node.str_attr(RUN_DETAILS).unwrap()).unwrap();
    assert_eq!(d.index, Some(0), "batch position is real");
    assert_eq!(d.description.as_deref(), Some("build it"));
    assert_eq!(d.requests, Some(0), "reported zero requests stay a zero");
    assert_eq!(d.tool_count, Some(0), "reported zero tool count stays a zero");
    assert_eq!(d.completion_percent, Some(0), "reported zero completion stays a zero");
    assert!(d.task.is_none(), "older payloads omit task instead of faking an empty one");
    assert!(d.assignment.is_none());
    assert!(d.source.is_none());
    assert!(d.model_role.is_none());
    assert!(d.thinking_level.is_none());
    assert!(d.model_route.is_none());
    assert!(d.stage.is_none());
    assert!(d.last_intent.is_none());
    assert!(d.background.is_none(), "detached was never reported");
    assert!(!d.transcript_available.unwrap_or(false), "no session file was reported");
    assert!(d.activity.is_none());
    assert!(d.current_tool.is_none());
    assert!(d.retry.is_none());
    assert!(d.retry_failure.is_none());
    assert!(d.result.is_none());
    assert_eq!(d.pending, Some(false));
    for key in ["modelOverride", "recentTools", "recentOutput"] {
        assert!(raw.get(key).is_none(), "{key} must be omitted when absent");
    }
    let usage: Vec<_> = dom.children_of_kind(node.id, ElementKind::Usage).collect();
    assert_eq!(usage.len(), 1, "a usage child exists for the reported zeros");
    assert_eq!(usage[0].int_attr(attr::TOTAL_TOKENS), Some(0), "zero total tokens is stored, not dropped");
    assert_eq!(usage[0].attr(attr::COST).and_then(|c| c.as_float()), Some(0.0));
}

#[test]
fn run_details_rich_snapshot_maps_status_model_usage_and_activity() {
    let frames = vec![
        lifecycle("sub-a", "started", &[("index", json!(3)), ("parentToolCallId", json!("task-9")), ("sessionFile", json!("sessions/A.jsonl")), ("detached", json!(true))]),
        progress(3, "sub-a", "pending", &[
            ("task", json!("refactor bench")),
            ("assignment", json!("Rewrite the bench harness")),
            ("agentSource", json!("project")),
            ("parentToolCallId", json!("task-9")),
            ("detached", json!(true)),
            ("sessionFile", json!("sessions/A.jsonl")),
        ], &[
            ("description", json!("bench builder")),
            ("agentSource", json!("project")),
            ("lastIntent", json!("tune hyperfine")),
            ("stage", json!("editing cargo-bench")),
            ("completionPercent", json!(42)),
            ("resolvedModel", json!("anthropic/claude-sonnet-4-5:high")),
            ("modelRole", json!("default")),
            ("resolvedThinkingLevel", json!("medium")),
            ("resolvedModelRoute", json!("pool:fallback")),
            ("resolvedModelIsFallback", json!(true)),
            ("advisor", json!(true)),
            ("modelOverride", json!(["a/m1", "b/m2"])),
            ("requests", json!(3)),
            ("toolCount", json!(5)),
            ("tokens", json!(1200)),
            ("contextTokens", json!(900)),
            ("contextWindow", json!(200000)),
            ("cost", json!(0.042)),
            ("durationMs", json!(1500)),
        ]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    let (node, d) = details(&dom, "sub-a");
    assert_eq!(d.index, Some(3));
    assert_eq!(d.task.as_deref(), Some("refactor bench"));
    assert_eq!(d.assignment.as_deref(), Some("Rewrite the bench harness"));
    assert_eq!(d.source.as_deref(), Some("project"));
    assert_eq!(d.description.as_deref(), Some("bench builder"));
    assert_eq!(d.last_intent.as_deref(), Some("tune hyperfine"));
    assert_eq!(d.stage.as_deref(), Some("editing cargo-bench"));
    assert_eq!(d.completion_percent, Some(42));
    assert_eq!(d.model_role.as_deref(), Some("default"));
    assert_eq!(d.thinking_level.as_deref(), Some("medium"));
    assert_eq!(d.model_route.as_deref(), Some("pool:fallback"));
    assert_eq!(d.model_fallback, Some(true));
    assert_eq!(d.advisor, Some(true));
    assert_eq!(d.model_override, ["a/m1", "b/m2"]);
    assert_eq!(d.background, Some(true));
    assert_eq!(d.transcript_available, Some(true));
    assert_eq!(d.requests, Some(3));
    assert_eq!(d.tool_count, Some(5));
    assert_eq!(d.pending, Some(true));
    assert_eq!(node.str_attr(attr::MODEL), Some("anthropic/claude-sonnet-4-5:high"));
    assert_eq!(node.int_attr(attr::CONTEXT_TOKENS), Some(900));
    assert_eq!(node.int_attr(attr::CONTEXT_WINDOW), Some(200000));
    let usage: Vec<_> = dom.children_of_kind(node.id, ElementKind::Usage).collect();
    assert_eq!(usage.len(), 1);
    assert_eq!(usage[0].int_attr(attr::TOTAL_TOKENS), Some(1200));
    assert_eq!(usage[0].attr(attr::COST).and_then(|c| c.as_float()), Some(0.042));
    assert_eq!(usage[0].int_attr(attr::DURATION_MS), Some(1500));
    let raw = node.str_attr(RUN_DETAILS).unwrap();
    assert!(!raw.contains("sessions/A.jsonl"), "session file path never enters the snapshot");
}

#[test]
fn run_details_unchanged_and_duration_only_ticks_add_no_journal_entries() {
    let tick = |duration: i64, tokens: i64| progress(0, "sub-a", "running", &[], &[
        ("requests", json!(0)), ("tokens", json!(tokens)), ("cost", json!(0.042)), ("durationMs", json!(duration)),
    ]);
    let mut frames = vec![lifecycle("sub-a", "started", &[]), tick(1000, 1200)];
    let (_, dom) = feed(Mapper::new, &frames);
    let base = dom.seq();
    let nodes = dom.iter().count();
    let usage = |dom: &Dom| {
        let job = job(dom, "sub-a");
        let mut rows = dom.children_of_kind(job.id, ElementKind::Usage);
        let row = rows.next().expect("usage row");
        assert!(rows.next().is_none());
        (row.int_attr(attr::DURATION_MS), row.int_attr(attr::TOTAL_TOKENS))
    };
    assert_eq!(usage(&dom), (Some(1000), Some(1200)));
    frames.push(tick(1000, 1200)); // identical tick
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.seq(), base, "identical tick journals nothing");
    assert_eq!(dom.iter().count(), nodes);
    assert_eq!(usage(&dom), (Some(1000), Some(1200)));
    frames.push(tick(2000, 1200)); // duration-only heartbeat
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.seq(), base, "duration-only heartbeat journals nothing");
    assert_eq!(usage(&dom), (Some(1000), Some(1200)));
    frames.push(tick(3000, 5000)); // a real change publishes the latest duration with it
    let (_, dom) = feed(Mapper::new, &frames);
    assert!(dom.seq() > base, "a changed tick journals");
    assert_eq!(dom.iter().count(), nodes, "updates happen in place, no new nodes");
    assert_eq!(usage(&dom), (Some(3000), Some(5000)));
}

#[test]
fn run_details_tool_starts_and_clears_with_a_bounded_preview() {
    let big = "x".repeat(10_000);
    let mut frames = vec![lifecycle("sub-a", "started", &[])];
    frames.push(progress(0, "sub-a", "running", &[], &[
        ("streaming", json!({"kind": "call", "tool": "grep", "args": "TODO", "argsKey": "pattern", "intent": "find TODO"})),
    ]));
    let (_, dom) = feed(Mapper::new, &frames);
    let (_, d) = details(&dom, "sub-a");
    assert_eq!(d.activity, Some(Activity::WritingCall), "writing a call is its own activity");
    let writing = d.current_tool.expect("tool being written");
    assert_eq!(writing.name, "grep");
    assert_eq!(writing.started_ms, None);
    frames.push(progress(0, "sub-a", "running", &[], &[
        ("currentTool", json!("grep")),
        ("currentToolIntent", json!("find TODO")),
        ("currentToolStartMs", json!(1234)),
        ("currentToolArgs", json!(big)),
        ("currentToolArgsKey", json!("pattern")),
    ]));
    let (_, dom) = feed(Mapper::new, &frames);
    let (node, d) = details(&dom, "sub-a");
    assert_eq!(d.activity, Some(Activity::RunningTool));
    let tool = d.current_tool.as_ref().expect("current tool");
    assert_eq!(tool.name, "grep");
    assert_eq!(tool.intent.as_deref(), Some("find TODO"));
    assert_eq!(tool.started_ms, Some(1234));
    let preview = tool.preview.as_deref().expect("bounded preview");
    assert!(preview.len() < big.len(), "argument preview is bounded, not a raw copy");
    assert_eq!(node.str_attr(attr::CURRENT_TOOL), Some("grep"));
    frames.push(progress(0, "sub-a", "running", &[], &[
        ("streaming", json!({"kind": "text"})),
    ]));
    let (_, dom) = feed(Mapper::new, &frames);
    let (node, d) = details(&dom, "sub-a");
    assert_eq!(d.activity, Some(Activity::WritingResponse));
    assert!(d.current_tool.is_none(), "tool clears when the run moves on");
    assert_eq!(node.str_attr(attr::CURRENT_TOOL), None);
}

#[test]
fn run_details_retry_backoff_and_failure_are_reported_then_cleared() {
    let mut frames = vec![lifecycle("sub-a", "started", &[])];
    frames.push(progress(0, "sub-a", "running", &[], &[
        ("retryState", json!({"attempt": 2, "maxAttempts": 3, "delayMs": 2000, "errorMessage": "503 rate limited", "startedAtMs": 99000})),
    ]));
    let (_, dom) = feed(Mapper::new, &frames);
    let (_, d) = details(&dom, "sub-a");
    assert_eq!(d.activity, Some(Activity::Retrying));
    let retry = d.retry.unwrap();
    assert_eq!(retry.attempt, Some(2));
    assert_eq!(retry.max_attempts, Some(3));
    assert_eq!(retry.delay_ms, Some(2000));
    assert_eq!(retry.reason.as_deref(), Some("503 rate limited"));
    assert!(d.retry_failure.is_none());
    frames.push(progress(0, "sub-a", "running", &[], &[
        ("streaming", json!({"kind": "text"})),
    ]));
    let (_, dom) = feed(Mapper::new, &frames);
    let (_, d) = details(&dom, "sub-a");
    assert_eq!(d.activity, Some(Activity::WritingResponse), "backoff clears when the retry resolves");
    assert!(d.retry.is_none(), "transient retry state does not linger");
    frames.push(progress(0, "sub-a", "failed", &[], &[
        ("retryFailure", json!({"attempt": 3, "errorMessage": "exhausted"})),
    ]));
    let (_, dom) = feed(Mapper::new, &frames);
    let (_, d) = details(&dom, "sub-a");
    let failure = d.retry_failure.as_ref().expect("retry failure");
    assert_eq!(failure.attempt, Some(3));
    assert_eq!(failure.reason.as_deref(), Some("exhausted"));
}

#[test]
fn run_details_terminal_lifecycles_close_the_card_and_clear_transient_activity() {
    let start = || vec![
        lifecycle("sub-a", "started", &[]),
        progress(0, "sub-a", "running", &[], &[
            ("currentTool", json!("grep")),
            ("tokens", json!(500)),
            ("retryState", json!({"attempt": 1, "maxAttempts": 2, "delayMs": 500, "errorMessage": "429"})),
        ]),
    ];
    for (end, expected) in [("completed", "done"), ("failed", "error"), ("aborted", "cancelled")] {
        let mut frames = start();
        frames.push(lifecycle("sub-a", end, &[]));
        let (_, dom) = feed(Mapper::new, &frames);
        let (node, d) = details(&dom, "sub-a");
        assert_eq!(node.str_attr(attr::STATUS), Some(expected), "{end}");
        assert!(node.int_attr(attr::ENDED).is_some(), "{end}: terminal cards are stamped");
        assert!(d.activity.is_none(), "{end}: transient activity clears on the terminal transition");
        assert!(d.current_tool.is_none(), "{end}: current tool clears on the terminal transition");
        assert!(d.retry.is_none(), "{end}: retry state clears on the terminal transition");
        assert!(d.pending != Some(true), "{end}: a closed card is never pending");
        frames.push(progress(0, "sub-a", end, &[], &[("tokens", json!(999))]));
        let (_, dom) = feed(Mapper::new, &frames);
        let (node, d) = details(&dom, "sub-a");
        assert_eq!(node.str_attr(attr::STATUS), Some(expected), "{end}: terminal totals do not revive the card");
        assert!(d.activity.is_none() && d.current_tool.is_none() && d.retry.is_none(), "{end}: terminal progress re-introduces no transients");
        let usage: Vec<_> = dom.children_of_kind(node.id, ElementKind::Usage).collect();
        assert_eq!(usage[0].int_attr(attr::TOTAL_TOKENS), Some(999), "{end}: final totals land on the closed card");
        assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 1, "{end}: one card");
    }
}

#[test]
fn run_details_concurrent_runs_share_the_parent_call_and_keep_distinct_index() {
    let frames = vec![
        json!({"type": "tool_execution_start", "toolCallId": "task-1", "toolName": "task", "args": {"items": [{"id": "sub-a"}, {"id": "sub-b"}]}}),
        lifecycle("sub-a", "started", &[("index", json!(0)), ("parentToolCallId", json!("task-1"))]),
        lifecycle("sub-b", "started", &[("index", json!(1)), ("parentToolCallId", json!("task-1"))]),
        progress(0, "sub-a", "running", &[("parentToolCallId", json!("task-1"))], &[("description", json!("left")), ("tokens", json!(100))]),
        progress(1, "sub-b", "running", &[("parentToolCallId", json!("task-1"))], &[("description", json!("right")), ("tokens", json!(200))]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    let call = dom.iter().find(|n| n.kind == ElementKind::Call && n.str_attr(attr::CALL_ID) == Some("task-1")).expect("parent call");
    let (ja, a) = details(&dom, "sub-a");
    let (jb, b) = details(&dom, "sub-b");
    assert_eq!(ja.attr(attr::CALL), Some(&call.id.into()));
    assert_eq!(jb.attr(attr::CALL), Some(&call.id.into()));
    assert_eq!(a.index, Some(0));
    assert_eq!(b.index, Some(1));
    assert_eq!(a.description.as_deref(), Some("left"));
    assert_eq!(b.description.as_deref(), Some("right"));
    let ua: Vec<_> = dom.children_of_kind(ja.id, ElementKind::Usage).collect();
    let ub: Vec<_> = dom.children_of_kind(jb.id, ElementKind::Usage).collect();
    assert_eq!(ua[0].int_attr(attr::TOTAL_TOKENS), Some(100));
    assert_eq!(ub[0].int_attr(attr::TOTAL_TOKENS), Some(200));
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 2);
}

#[test]
fn run_details_a_restarted_id_with_a_new_owner_blocks_late_progress_and_old_results() {
    fn card<'a>(dom: &'a Dom, status: &str) -> &'a Node {
        dom.iter().find(|n| n.kind == ElementKind::Job && n.str_attr(attr::ID) == Some("sub-a") && n.str_attr(attr::STATUS) == Some(status)).unwrap()
    }
    let mut frames = vec![
        json!({"type":"tool_execution_start","toolCallId":"t1","toolName":"task"}),
        lifecycle("sub-a", "started", &[("sessionFile", json!("sessions/A.jsonl")), ("parentToolCallId", json!("t1"))]),
        progress(0, "sub-a", "running", &[("sessionFile", json!("sessions/A.jsonl")), ("parentToolCallId", json!("t1"))], &[("tokens", json!(100))]),
        lifecycle("sub-a", "completed", &[("sessionFile", json!("sessions/A.jsonl")), ("parentToolCallId", json!("t1"))]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 1);
    assert!(card(&dom, "done").int_attr(attr::ENDED).is_some());
    frames.push(json!({"type":"tool_execution_start","toolCallId":"t2","toolName":"task"}));
    frames.push(lifecycle("sub-a", "started", &[("sessionFile", json!("sessions/B.jsonl")), ("parentToolCallId", json!("t2"))]));
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 2, "a restart opens a second card");
    let restarted = card(&dom, "running").clone();
    frames.extend([
        progress(0, "sub-a", "running", &[("sessionFile", json!("sessions/A.jsonl")), ("parentToolCallId", json!("t1"))], &[("tokens", json!(999)), ("description", json!("old run"))]),
        lifecycle("sub-a", "completed", &[("sessionFile", json!("sessions/A.jsonl")), ("parentToolCallId", json!("t1"))]),
        json!({"type":"tool_execution_end","toolCallId":"t1","result":{
            "content":[{"type":"text","text":"Old run finished"}],
            "details":{"projectAgentsDir":null,"totalDurationMs":1000,"results":[
                {"id":"sub-a","index":0,"agent":"builder","agentSource":"bundled","task":"old task","exitCode":0,"output":"Old run finished","stderr":"","truncated":false,"durationMs":1000,"tokens":777,"requests":1}
            ]}
        }}),
    ]);
    let (_, dom) = feed(Mapper::new, &frames);
    let newer = card(&dom, "running");
    assert_eq!(newer.id, restarted.id);
    assert_eq!(RunDetails::from_job(newer).and_then(|d| d.description), RunDetails::from_job(&restarted).and_then(|d| d.description));
    assert!(RunDetails::from_job(newer).and_then(|d| d.result).is_none());
    assert_eq!(dom.children_of_kind(newer.id, ElementKind::Usage).count(), 0);
    frames.push(progress(0, "sub-a", "running", &[("sessionFile", json!("sessions/B.jsonl")), ("parentToolCallId", json!("t2"))], &[("tokens", json!(50)), ("description", json!("new run"))]));
    let (_, dom) = feed(Mapper::new, &frames);
    let restarted = card(&dom, "running");
    let raw = restarted.str_attr(RUN_DETAILS).expect("new run snapshot");
    let d: RunDetails = serde_json::from_str(raw).unwrap();
    assert_eq!(d.description.as_deref(), Some("new run"));
    let usage: Vec<_> = dom.children_of_kind(restarted.id, ElementKind::Usage).collect();
    assert_eq!(usage[0].int_attr(attr::TOTAL_TOKENS), Some(50));
    assert_eq!(card(&dom, "done").str_attr(attr::STATUS), Some("done"), "the original card keeps its terminal lifecycle");
}

#[test]
fn run_details_matched_final_result_enriches_a_terminated_run_without_changing_lifecycle() {
    let frames = [
        json!({"type": "tool_execution_start", "toolCallId": "task-1", "toolName": "task"}),
        lifecycle("sub-a", "started", &[("parentToolCallId", json!("task-1")), ("sessionFile", json!("sessions/A.jsonl"))]),
        progress(0, "sub-a", "running", &[("parentToolCallId", json!("task-1")), ("sessionFile", json!("sessions/A.jsonl"))], &[
            ("resolvedModel", json!("anthropic/claude-sonnet-4-5:high")),
            ("tokens", json!(500)),
            ("contextTokens", json!(400)),
            ("contextWindow", json!(200000)),
        ]),
        lifecycle("sub-a", "completed", &[("parentToolCallId", json!("task-1")), ("sessionFile", json!("sessions/A.jsonl"))]),
    ];
    let (mut mapper, sink) = feed_into(Mapper::new, &frames);
    let before = sink.dom();
    let original = job(&before, "sub-a");
    let result = json!({"type": "tool_execution_end", "toolCallId": "task-1", "result": {
        "content": [{"type":"text","text":"Batch finished"}],
        "details": {
        "projectAgentsDir": "/home/u/.omp/agent/agents",
        "totalDurationMs": 123000,
        "results": [{
            "index": 0, "id": "sub-a", "agent": "builder", "agentSource": "bundled",
            "task": "refactor bench", "exitCode": 0,
            "output": "done ok\n", "stderr": "", "truncated": false,
            "structuredOutput": {"source": "caller", "mode": "strict", "status": "valid", "data":{"secretSchemaField":"example"}},
            "durationMs": 120000, "tokens": 1500, "requests": 4,
            "usage": {"input":1200,"output":300,"cacheRead":0,"cacheWrite":0,"totalTokens":1500,"cost":{"total":0.025}},
            "contextTokens": 800, "contextWindow": 200000,
            "resolvedModel": "anthropic/claude-sonnet-4-5:high",
            "aborted": false, "isolated": true,
            "branchName": "agent/sub-a", "patchPath": "/tmp/omp/patch.diff",
            "outputPath": "/tmp/omp/out.txt",
            "nestedPatches": [{"relativePath":"nested","patch":"private-patch-body"}],
        }],
        "progress": [],
        }
    }});
    mapper.apply(Input::Frame(Incoming::from_json(result)), &DomWriter::new(&sink)).unwrap();
    let dom = sink.dom();
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 1, "enrichment reuses the card");
    let (node, d) = details(&dom, "sub-a");
    assert_eq!(node.str_attr(attr::STATUS), Some("done"), "lifecycle is unchanged");
    assert_eq!(node.id, original.id);
    assert_eq!(node.int_attr(attr::STARTED), original.int_attr(attr::STARTED));
    assert_eq!(node.int_attr(attr::ENDED), original.int_attr(attr::ENDED));
    assert_eq!(node.int_attr(attr::EXIT_CODE), Some(0));
    let usage: Vec<_> = dom.children_of_kind(node.id, ElementKind::Usage).collect();
    assert_eq!(usage[0].int_attr(attr::TOTAL_TOKENS), Some(1500), "final totals merge into the usage child");
    let r = d.result.as_ref().expect("terminal outcome");
    assert_eq!(r.structured_status.as_deref(), Some("valid"));
    assert!(r.output.as_deref().is_some_and(|s| s.contains("done ok")));
    assert_eq!(r.aborted, Some(false));
    assert_eq!(r.truncated, Some(false));
    assert_eq!(r.isolated, Some(true));
    assert_eq!(r.branch_available, Some(true));
    assert_eq!(r.patch_available, Some(true));
    assert_eq!(usage[0].int_attr(attr::INPUT_TOKENS), Some(1200));
    assert_eq!(usage[0].int_attr(attr::OUTPUT_TOKENS), Some(300));
    assert_eq!(usage[0].int_attr(attr::CACHE_READ_TOKENS), Some(0));
    assert_eq!(usage[0].int_attr(attr::CACHE_WRITE_TOKENS), Some(0));
    assert!(d.activity.is_none() && d.current_tool.is_none(), "transients stay cleared on terminal cards");
    let raw = node.str_attr(RUN_DETAILS).unwrap();
    for needle in ["/home/u/", "/tmp/omp/", "patch.diff", "sessions/A.jsonl", "secretSchemaField", "private-patch-body"] {
        assert!(!raw.contains(needle), "{needle} must not leak into the snapshot");
    }
}

#[test]
fn run_details_privacy_keeps_paths_credentials_and_unknown_payloads_out() {
    let secret = "sk-ant-0123456789abcdef";
    let host_path = "/home/test/.omp/agent/sessions/priv/p.jsonl";
    let patch_body = format!("diff --git a/src/lib.rs b/src/lib.rs\n{}\n+let x = {secret};\n", "context line repeated to pad well past any preview cap\n".repeat(1000));
    let frames = vec![
        lifecycle("sub-a", "started", &[("sessionFile", json!(host_path))]),
        progress(0, "sub-a", "running", &[
            ("sessionFile", json!(host_path)),
            ("assignment", json!("fix secrets")),
            ("debugPayload", json!({"rawBody": secret})),
        ], &[
            ("currentTool", json!("apply_patch")),
            ("currentToolIntent", json!("patch")),
            ("currentToolArgs", json!(patch_body)),
            ("currentToolArgsKey", json!("patch")),
            ("recentTools", json!([{"tool":"apply_patch","args":patch_body,"argsKey":"patch","added":12,"removed":0,"endMs":4500,"isError":false}])),
            ("recentOutput", json!(["line one", format!("OPENAI_API_KEY={secret}"), "/private/etc/passwd"])),
            ("extractedToolData", json!({"task": [{"schema": {"type": "object"}, "data": secret}]})),
            ("internalSchema", json!({"schemaRef": "https://private.example/schema.json"})),
            ("apiKey", json!(secret)),
            ("tokens", json!(500)),
        ]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    let (node, d) = details(&dom, "sub-a");
    assert_eq!(d.transcript_available, Some(true), "availability is shown, not a path");
    let raw = node.str_attr(RUN_DETAILS).unwrap();
    for needle in [secret, host_path, "/private/etc/passwd", "https://private.example", "internalSchema", "apiKey", "debugPayload", "diff --git", "context line repeated"] {
        assert!(!raw.contains(needle), "{needle} must not appear in the run details snapshot");
    }
    assert_eq!(d.recent_tools.len(), 1);
    let tool = &d.recent_tools[0];
    assert_eq!(tool.preview, None);
    assert_eq!(tool.added, Some(12));
    assert_eq!(tool.removed, Some(0));
    assert_eq!(tool.error, Some(false));
    assert_eq!(tool.end_ms, Some(4500));
    for n in dom.iter() {
        assert!(!n.text.contains(secret), "credentials never enter journal text");
        assert!(!n.text.contains(host_path), "host session paths never enter journal text");
    }
}

#[test]
fn run_details_restarted_id_without_parent_call_blocks_stale_transcript_progress_and_lifecycle() {
    fn card<'a>(dom: &'a Dom, status: &str) -> &'a Node {
        dom.iter().find(|n| n.kind == ElementKind::Job && n.str_attr(attr::ID) == Some("sub-a") && n.str_attr(attr::STATUS) == Some(status)).unwrap()
    }
    let frames = vec![
        lifecycle("sub-a", "started", &[("sessionFile", json!("sessions/A.jsonl"))]),
        progress(0, "sub-a", "running", &[("sessionFile", json!("sessions/A.jsonl"))], &[
            ("description", json!("old run")), ("tokens", json!(100)),
        ]),
        lifecycle("sub-a", "completed", &[("sessionFile", json!("sessions/A.jsonl"))]),
        lifecycle("sub-a", "started", &[("sessionFile", json!("sessions/B.jsonl"))]),
        progress(0, "sub-a", "running", &[("sessionFile", json!("sessions/A.jsonl"))], &[
            ("description", json!("old revised")), ("stage", json!("stale edit")),
            ("completionPercent", json!(99)), ("currentTool", json!("grep")), ("tokens", json!(999)),
        ]),
        lifecycle("sub-a", "failed", &[("sessionFile", json!("sessions/A.jsonl"))]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 2, "the restart keeps its own card");
    let older = card(&dom, "done");
    let old_d = RunDetails::from_job(older).expect("old snapshot");
    assert_eq!(old_d.description.as_deref(), Some("old run"));
    assert_eq!(dom.children_of_kind(older.id, ElementKind::Usage).next().expect("old usage").int_attr(attr::TOTAL_TOKENS), Some(100));
    let restarted = card(&dom, "running");
    let d = RunDetails::from_job(restarted).expect("restarted snapshot");
    assert!(d.description.is_none(), "stale old-path progress does not retitle the restarted card");
    assert!(d.stage.is_none() && d.completion_percent.is_none() && d.current_tool.is_none(), "stale rich progress is not applied to the new path");
    assert_eq!(restarted.str_attr(attr::CURRENT_TOOL), None);
    assert!(restarted.int_attr(attr::ENDED).is_none(), "stale old-path lifecycle does not close the restarted card");
    assert_eq!(dom.children_of_kind(restarted.id, ElementKind::Usage).count(), 0, "stale totals never land on the restarted card");
}

#[test]
fn run_details_stray_progress_with_a_mismatched_owner_after_start_opens_no_second_row() {
    let frames = vec![
        json!({"type": "tool_execution_start", "toolCallId": "task-1", "toolName": "task"}),
        lifecycle("sub-a", "started", &[("parentToolCallId", json!("task-1"))]),
        progress(0, "sub-a", "running", &[("parentToolCallId", json!("task-9"))], &[
            ("description", json!("intruder")), ("tokens", json!(9)),
        ]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 1, "a contradictory owner never spawns a duplicate row");
    let (node, d) = details(&dom, "sub-a");
    assert!(d.description.is_none(), "the stray progress does not enrich the known run");
    assert_eq!(dom.children_of_kind(node.id, ElementKind::Usage).count(), 0);
    assert_eq!(node.str_attr(attr::STATUS), Some("running"));
}

#[test]
fn run_details_contradictory_call_batch_index_progress_does_not_retarget_the_card() {
    let frames = vec![
        json!({"type": "tool_execution_start", "toolCallId": "task-1", "toolName": "task"}),
        lifecycle("sub-a", "started", &[("index", json!(3)), ("parentToolCallId", json!("task-1")), ("sessionFile", json!("sessions/A.jsonl"))]),
        progress(3, "sub-a", "running", &[("parentToolCallId", json!("task-1")), ("sessionFile", json!("sessions/A.jsonl"))], &[
            ("description", json!("real run")), ("tokens", json!(500)),
        ]),
        progress(0, "sub-a", "running", &[("parentToolCallId", json!("task-1")), ("sessionFile", json!("sessions/A.jsonl"))], &[
            ("description", json!("impostor")), ("tokens", json!(1)),
        ]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 1);
    let (node, d) = details(&dom, "sub-a");
    assert_eq!(d.index, Some(3), "a contradictory batch index does not rewrite the established position");
    assert_eq!(d.description.as_deref(), Some("real run"));
    let call = dom.iter().find(|n| n.kind == ElementKind::Call && n.str_attr(attr::CALL_ID) == Some("task-1")).expect("parent call");
    assert_eq!(node.attr(attr::CALL), Some(&call.id.into()), "the card stays linked to its original call");
    let usage: Vec<_> = dom.children_of_kind(node.id, ElementKind::Usage).collect();
    assert_eq!(usage.len(), 1);
    assert_eq!(usage[0].int_attr(attr::TOTAL_TOKENS), Some(500));
}

#[test]
fn run_details_progress_learns_transcript_availability_without_leaking_the_path_as_session() {
    let host_path = "/home/u/.omp/agent/sessions/A.jsonl";
    let frames = vec![
        lifecycle("sub-a", "started", &[]),
        progress(0, "sub-a", "running", &[("sessionFile", json!(host_path))], &[("tokens", json!(10))]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    let (node, d) = details(&dom, "sub-a");
    assert_eq!(d.transcript_available, Some(true), "progress teaches the availability");
    assert!(node.str_attr(attr::SESSION).is_none(), "the host transcript path never becomes the legacy session attribute");
    let raw = node.str_attr(RUN_DETAILS).unwrap();
    assert!(!raw.contains(host_path), "the path stays out of the snapshot");
}

#[test]
fn run_details_settle_clears_the_node_current_tool_attr() {
    let frames = vec![
        lifecycle("sub-a", "started", &[]),
        progress(0, "sub-a", "running", &[], &[
            ("currentTool", json!("grep")), ("currentToolIntent", json!("find TODO")), ("tokens", json!(5)),
        ]),
        lifecycle("sub-a", "completed", &[]),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    let (node, d) = details(&dom, "sub-a");
    assert_eq!(node.str_attr(attr::STATUS), Some("done"));
    assert!(d.current_tool.is_none() && d.activity.is_none());
    assert_eq!(node.str_attr(attr::CURRENT_TOOL), None, "settling clears the DOM tool attr, not just the snapshot");
}

#[test]
fn run_details_unrelated_tool_end_enriches_nothing_and_opens_no_turn() {
    let frames = vec![
        json!({"type": "tool_execution_end", "toolCallId": "ghost", "result": {
            "content": [{"type": "text", "text": "Ghost finished"}],
            "details": {"results": [
                {"id": "sub-a", "index": 0, "agent": "builder", "agentSource": "bundled", "exitCode": 0, "output": "done ok", "tokens": 15},
            ]},
        }}),
    ];
    let (_, dom) = feed(Mapper::new, &frames);
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Job).count(), 0, "no run matches, so nothing to enrich");
    assert_eq!(dom.iter().filter(|n| n.kind == ElementKind::Turn).count(), 0, "an unrelated result must not synthesize a blank turn");
}

#[test]
fn run_details_and_sparse_final_usage_reopen_from_the_gui_journal() {
    use omgui_bus::{JournalOptions, Store};
    let frames = [
        lifecycle("observed", "started", &[]),
        progress(0, "observed", "running", &[], &[("currentTool", json!("read"))]),
        progress(0, "observed", "completed", &[("assignment", json!("Check reported totals"))],
            &[("tokens", json!(0)), ("durationMs", json!(0))]),
    ];
    let (mapper, sink) = feed_into(Mapper::new, &frames);
    sink.commit(Draft::insert(mapper.session(), ElementKind::Job,
        [(attr::KIND, "subagent"), (attr::ID, "legacy"), (attr::STATUS, "done")], "")).unwrap();
    let temp = tempfile::tempdir().unwrap();
    let store = Store::new(temp.path(), JournalOptions { snapshot_every: 2, keep_snapshots: 2 }).unwrap();
    let journal = store.create("s").unwrap();
    let mut saved = Dom::new();
    for patch in sink.patches() {
        saved.apply(&patch).unwrap();
        journal.append_applied(&patch, &saved).unwrap();
    }
    journal.close().unwrap();

    let dom = store.open("s").unwrap().load().unwrap();
    let (observed, detail) = details(&dom, "observed");
    assert_eq!(observed.str_attr(attr::STATUS), Some("done"));
    assert_eq!(detail.assignment.as_deref(), Some("Check reported totals"));
    assert!(detail.current_tool.is_none() && detail.activity.is_none());
    let usage = dom.children_of_kind(observed.id, ElementKind::Usage).next().unwrap();
    assert_eq!(usage.int_attr(attr::TOTAL_TOKENS), Some(0));
    assert_eq!(usage.int_attr(attr::DURATION_MS), Some(0));
    assert_eq!(usage.int_attr(attr::INPUT_TOKENS), None);
    let legacy = job(&dom, "legacy");
    assert!(RunDetails::from_job(legacy).is_none());
    assert!(dom.children_of_kind(legacy.id, ElementKind::Usage).next().is_none());
}
