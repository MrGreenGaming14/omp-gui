use super::*;
use crate::graph::{AgentNode, Edge, Interface, Node};

fn agent(id: &str, prompt: &str, outcomes: &[&str]) -> Node {
    Node {
        id: id.into(), outcomes: strings(outcomes), for_each: None, after: Vec::new(), channel: None,
        kind: NodeKind::Agent(AgentNode {
            agent: None, prompt: prompt.into(), harness: None, model: None, access: None, isolation: None,
        }),
    }
}

fn strings(values: &[&str]) -> Vec<String> { values.iter().map(|value| (*value).into()).collect() }

fn graph(name: &str, nodes: Vec<Node>, edges: Vec<Edge>) -> Graph {
    Graph {
        name: name.into(), description: String::new(), path: Default::default(), args: BTreeMap::new(),
        concurrency: None, interface: None, nodes, edges,
    }
}

fn edge(from: &str, on: &str, to: &str) -> Edge {
    Edge { from: from.into(), on: on.into(), to: to.into(), max_visits: None }
}

fn run(top: Graph, children: Vec<Graph>, limit: u32) -> Run {
    let root = top.name.clone();
    let graphs = std::iter::once(top).chain(children).map(|graph| (graph.name.clone(), graph)).collect();
    Run::new("run", Loaded { root, graphs, args: BTreeMap::new() }, limit)
}

fn paths(actions: &[Action]) -> Vec<&str> {
    actions.iter().map(|action| match action {
        Action::Start(start) => start.path.as_str(),
        other => panic!("unexpected action: {other:?}"),
    }).collect()
}

fn finish(run: &mut Run, path: &str, outcome: &str, summary: &str, items: &[&str]) -> Vec<Action> {
    run.done(path, outcome, summary, strings(items)).unwrap();
    run.ended(path)
}

fn finished(outcome: &str) -> Vec<Action> {
    vec![Action::Finished(RunStatus::Finished { outcome: Some(outcome.into()) })]
}

#[test]
fn outcome_selects_only_the_matching_branch() {
    let mut run = run(graph("top", vec![
        agent("plan", "", &["ready", "blocked"]), agent("build", "", &["done"]), agent("ask", "", &["answered"]),
    ], vec![edge("plan", "ready", "build"), edge("plan", "blocked", "ask")]), vec![], 3);
    assert_eq!(paths(&run.start()), ["plan"]);
    run.done("plan", "ready", "", vec![]).unwrap();
    assert!(run.done("plan", "typo", "", vec![]).is_err());
    assert_eq!(paths(&finish(&mut run, "plan", "blocked", "", &[])), ["ask"]);
    assert_eq!(finish(&mut run, "ask", "answered", "", &[]), finished("answered"));
}

#[test]
fn fan_out_joins_all_workers_and_takes_worst_outcome_in_item_order() {
    let mut imp = agent("impl", "build {{item}}", &["ok", "blocked"]);
    imp.for_each = Some("plan.items".into());
    let mut review = agent("review", "{{impl.summary}} | {{impl.items}}", &["reviewed"]);
    review.after = strings(&["impl"]);
    let mut run = run(graph("top", vec![agent("plan", "", &["ready"]), imp, review], vec![
        edge("plan", "ready", "impl"), edge("plan", "ready", "review"), edge("impl", "ok", "review"),
    ]), vec![], 4);
    assert_eq!(paths(&run.start()), ["plan"]);
    let actions = finish(&mut run, "plan", "ready", "", &["rx", "tx"]);
    assert_eq!(paths(&actions), ["impl[0]", "impl[1]"]);
    assert!(matches!(&actions[..], [Action::Start(a), Action::Start(b)] if a.prompt == "build rx" && b.prompt == "build tx"));
    assert!(finish(&mut run, "impl[1]", "blocked", "second", &["b"]).is_empty());
    let actions = finish(&mut run, "impl[0]", "ok", "first", &["a"]);
    assert_eq!(paths(&actions), ["review"]);
    assert!(matches!(&actions[..], [Action::Start(start)] if start.prompt == "first\nsecond | a\nb"));
    assert_eq!(finish(&mut run, "review", "reviewed", "", &[]), finished("reviewed"));
}

