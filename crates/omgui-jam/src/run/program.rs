use super::{Action, NodeState, Run, RunStatus};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Exec {
    pub path: String,
    pub label: String,
    pub argv: Option<Vec<String>>,
    pub shell: Option<String>,
    pub env: Vec<(String, String)>,
    pub timeout_ms: u64,
    pub main: String,
    pub channel: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct PendingExec {
    pub command: String,
    pub argv: Option<Vec<String>>,
    pub shell: Option<String>,
    pub cwd: String,
    pub env: Vec<(String, String)>,
    pub timeout_ms: u64,
    pub exit: BTreeMap<String, String>,
}

pub fn approval_key(exec: &Exec, cwd: &str) -> String {
    approval_key_for(exec.argv.as_deref(), exec.shell.as_deref(), cwd, &exec.env)
}

pub fn approval_key_for(argv: Option<&[String]>, shell: Option<&str>, cwd: &str, env: &[(String, String)]) -> String {
    struct Env<'a>(&'a [(String, String)]);
    impl Serialize for Env<'_> {
        fn serialize<S: serde::Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
            // Keep the order of supplied variables (later duplicates take precedence).
            serializer.collect_seq(self.0.iter().filter(|(key, _)| !key.starts_with("JAM_")))
        }
    }

    serde_json::to_string(&("jam-exec-v1", argv, shell, cwd, Env(env)))
        .expect("approval key contains only JSON-serializable values")
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub(super) struct LiveProgram {
    pub group: usize,
    pub exec: Exec,
    pub exit: BTreeMap<String, String>,
    pub restart: bool,
}

impl LiveProgram {
    fn invocation(&self, cwd: &str) -> PendingExec {
        let exec = &self.exec;
        let command = exec.argv.as_ref().map_or_else(|| exec.shell.clone().unwrap_or_default(), |argv| {
            argv.iter().map(|arg| format!("{arg:?}")).collect::<Vec<_>>().join(" ")
        });
        PendingExec { command, argv: exec.argv.clone(), shell: exec.shell.clone(), cwd: cwd.into(),
            env: exec.env.clone(), timeout_ms: exec.timeout_ms, exit: self.exit.clone() }
    }
}

impl Run {
    pub fn exited(&mut self, path: &str, code: Option<i32>, output: &str) -> Vec<Action> {
        self.exited_with_stderr(path, code, output, "")
    }

    pub fn exited_with_stderr(&mut self, path: &str, code: Option<i32>, stdout: &str, stderr: &str) -> Vec<Action> {
        let Some(row) = self.program_row(path) else { return Vec::new() };
        if self.nodes[row].state != NodeState::Running || self.programs[&row].restart { return Vec::new() }
        let program = self.programs.remove(&row).unwrap();
        let group = &self.groups[program.group];
        let scope = group.scope;
        let allowed = group.outcomes.as_deref().unwrap_or_else(|| &self.graph(scope).nodes[group.node.unwrap()].outcomes);
        let report = code.and_then(|_| stdout.lines().rev().find(|line| !line.trim().is_empty()))
            .and_then(|line| serde_json::from_str::<serde_json::Value>(line).ok())
            .filter(|value| value.get("outcome").and_then(serde_json::Value::as_str).is_some_and(|outcome| allowed.iter().any(|name| name == outcome)));
        let outcome = report.as_ref().and_then(|value| value["outcome"].as_str())
            .or_else(|| code.and_then(|code| exit_outcome(&program.exit, allowed, code))).unwrap_or("failed");
        let state = if code.is_none() || (outcome == "failed" && !allowed.iter().any(|name| name == "failed")) {
            NodeState::Failed
        } else { NodeState::Done };
        let outcome = outcome.to_owned();
        let output = tail(stdout, stderr);
        let (summary, items) = if let Some(mut report) = report {
            let summary = match report["summary"].take() {
                serde_json::Value::String(summary) => summary,
                _ => output.clone(),
            };
            let items = serde_json::from_value(report["items"].take()).unwrap_or_default();
            (summary, items)
        } else { (output.clone(), Vec::new()) };
        let node = &mut self.nodes[row];
        node.outcome = Some(outcome);
        node.summary = Some(summary);
        node.items = items;
        let visit = node.current_visit();
        visit.exit = code;
        visit.output = Some(output);
        self.count_live(scope, false);
        self.complete(row, program.group, state);
        self.pump()
    }

    pub fn denied(&mut self, path: &str) -> Vec<Action> {
        let Some(row) = self.program_row(path) else { return Vec::new() };
        if self.nodes[row].state != NodeState::Held { return Vec::new() }
        let group = self.programs.remove(&row).unwrap().group;
        self.nodes[row].outcome = Some("denied".into());
        self.nodes[row].summary = Some("Denied by the user".into());
        self.count_live(self.groups[group].scope, false);
        self.complete(row, group, NodeState::Failed);
        self.pump()
    }

