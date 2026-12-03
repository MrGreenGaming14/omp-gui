use biscuit_auth::builder::{Term, int, string};
use omgui_core::{Dom, ElementKind, NodeId, attr};
use omgui_util::error::{Errc, Result, fail};
use serde::{Deserialize, Serialize};
use std::collections::BTreeSet;

omgui_util::str_enum! {
    pub Action {
        View => "view",
        Suggest => "suggest",
        Drive => "drive",
        Fork => "fork",
        Read => "read",
        Write => "write",
        Exec => "exec",
        Submit => "submit",
        Approve => "approve",
        Run => "run",
        Handoff => "handoff",
    }
}

impl Action {
    const fn implied(self) -> &'static [Action] {
        match self {
            Action::Drive => &[Action::Suggest, Action::View],
            Action::Suggest | Action::Fork => &[Action::View],
            Action::Write => &[Action::Read],
            Action::View | Action::Read | Action::Exec | Action::Submit | Action::Approve | Action::Run | Action::Handoff => &[],
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum Resource {
    Session { id: String },
    Prompt { session: String, turn: NodeId },
    Project { id: String },
    FutureSessions { after_ms: i64 },
    Ssh { host: String },
    Surface { uri: String },
    Sandbox,
    Folder { path: String },
    PersonalAgent,
    RunHistory { agent: String, run_id: String },
}

pub(crate) struct ResourceKind {
    pub name: &'static str,
    pub actions: &'static [Action],
    pub right: &'static str,
    covers: &'static str,
    pub build: fn(&[Term]) -> Option<Resource>,
}

const SESSION: &[Action] = &[Action::View, Action::Suggest, Action::Drive, Action::Fork];

pub(crate) const SANDBOX: &str = "node";
pub(crate) const PERSONAL_AGENT: &str = "node";

/// A separate, file-only history namespace; execution checkpoints never have writers.
pub const FILE_TREE_PREFIX: &str = "files-v1-";

pub fn is_file_tree(id: &str) -> bool {
    id.strip_prefix(FILE_TREE_PREFIX).is_some_and(|suffix|
        suffix.len() == 32 && suffix.bytes().all(|b| b.is_ascii_digit() || matches!(b, b'a'..=b'f')))
}

#[rustfmt::skip]
pub(crate) static KINDS: [ResourceKind; 10] = [
    ResourceKind { name: "session", actions: SESSION, right: "session_right", covers: "session(#0)",
        build: |v| Some(Resource::Session { id: text(v, 0)? }) },
    ResourceKind { name: "prompt", actions: SESSION, right: "prompt_right", covers: "session(#0), turn(#1)",
        build: |v| Some(Resource::Prompt { session: text(v, 0)?, turn: NodeId(u64::try_from(number(v, 1)?).ok()?) }) },
    ResourceKind { name: "project", actions: SESSION, right: "project_right", covers: "project(#0)",
        build: |v| Some(Resource::Project { id: text(v, 0)? }) },
    ResourceKind { name: "future sessions", actions: SESSION, right: "future_right", covers: "created($c), $c >= #0",
        build: |v| Some(Resource::FutureSessions { after_ms: number(v, 0)? }) },
    ResourceKind { name: "ssh", actions: &[Action::Read, Action::Write, Action::Exec], right: "ssh_right", covers: "ssh_host(#0)",
        build: |v| Some(Resource::Ssh { host: text(v, 0)? }) },
    ResourceKind { name: "surface", actions: &[Action::View, Action::Drive], right: "surface_right", covers: "surface(#0)",
        build: |v| Some(Resource::Surface { uri: text(v, 0)? }) },
    ResourceKind { name: "sandbox", actions: &[Action::Exec], right: "sandbox_right", covers: "sandbox(#0)",
        build: |_| Some(Resource::Sandbox) },
    ResourceKind { name: "folder", actions: &[Action::Read, Action::Write], right: "folder_right", covers: "folder(#0)",
        build: |v| Some(Resource::Folder { path: text(v, 0)? }) },
    ResourceKind { name: "personal agent", actions: &[Action::Read, Action::Submit, Action::Approve, Action::Run, Action::Handoff], right: "agent_right", covers: "personal_agent(#0)",
        build: |_| Some(Resource::PersonalAgent) },
    ResourceKind { name: "run history", actions: &[Action::Read, Action::Write], right: "history_right", covers: "run_history(#0, #1)",
        build: |v| Some(Resource::RunHistory { agent: text(v, 0)?, run_id: text(v, 1)? }) },
];

fn text(values: &[Term], i: usize) -> Option<String> { if let Some(Term::Str(s)) = values.get(i) { Some(s.clone()) } else { None } }

fn number(values: &[Term], i: usize) -> Option<i64> { if let Some(Term::Integer(n)) = values.get(i) { Some(*n) } else { None } }

impl ResourceKind {
    pub(crate) fn arity(&self) -> usize { self.covers.matches('#').count() }
    pub(crate) fn vars(&self) -> String { (0..self.arity()).map(|i| format!("$v{i}, ")).collect() }
    pub(crate) fn covers_with(&self, value: impl Fn(usize) -> String) -> String {
        (0..self.arity()).fold(self.covers.to_owned(), |body, i| body.replace(&format!("#{i}"), &value(i)))
    }
}

impl Resource {
    pub(crate) fn parts(&self) -> (&'static ResourceKind, Vec<Term>) {
        match self {
            Resource::Session { id } => (&KINDS[0], vec![string(id)]),
            Resource::Prompt { session, turn } => (&KINDS[1], vec![string(session), int(turn.0 as i64)]),
            Resource::Project { id } => (&KINDS[2], vec![string(id)]),
            Resource::FutureSessions { after_ms } => (&KINDS[3], vec![int(*after_ms)]),
            Resource::Ssh { host } => (&KINDS[4], vec![string(host)]),
            Resource::Surface { uri } => (&KINDS[5], vec![string(uri)]),
            Resource::Sandbox => (&KINDS[6], vec![string(SANDBOX)]),
            Resource::Folder { path } => (&KINDS[7], vec![string(path)]),
            Resource::PersonalAgent => (&KINDS[8], vec![string(PERSONAL_AGENT)]),
            Resource::RunHistory { agent, run_id } => (&KINDS[9], vec![string(agent), string(run_id)]),
        }
    }

    pub(crate) fn kind(&self) -> &'static ResourceKind { self.parts().0 }
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Scope {
    pub resource: Resource,
    pub actions: BTreeSet<Action>,
}

impl Scope {
    pub fn new(resource: Resource, actions: impl IntoIterator<Item = Action>) -> Result<Self> {
        let takes = resource.kind().actions;
        let mut set = BTreeSet::new();
        for action in actions {
            set.insert(action);
            set.extend(action.implied().iter().filter(|implied| takes.contains(implied)));
        }
        let scope = Self { resource, actions: set };
        scope.validate()?;
        Ok(scope)
    }

    pub(crate) fn validate(&self) -> Result<()> {
        let kind = self.resource.kind();
        if self.actions.is_empty() {
            return fail(Errc::InvalidArgument, "a scope needs at least one action");
        }
        if let Some(action) = self.actions.iter().find(|a| !kind.actions.contains(a)) {
            return fail(Errc::InvalidArgument, format!("{} grants don't support `{action}`", kind.name));
        }
        match &self.resource {
            Resource::Prompt { turn, .. } if i64::try_from(turn.0).is_err() => fail(Errc::InvalidArgument, format!("node id {turn} doesn't fit a grant")),
            Resource::Folder { path } if !folder_ancestors(path).is_some_and(|a| a.last() == Some(path)) => {
                fail(Errc::InvalidArgument, format!("a folder grant needs a normalized absolute path, got {path:?}"))
            }
            Resource::RunHistory { agent, run_id }
                if agent.len() != 64 || !agent.bytes().all(|c| c.is_ascii_digit() || matches!(c, b'a'..=b'f')) || run_id.is_empty() =>
            {
                fail(Errc::InvalidArgument, "a run history grant needs a canonical agent public key and a nonempty run ID")
            }
            Resource::RunHistory { run_id, .. } if self.actions.contains(&Action::Write) && !is_file_tree(run_id) =>
                fail(Errc::InvalidArgument, "execution history grants don't support `write`; select a file workspace"),
            _ => Ok(()),
        }
    }
}

pub(crate) fn folder_ancestors(path: &str) -> Option<Vec<String>> {
    use std::path::{Component, Path, PathBuf};
    let path = Path::new(path);
    let mut out = Vec::new();
    let mut current = PathBuf::new();
    for component in path.components() {
        match component {
            Component::Prefix(prefix) => current.push(prefix.as_os_str()),
            Component::RootDir | Component::Normal(_) => {
                current.push(component.as_os_str());
                out.push(current.to_string_lossy().into_owned());
            }
            Component::CurDir | Component::ParentDir => return None,
        }
    }
    path.is_absolute().then_some(out)
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SessionFacts {
    pub id: String,
    pub created_ms: i64,
    pub project: Option<String>,
}

impl SessionFacts {
    pub fn from_dom(dom: &Dom) -> Option<Self> {
        let root = dom.root()?;
        let project = root.str_attr(attr::PROJECT).map(str::to_owned);
        Some(Self { id: root.str_attr(attr::ID)?.to_owned(), created_ms: root.int_attr(attr::CREATED)?, project })
    }
}

pub fn turn_of(dom: &Dom, node: NodeId) -> Option<NodeId> {
    if dom.get(node)?.kind == ElementKind::Turn {
        return Some(node);
    }
    dom.ancestors(node).find(|n| n.kind == ElementKind::Turn).map(|n| n.id)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Target<'a> {
    Session { session: &'a SessionFacts, turn: Option<NodeId> },
    Ssh { host: &'a str },
    Surface { uri: &'a str },
    Sandbox,
    Folder { path: &'a str },
    PersonalAgent,
    RunHistory { agent: &'a str, run_id: &'a str },
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Request<'a> {
    pub action: Action,
    pub target: Target<'a>,
}

impl<'a> Request<'a> {
    pub fn session(action: Action, session: &'a SessionFacts) -> Self { Self { action, target: Target::Session { session, turn: None } } }
    pub fn turn(action: Action, session: &'a SessionFacts, turn: NodeId) -> Self {
        Self { action, target: Target::Session { session, turn: Some(turn) } }
    }
    pub fn ssh(action: Action, host: &'a str) -> Self { Self { action, target: Target::Ssh { host } } }
    pub fn surface(action: Action, uri: &'a str) -> Self { Self { action, target: Target::Surface { uri } } }
    pub fn sandbox(action: Action) -> Self { Self { action, target: Target::Sandbox } }
    pub fn folder(action: Action, path: &'a str) -> Self { Self { action, target: Target::Folder { path } } }
    pub fn personal_agent(action: Action) -> Self { Self { action, target: Target::PersonalAgent } }
    pub fn run_history(action: Action, agent: &'a str, run_id: &'a str) -> Self { Self { action, target: Target::RunHistory { agent, run_id } } }
}