#[test]
fn bounded_loop_revisits_fanout_and_automatic_join() {
    let mut imp = agent("impl", "{{item}}", &["ok"]);
    imp.for_each = Some("plan.items".into());
    let mut review = agent("review", "", &["again"]);
    review.after = strings(&["impl"]);
    let mut retry = edge("review", "again", "impl");
    retry.max_visits = Some(1);
    let mut run = run(graph("top", vec![agent("plan", "", &["ready"]), imp, review], vec![edge("plan", "ready", "impl"), retry]), vec![], 3);
    assert_eq!(paths(&run.start()), ["plan"]);
    assert_eq!(paths(&finish(&mut run, "plan", "ready", "", &["solo"])), ["impl[0]"]);
    assert_eq!(paths(&finish(&mut run, "impl[0]", "ok", "", &[])), ["review"]);
    assert_eq!(paths(&finish(&mut run, "review", "again", "", &[])), ["impl[0]@2"]);
    assert_eq!(paths(&finish(&mut run, "impl[0]@2", "ok", "", &[])), ["review@2"]);
    assert_eq!(finish(&mut run, "review@2", "again", "", &[]), finished("again"));
}

#[test]
fn capacity_uses_the_lower_limit_and_refills_in_fifo_order() {
    for (concurrency, max_live) in [(2, 3), (3, 2)] {
        let nodes = ["a", "b", "c", "d"].into_iter().map(|id| agent(id, "", &["ok"])).collect();
        let mut top = graph("top", nodes, vec![]);
        top.concurrency = Some(concurrency);
        let mut run = run(top, vec![], max_live);
        assert_eq!(paths(&run.start()), ["a", "b"]);
        assert_eq!(paths(&finish(&mut run, "b", "ok", "", &[])), ["c"]);
        assert_eq!(paths(&finish(&mut run, "a", "ok", "", &[])), ["d"]);
        assert!(finish(&mut run, "c", "ok", "", &[]).is_empty());
        assert_eq!(finish(&mut run, "d", "ok", "", &[]), finished("ok"));
    }
}

#[test]
fn asks_once_then_follows_the_failed_edge() {
    let mut fallback = agent("fallback", "", &["recovered"]);
    fallback.after = strings(&["worker"]);
    let mut run = run(graph("top", vec![agent("worker", "", &["ok"]), fallback], vec![edge("worker", "failed", "fallback")]), vec![], 1);
    assert_eq!(paths(&run.start()), ["worker"]);
    run.started("worker", "s");
    assert_eq!(run.ended("worker"), [Action::Ask { path: "worker".into(), session: "s".into() }]);
    assert_eq!(paths(&run.ended("worker")), ["fallback"]);
    assert_eq!(run.nodes[0].state, NodeState::Failed);
    assert_eq!(run.nodes[0].outcome.as_deref(), Some("failed"));
    assert_eq!(finish(&mut run, "fallback", "recovered", "", &[]), finished("recovered"));
}

#[test]
fn launch_failure_releases_capacity_and_follows_failed_branch_without_asking() {
    let top = graph("top", vec![agent("worker", "", &["ok"]), agent("recovery", "", &["saved"])],
        vec![edge("worker", "failed", "recovery")]);
    let mut run = run(top, vec![], 1);
    assert_eq!(paths(&run.start()), ["worker"]);
    assert_eq!(run.outcomes("worker"), Some(strings(&["ok"]).as_slice()));
    assert_eq!(paths(&run.failed("worker")), ["recovery"]);
    assert_eq!(run.nodes[0].state, NodeState::Failed);
    assert_eq!(run.outcomes("worker"), None);
    assert_eq!(finish(&mut run, "recovery", "saved", "", &[]), finished("saved"));
}

#[test]
fn pause_holds_queue_resume_refills_and_cancel_stops_asked_agents() {
    let mut run = run(graph("top", vec![agent("a", "", &["ok"]), agent("b", "", &["ok"]), agent("c", "", &["ok"])], vec![]), vec![], 1);
    assert_eq!(paths(&run.start()), ["a"]);
    assert!(run.control(Control::Pause, "lead").is_empty());
    assert_eq!(run.status, RunStatus::Paused);
    assert!(finish(&mut run, "a", "ok", "", &[]).is_empty());
    assert_eq!(paths(&run.control(Control::Resume, "user")), ["b"]);
    run.started("b", "sb");
    assert!(matches!(&run.ended("b")[..], [Action::Ask { .. }]));
    assert_eq!(run.control(Control::Cancel, "user"), [
        Action::Stop { path: "b".into(), session: "sb".into() }, Action::Finished(RunStatus::Cancelled),
    ]);
    assert!(run.ended("b").is_empty());
    assert!(run.control(Control::Resume, "user").is_empty());
}