    pub fn hold(&mut self, path: &str, cwd: &str) {
        let Some(row) = self.program_row(path) else { return };
        if self.nodes[row].state == NodeState::Held && self.nodes[row].pending.is_some() { return }
        self.nodes[row].pending = Some(self.programs[&row].invocation(cwd));
        self.nodes[row].state = NodeState::Held;
        self.log(Some(row), format!("{path} held for approval"));
    }

    pub fn held_exec(&self, path: &str) -> Option<&Exec> {
        let row = self.program_row(path)?;
        (self.nodes[row].state == NodeState::Held).then_some(&self.programs[&row].exec)
    }

    pub fn program_approved(&mut self, path: &str, by: &str) {
        let Some(row) = self.program_row(path) else { return };
        if self.nodes[row].approval.is_some() { return }
        self.nodes[row].approval = Some(format!("Approved by {by}"));
        self.nodes[row].approval_at = Some(self.clock);
        self.log(Some(row), format!("{path} approved by {by}"));
    }

    pub fn program_dispatched(&mut self, path: &str, cwd: &str) {
        let Some(row) = self.program_row(path) else { return };
        let node = &mut self.nodes[row];
        node.invocation = node.pending.take().filter(|exec| exec.cwd == cwd)
            .or_else(|| node.invocation.take().filter(|exec| exec.cwd == cwd))
            .or_else(|| Some(self.programs[&row].invocation(cwd)));
    }

    pub fn release(&mut self, path: &str) -> Vec<Action> {
        let Some(row) = self.program_row(path) else { return Vec::new() };
        if self.nodes[row].state != NodeState::Held { return Vec::new() }
        self.nodes[row].state = NodeState::Running;
        let program = self.programs.get_mut(&row).unwrap();
        if self.status == RunStatus::Paused {
            program.restart = true;
            Vec::new()
        } else {
            self.nodes[row].current_visit().started = self.clock;
            vec![Action::Exec(program.exec.clone())]
        }
    }

    fn program_row(&self, path: &str) -> Option<usize> {
        self.programs.iter().find_map(|(&row, program)| (program.exec.path == path).then_some(row))
    }

    pub(super) fn program_env(&self, scope: usize, path: &str, item: Option<&str>) -> Vec<(String, String)> {
        let context = &self.scopes[scope];
        let mut env = vec![
            ("JAM_RUN".into(), self.id.clone()), ("JAM_NODE".into(), path.into()), ("JAM_ITEM".into(), item.unwrap_or_default().into()),
        ];
        env.extend(context.args.iter().map(|(name, value)| (format!("JAM_ARG_{}", upper_snake(name)), value.clone())));
        for (node, progress) in self.graph(scope).nodes.iter().zip(&context.progress) {
            let Some(group) = progress.latest.map(|id| &self.groups[id]).filter(|g| g.remaining == 0) else { continue };
            let name = upper_snake(&node.id);
            env.push((format!("JAM_OUT_{name}_SUMMARY"), group.summary.clone()));
            env.push((format!("JAM_OUT_{name}_ITEMS"), group.items.join("\n")));
        }
        env
    }
}

fn exit_outcome<'a>(map: &'a BTreeMap<String, String>, outcomes: &'a [String], code: i32) -> Option<&'a str> {
    if map.is_empty() { return outcomes.get(usize::from(code != 0)).map(String::as_str) }
    map.get(&code.to_string()).or_else(|| map.iter().find_map(|(key, value)| (key.parse::<i32>() == Ok(code)).then_some(value)))
        .or_else(|| map.get("*")).or_else(|| outcomes.get(usize::from(code != 0))).map(String::as_str)
}

fn upper_snake(name: &str) -> String {
    name.chars().map(|ch| if ch.is_ascii_alphanumeric() { ch.to_ascii_uppercase() } else { '_' }).collect()
}

fn tail(stdout: &str, stderr: &str) -> String {
    let mut lines = [""; 20];
    let mut count = 0;
    let mut remaining: usize = 4096;
    for line in stderr.lines().rev().chain(stdout.lines().rev()).take(lines.len()) {
        let start = line.ceil_char_boundary(line.len().saturating_sub(remaining));
        lines[count] = &line[start..];
        count += 1;
        let bytes = line.len() - start;
        if start > 0 || bytes >= remaining { break }
        remaining -= bytes + 1;
    }
    lines[..count].reverse();
    lines[..count].join("\n")
}