fn instance(id: &str) -> Node {
    Node {
        id: id.into(), outcomes: strings(&["approved"]), for_each: None, after: vec![], channel: Some(format!("#{id}-main")),
        kind: NodeKind::Graph { graph: "slice".into(), args: BTreeMap::from([("area".into(), id.into())]) },
    }
}

#[test]
fn instances_share_no_state_scope_channels_and_transport_interface_outputs() {
    let mut imp = agent("impl", "{{args.area}} {{item}}", &["approved"]);
    imp.channel = Some("#impl".into());
    imp.for_each = Some("plan.items".into());
    let mut child = graph("slice", vec![agent("plan", "plan {{args.area}}", &["ready"]), imp], vec![edge("plan", "ready", "impl")]);
    child.interface = Some(Interface { args: BTreeMap::new(), outcomes: strings(&["approved"]), items: None });
    child.concurrency = Some(1);
    let mut collect = agent("collect", "{{uart.summary}} / {{dma.items}} / {{item}}", &["done"]);
    collect.after = strings(&["dma"]);
    collect.for_each = Some("uart.items".into());
    let top = graph("top", vec![instance("uart"), instance("dma"), collect], vec![edge("uart", "approved", "collect")]);
    let mut run = run(top, vec![child], 3);
    assert_eq!(paths(&run.start()), ["uart/plan", "dma/plan"]);
    assert_eq!(run.channel_origin("uart/plan", "#uart-main"), Some("uart"));
    let actions = finish(&mut run, "uart/plan", "ready", "", &["rx", "tx"]);
    assert_eq!(paths(&actions), ["uart/impl[0]"]);
    assert!(matches!(&actions[..], [Action::Start(start)] if start.prompt == "uart rx" && start.label == start.path && start.main == "#uart-main" && start.channel.as_deref() == Some("#uart/impl")));
    assert_eq!(run.channel_origin("uart/impl[0]", "#uart/impl"), Some("uart/impl[0]"));
    let actions = finish(&mut run, "dma/plan", "ready", "", &["bus"]);
    assert_eq!(paths(&actions), ["dma/impl[0]"]);
    assert!(matches!(&actions[..], [Action::Start(start)] if start.prompt == "dma bus" && start.channel.as_deref() == Some("#dma/impl")));
    assert_eq!(paths(&finish(&mut run, "uart/impl[0]", "approved", "first", &["rtl"])), ["uart/impl[1]"]);
    assert!(finish(&mut run, "uart/impl[1]", "approved", "second", &["test"]).is_empty());
    let actions = finish(&mut run, "dma/impl[0]", "approved", "", &["dma.rtl"]);
    assert_eq!(paths(&actions), ["collect[0]", "collect[1]"]);
    assert!(matches!(&actions[..], [Action::Start(a), Action::Start(b)] if a.prompt == "first\nsecond / dma.rtl / rtl" && b.prompt == "first\nsecond / dma.rtl / test"));
}

#[test]
fn restart_round_trip_restarts_only_unfinished_agents_and_preserves_queue() {
    let mut run = run(graph("top", ["a", "b", "c", "d"].into_iter().map(|id| agent(id, id, &["ok"])).collect(), vec![]), vec![], 2);
    assert_eq!(paths(&run.start()), ["a", "b"]);
    run.started("a", "old-a");
    run.started("b", "old-b");
    assert_eq!(paths(&finish(&mut run, "a", "ok", "kept", &[])), ["c"]);
    assert!(matches!(&run.ended("b")[..], [Action::Ask { .. }]));
    let mut recovered = Run::from_record(&run.to_record()).unwrap();
    assert_eq!(recovered, run);
    let actions = recovered.restarted();
    assert_eq!(paths(&actions), ["b", "c"]);
    assert_eq!(recovered.path_of("old-a"), Some("a"));
    assert_eq!(recovered.path_of("old-b"), None);
    assert_eq!(recovered.nodes[0].summary.as_deref(), Some("kept"));
    recovered.started("b", "new-b");
    assert_eq!(recovered.ended("b"), [Action::Ask { path: "b".into(), session: "new-b".into() }]);
    assert_eq!(paths(&recovered.ended("b")), ["d"]);
    assert_eq!(recovered.nodes[1].state, NodeState::Failed);
}

#[test]
fn empty_fanout_releases_join_without_creating_a_worker() {
    let mut imp = agent("impl", "", &["ok"]);
    imp.for_each = Some("plan.items".into());
    let mut review = agent("review", "{{impl.summary}}", &["done"]);
    review.after = strings(&["impl"]);
    let mut run = run(graph("top", vec![agent("plan", "", &["ready"]), imp, review], vec![edge("plan", "ready", "impl")]), vec![], 1);
    assert_eq!(paths(&run.start()), ["plan"]);
    assert_eq!(paths(&finish(&mut run, "plan", "ready", "", &[])), ["review"]);
    assert_eq!(finish(&mut run, "review", "done", "", &[]), finished("done"));
}

#[test]
fn interface_exit_stops_live_siblings_and_discards_queued_child_work() {
    let mut child = graph("slice", vec![
        agent("exit", "", &["approved"]), agent("live", "", &["done"]), agent("queued", "", &["done"]),
    ], vec![]);
    child.interface = Some(Interface { args: BTreeMap::new(), outcomes: strings(&["approved"]), items: None });
    let top = graph("top", vec![instance("uart"), agent("outside", "", &["done"])], vec![]);
    let mut run = run(top, vec![child], 3);
    assert_eq!(paths(&run.start()), ["outside", "uart/exit", "uart/live"]);
    run.started("uart/live", "child-session");
    assert_eq!(finish(&mut run, "uart/exit", "approved", "", &[]), [
        Action::Stop { path: "uart/live".into(), session: "child-session".into() },
    ]);
    assert!(run.ended("uart/live").is_empty());
    assert_eq!(finish(&mut run, "outside", "done", "", &[]), finished("done"));
}

#[test]
fn restart_of_paused_run_waits_for_resume() {
    let mut run = run(graph("top", vec![agent("a", "", &["ok"]), agent("b", "", &["ok"])], vec![]), vec![], 1);
    assert_eq!(paths(&run.start()), ["a"]);
    run.started("a", "old");
    run.control(Control::Pause, "lead");
    let mut recovered = Run::from_record(&run.to_record()).unwrap();
    assert!(recovered.restarted().is_empty());
    assert_eq!(recovered.path_of("old"), None);
    assert_eq!(paths(&recovered.control(Control::Resume, "user")), ["a"]);
    assert_eq!(paths(&finish(&mut recovered, "a", "ok", "", &[])), ["b"]);
}

fn revised(run: &Run, edit: impl FnOnce(&mut Graph)) -> Loaded {
    let mut loaded = run.loaded.clone();
    edit(loaded.graphs.get_mut(&loaded.root).unwrap());
    loaded
}

#[test]
fn edits_reopen_finished_run_and_use_completed_edge_and_join() {
    let mut run = run(graph("top", vec![agent("plan", "", &["ready"])], vec![]), vec![], 3);
    run.start();
    assert_eq!(finish(&mut run, "plan", "ready", "design", &["one"]), finished("ready"));
    let loaded = revised(&run, |g| {
        let mut join = agent("join", "Use {{plan.summary}}", &["ok"]);
        join.after = strings(&["plan"]);
        let mut both = agent("both", "{{item}}", &["ok"]);
        both.after = strings(&["plan"]);
        both.for_each = Some("plan.items".into());
        g.nodes.extend([join, both, agent("root", "", &["ok"])]);
        g.edges.push(edge("plan", "ready", "both"));
    });
    let actions = run.reconfigure(loaded).unwrap();
    assert_eq!(paths(&actions), ["both[0]", "join", "root"]);
    assert!(matches!(&actions[1], Action::Start(start) if start.prompt == "Use design"));
    assert_eq!(run.status, RunStatus::Running);
    assert_eq!(run.nodes[0].state, NodeState::Done);
}

#[test]
fn edits_remap_live_rows_and_preserve_bounded_edge_visits() {
    let mut retry = edge("review", "retry", "impl");
    retry.max_visits = Some(1);
    let mut review = agent("review", "", &["retry"]);
    review.after = strings(&["impl"]);
    let mut run = run(graph("top", vec![
        agent("plan", "", &["ready"]), agent("impl", "original", &["ok"]), review, agent("extra", "", &["ok"]),
    ], vec![edge("plan", "ready", "impl"), retry]), vec![], 3);
    run.start();
    run.started("extra", "stop-me");
    assert_eq!(paths(&finish(&mut run, "plan", "ready", "", &[])), ["impl"]);
    run.started("impl", "keep-me");
    let loaded = revised(&run, |g| {
        g.nodes.reverse();
        g.nodes.retain(|node| node.id != "extra");
        let NodeKind::Agent(imp) = &mut g.nodes[1].kind else { panic!() };
        imp.prompt = "revised".into();
        g.edges.reverse();
    });
    assert_eq!(run.reconfigure(loaded.clone()).unwrap(), [Action::Stop { path: "extra".into(), session: "stop-me".into() }]);
    assert_eq!(run.path_of("keep-me"), Some("impl"));
    assert_eq!(run.nodes[1].state, NodeState::Cancelled);
    assert_eq!(paths(&finish(&mut run, "impl", "ok", "", &[])), ["review"]);
    let actions = finish(&mut run, "review", "retry", "", &[]);
    assert!(matches!(&actions[..], [Action::Start(start)] if start.path == "impl@2" && start.prompt == "revised"));
    assert_eq!(paths(&finish(&mut run, "impl@2", "ok", "", &[])), ["review@2"]);
    assert!(run.reconfigure(loaded).unwrap().is_empty());
    assert_eq!(finish(&mut run, "review@2", "retry", "", &[]), finished("retry"));
}

#[test]
fn paused_edits_queue_and_cancelled_edits_are_refused() {
    let mut run = run(graph("top", vec![], vec![]), vec![], 1);
    run.control(Control::Pause, "user");
    assert!(run.start().is_empty());
    run.set_clock(20);
    let loaded = revised(&run, |g| g.nodes.push(agent("a", "work", &["ok"])));
    assert!(run.reconfigure_by(loaded.clone(), "lead").unwrap().is_empty());
    assert_eq!(run.status, RunStatus::Paused);
    run.set_clock(40);
    assert_eq!(paths(&run.control(Control::Resume, "user")), ["a"]);
    assert_eq!(run.nodes[0].added_by.as_deref(), Some("lead"));
    assert_eq!(run.nodes[0].added_at, Some(20));
    assert_eq!(run.nodes[0].visits[0].started, 40);
    run.control(Control::Cancel, "user");
    assert!(run.reconfigure(loaded).is_err());
    assert_eq!(run.status, RunStatus::Cancelled);
}

fn program_run(source: &str, args: &[(&str, &str)], limit: u32) -> Run {
    let loaded = crate::graph::load_source(source, &crate::graph::Roots::default(),
        args.iter().map(|&(key, value)| (key.into(), value.into())).collect()).unwrap();
    Run::new("test-run", loaded, limit)
}

fn only_exec(actions: &[Action]) -> &Exec {
    let [Action::Exec(exec)] = actions else { panic!("expected one Exec, got {actions:?}") };
    exec
}

const CHECK: &str = r#"
[[node]]
id = "check"
run = ["check-tool"]
outcomes = ["pass", "fail"]
exit = { "7" = "pass", "*" = "fail" }
[[node]]
id = "ok"
prompt = "Continue"
[[node]]
id = "fix"
prompt = "Repair"
[[edge]]
from = "check"
on = "pass"
to = "ok"
[[edge]]
from = "check"
on = "fail"
to = "fix"
"#;

#[test]
fn program_output_branches_on_exact_exit_wildcard_or_stdout_json() {
    for (code, stdout, stderr, follow, outcome, summary) in [
        (7, "exact", "", "ok", "pass", "exact"),
        (0, "wildcard", "", "fix", "fail", "wildcard"),
        (1, "log\n{\"outcome\":\"pass\",\"summary\":\"checked\",\"items\":[\"artifact\"]}\n\n",
            "stderr", "ok", "pass", "checked"),
        (1, "ordinary", "{\"outcome\":\"pass\"}", "fix", "fail", "ordinary\n{\"outcome\":\"pass\"}"),
    ] {
        let mut run = program_run(CHECK, &[], 1);
        assert_eq!(only_exec(&run.start()).timeout_ms, 600_000);
        assert_eq!(paths(&run.exited_with_stderr("check", Some(code), stdout, stderr)), [follow]);
        assert_eq!(run.nodes[0].outcome.as_deref(), Some(outcome));
        assert_eq!(run.nodes[0].summary.as_deref(), Some(summary));
        if summary == "checked" { assert_eq!(run.nodes[0].items, ["artifact"]); }
    }
}

#[test]
fn program_timeout_uses_failed_even_if_stdout_looks_successful() {
    let mut run = program_run(r#"
[[node]]
id = "check"
run = "check"
outcomes = ["pass"]
[[node]]
id = "recover"
prompt = ""
[[edge]]
from = "check"
on = "failed"
to = "recover"
"#, &[], 1);
    run.start();
    let stderr = format!("{}\n{}", "x\n".repeat(30), "é".repeat(2500));
    assert_eq!(paths(&run.exited_with_stderr("check", None, r#"{"outcome":"pass"}"#, &stderr)), ["recover"]);
    assert_eq!(run.nodes[0].state, NodeState::Failed);
    assert_eq!(run.nodes[0].outcome.as_deref(), Some("failed"));
    assert_eq!(run.nodes[0].summary.as_deref(), Some("é".repeat(2048).as_str()));
}

#[test]
fn held_program_survives_restart_and_keeps_exact_command_on_release() {
    let mut run = program_run(CHECK, &[], 1);
    let initial = only_exec(&run.start()).clone();
    run.hold("check", "/project");
    assert_eq!(run.nodes[0].state, NodeState::Held);
    let mut recovered = Run::from_record(&run.to_record()).unwrap();
    assert!(recovered.restarted().is_empty());
    assert_eq!(recovered.held_exec("check"), Some(&initial));
    assert_eq!(only_exec(&recovered.release("check")), &initial);
    assert_eq!(only_exec(&recovered.restarted()), &initial);
    assert_eq!(recovered.control(Control::Cancel, "user"), [
        Action::Kill { path: "check".into() }, Action::Finished(RunStatus::Cancelled),
    ]);
}

#[test]
fn program_fanout_templates_argv_and_env_without_splitting_args() {
    let mut run = program_run(r#"
args = { "suite-id" = "required" }
[[node]]
id = "make-items"
prompt = ""
outcomes = ["ready"]
[[node]]
id = "check"
run = ["test-tool", "{{args.suite-id}}", "{{item}}", "{{make-items.summary}}"]
outcomes = ["pass", "fail"]
timeout_ms = 42
for_each = "make-items.items"
[[node]]
id = "follow"
prompt = ""
after = ["check"]
"#, &[("suite-id", "one suite")], 1);
    assert_eq!(paths(&run.start()), ["make-items"]);
    let actions = finish(&mut run, "make-items", "ready", "check each", &["first row", "second row"]);
    let first = only_exec(&actions);
    assert_eq!(first.argv, Some(strings(&["test-tool", "one suite", "first row", "check each"])));
    assert_eq!(first.timeout_ms, 42);
    let env: BTreeMap<_, _> = first.env.iter().map(|(k, v)| (k.as_str(), v.as_str())).collect();
    assert_eq!(env, BTreeMap::from([
        ("JAM_RUN", "test-run"), ("JAM_NODE", "check[0]"), ("JAM_ITEM", "first row"),
        ("JAM_ARG_SUITE_ID", "one suite"), ("JAM_OUT_MAKE_ITEMS_SUMMARY", "check each"),
        ("JAM_OUT_MAKE_ITEMS_ITEMS", "first row\nsecond row"),
    ]));
    let actions = run.exited("check[0]", Some(0), "");
    let second = only_exec(&actions);
    assert_eq!(second.argv.as_ref().unwrap()[2], "second row");
    assert_eq!(run.nodes[1].outcome.as_deref(), Some("pass"));
    assert_eq!(paths(&run.exited("check[1]", Some(2), "")), ["follow"]);
    assert_eq!(run.nodes[2].outcome.as_deref(), Some("fail"));
}

#[test]
fn reconfigure_stops_removed_instance_and_refills_under_new_limit() {
    let mut child = graph("slice", vec![agent("worker", "", &["approved"])], vec![]);
    child.interface = Some(Interface { args: BTreeMap::new(), outcomes: strings(&["approved"]), items: None });
    let top = graph("top", vec![instance("first"), instance("second")], vec![]);
    let mut run = run(top, vec![child], 3);
    assert_eq!(paths(&run.start()), ["first/worker", "second/worker"]);
    run.started("first/worker", "first-session");
    run.started("second/worker", "second-session");
    let loaded = revised(&run, |g| {
        g.nodes.remove(0);
        g.nodes.push(agent("fresh", "", &["ok"]));
        g.concurrency = Some(1);
    });
    assert_eq!(run.reconfigure(loaded).unwrap(), [Action::Stop { path: "first/worker".into(), session: "first-session".into() }]);
    assert_eq!(run.path_of("second-session"), Some("second/worker"));
    assert_eq!(run.nodes[0].state, NodeState::Cancelled);
    assert_eq!(paths(&finish(&mut run, "second/worker", "approved", "", &[])), ["fresh"]);
}

#[test]
fn removing_a_held_program_cancels_approval_without_reexecuting_it() {
    let mut run = program_run(CHECK, &[], 1);
    run.start();
    run.hold("check", "/project");
    let loaded = revised(&run, |g| {
        g.nodes.remove(0);
        g.edges.clear();
    });
    let actions = run.reconfigure(loaded).unwrap();
    assert!(matches!(&actions[..], [Action::Kill { path }, Action::Start(start)] if path == "check" && start.path == "ok"));
    assert!(run.held_exec("check").is_none());
    assert!(run.release("check").is_empty());
    assert_eq!(run.nodes[0].state, NodeState::Cancelled);
}

#[test]
fn program_visits_keep_exit_and_output_across_a_loop() {
    let mut run = program_run(r#"
[[node]]
id = "seed"
prompt = ""
outcomes = ["ok"]
[[node]]
id = "check"
run = ["check"]
outcomes = ["pass", "retry"]
[[edge]]
from = "seed"
on = "ok"
to = "check"
[[edge]]
from = "check"
on = "retry"
to = "check"
max_visits = 1
"#, &[], 1);
    run.set_clock(100);
    assert_eq!(paths(&run.start()), ["seed"]);
    assert_eq!(only_exec(&finish(&mut run, "seed", "ok", "", &[])).path, "check");
    run.set_clock(120);
    let stdout = "first line\n{\"outcome\":\"retry\",\"summary\":\"Try again\"}";
    assert_eq!(only_exec(&run.exited("check", Some(42), stdout)).path, "check@2");
    run.set_clock(150);
    assert_eq!(run.exited("check@2", Some(0), "é".repeat(2500).as_str()), finished("pass"));
    let [first, second] = &run.nodes[1..] else { panic!("expected two visits") };
    assert_eq!(first.summary.as_deref(), Some("Try again"));
    assert_eq!(first.visits, [Visit { n: 1, started: 100, ended: Some(120), outcome: Some("retry".into()),
        exit: Some(42), output: Some(stdout.into()) }]);
    assert_eq!(second.visits, [Visit { n: 2, started: 120, ended: Some(150), outcome: Some("pass".into()),
        exit: Some(0), output: Some("é".repeat(2048)) }]);
    assert_eq!((run.started, run.ended), (100, Some(150)));
}

#[test]
fn activity_tracks_holds_edits_and_controls_with_the_injected_clock() {
    let mut run = program_run(CHECK, &[], 1);
    run.set_clock(10);
    let loaded = run.loaded.clone();
    assert_eq!(only_exec(&run.reconfigure_by(loaded, "lead").unwrap()).path, "check");
    assert_eq!(run.nodes[0].added_by.as_deref(), Some("lead"));
    run.set_clock(11);
    run.hold("check", "/working directory");
    assert_eq!(run.nodes[0].pending.as_ref().unwrap().cwd, "/working directory");
    run.set_clock(20);
    run.control(Control::Pause, "reviewer");
    assert_eq!(run.paused, Some((20, "reviewer".into())));
    run.set_clock(21);
    run.program_approved("check", "user");
    assert!(run.release("check").is_empty());
    run.set_clock(22);
    assert_eq!(only_exec(&run.control(Control::Resume, "user")).path, "check");
    run.program_dispatched("check", "/working directory");
    assert!(run.nodes[0].pending.is_none());
    assert_eq!(run.nodes[0].approval_at, Some(21));
    assert_eq!(run.nodes[0].visits[0].started, 22);
    run.set_clock(30);
    run.control(Control::Cancel, "user");
    assert_eq!(run.paused, None);
    assert_eq!(run.cancelled_by.as_deref(), Some("user"));
    assert_eq!(run.nodes[0].invocation.as_ref().unwrap().cwd, "/working directory");
    assert_eq!(run.ended, Some(30));
    let history: Vec<_> = run.activity.iter().map(|event| (event.at, event.path.as_deref(), event.text.as_str())).collect();
    assert_eq!(history, [
        (10, None, "Graph edited by lead"), (10, None, "Run started"), (10, Some("check"), "check started, visit 1"),
        (11, Some("check"), "check held for approval"), (20, None, "Run paused by reviewer"),
        (21, Some("check"), "check approved by user"), (22, None, "Run resumed by user"),
        (30, Some("check"), "check → cancelled, visit 1"), (30, None, "Run cancelled by user"),
    ]);
}

#[test]
fn activity_keeps_only_the_newest_two_hundred_entries() {
    let mut run = program_run(CHECK, &[], 1);
    run.start();
    for at in 1..=120 {
        run.set_clock(at);
        run.control(Control::Pause, "user");
        run.control(Control::Resume, "user");
    }
    assert_eq!(run.activity.len(), 200);
    assert_eq!(run.activity.front().unwrap().at, 21);
    assert_eq!(run.activity.back().unwrap().at, 120);
}

#[test]
fn denied_program_starts_its_branch_and_releases_a_join() {
    let mut run = program_run(r#"
[[node]]
id = "check"
run = ["check"]
outcomes = ["pass"]
[[node]]
id = "recover"
prompt = ""
[[node]]
id = "join"
prompt = ""
after = ["check"]
[[edge]]
from = "check"
on = "denied"
to = "recover"
"#, &[], 2);
    run.start();
    run.set_clock(10);
    run.hold("check", "/work");
    run.set_clock(11);
    assert_eq!(paths(&run.denied("check")), ["recover", "join"]);
    let check = &run.nodes[0];
    assert_eq!(check.state, NodeState::Failed);
    assert_eq!(check.outcome.as_deref(), Some("denied"));
    assert_eq!(check.visits[0].ended, Some(11));
    assert_eq!(check.visits[0].outcome.as_deref(), Some("denied"));
    assert_eq!(check.visits[0].exit, None);
    assert!(check.pending.is_none());
    assert!(run.release("check").is_empty());
}

#[test]
fn approval_key_distinguishes_invocations_with_the_same_display_text() {
    let mut run = program_run(CHECK, &[], 1);
    let mut exec = only_exec(&run.start()).clone();
    exec.argv = Some(strings(&["check", "two words"]));
    let key = approval_key(&exec, "/project");
    assert_ne!(key, approval_key(&exec, "/other"));
    let mut with_env = exec.clone();
    with_env.env.push(("MODE".into(), "strict".into()));
    assert_ne!(key, approval_key(&with_env, "/project"));
    with_env.env.pop();
    with_env.env.push(("JAM_OUT_SEED_SUMMARY".into(), "first summary".into()));
    assert_eq!(key, approval_key(&with_env, "/project"));
    with_env.env.last_mut().unwrap().1 = "different summary".into();
    assert_eq!(key, approval_key(&with_env, "/project"));
    exec.argv = Some(strings(&["check", "two", "words"]));
    assert_ne!(key, approval_key(&exec, "/project"));
    exec.argv = None;
    exec.shell = Some("check two words".into());
    assert_ne!(key, approval_key(&exec, "/project"));
}

#[test]
fn legacy_record_without_metadata_can_finish_a_live_visit() {
    let mut run = program_run(CHECK, &[], 1);
    run.start();
    let mut json: serde_json::Value = serde_json::from_str(&run.to_record()).unwrap();
    let object = json.as_object_mut().unwrap();
    for field in ["config", "started", "ended", "paused", "cancelled_by", "failure", "activity",
        "clock", "initial_author", "terminal_failure"] {
        object.remove(field);
    }
    for progress in object["scopes"][0]["progress"].as_array_mut().unwrap() {
        let entry = progress.as_object_mut().unwrap();
        entry.remove("added_by");
        entry.remove("added_at");
    }
    for field in ["visits", "pending", "invocation", "added_by", "added_at", "approval", "approval_at"] {
        object["nodes"][0].as_object_mut().unwrap().remove(field);
    }
    let mut recovered = Run::from_record(&json.to_string()).unwrap();
    recovered.set_clock(110);
    assert_eq!(paths(&recovered.exited("check", Some(7), "ok")), ["ok"]);
    assert_eq!(recovered.nodes[0].visits[0].ended, Some(110));
}

#[test]
fn unhandled_program_failure_records_reason_and_end_time() {
    let mut run = program_run("[[node]]\nid = 'check'\nrun = ['check']\noutcomes = ['pass']\n", &[], 1);
    run.set_clock(7);
    run.start();
    run.set_clock(11);
    assert_eq!(run.exited("check", None, "timed out"), [Action::Finished(RunStatus::Failed)]);
    assert_eq!(run.failure.as_deref(), Some("check: timed out"));
    assert_eq!(run.ended, Some(11));
}
