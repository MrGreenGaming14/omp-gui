use crate::value::{Value, ValueType};
use omgui_util::error::{Errc, Result, fail};
use serde::{Deserialize, Serialize};

pub const SCHEMA_VERSION: u32 = 1;

pub const TEXT: &str = "#text";

pub const EXTENSION_PREFIX: &str = "x-";

macro_rules! schema {
    (
        enums { $($enum_name:ident { $($variant:ident => $text:literal),+ $(,)? })* }
        attrs { $($attr:ident = $attr_name:literal),* $(,)? }
        $($kind:ident = $tag:literal under $parents:tt $(, open = $open:literal)? {
            $($q:ident $name:ident : $ty:ident $(($enum:ident))?),* $(,)?
        })*
    ) => {
        $(
            omgui_util::str_enum! { pub $enum_name { $($variant => $text),+ } }
            impl From<$enum_name> for Value {
                fn from(v: $enum_name) -> Self { Value::Str(v.as_str().to_owned()) }
            }
        )*

        pub mod attr { $(pub const $attr: &str = $attr_name;)* }

        #[derive(Copy, Clone, Debug, Eq, PartialEq, Hash, Serialize, Deserialize)]
        pub enum ElementKind { $($kind),* }

        impl ElementKind {
            pub const ALL: &'static [ElementKind] = &[$(ElementKind::$kind),*];

            pub const fn as_str(self) -> &'static str {
                match self { $(ElementKind::$kind => $tag),* }
            }

            pub fn parse(text: &str) -> Option<Self> {
                match text { $($tag => Some(ElementKind::$kind),)* _ => None }
            }

            pub fn spec(self) -> &'static ElementSpec {
                #[allow(unused_imports)]
                use ElementKind::*;
                match self {$(
                    $kind => {
                        static SPEC: ElementSpec = ElementSpec {
                            kind: $kind,
                            parents: schema!(@parents $parents),
                            attrs: &[$(AttrSpec {
                                name: attr::$name,
                                ty: ValueType::$ty,
                                required: schema!(@req $q),
                                values: { let _v: &[&str] = &[]; $(let _v = $enum::VALUES;)? _v },
                            }),*],
                            open: { let _o = false; $(let _o = $open;)? _o },
                        };
                        &SPEC
                    }
                )*}
            }
        }
    };
    (@parents *) => { ElementKind::ALL };
    (@parents [$($p:ident),*]) => { &[$($p),*] };
    (@req req) => { true };
    (@req opt) => { false };
}

schema! {
    enums {
        Role { User => "user", Assistant => "assistant", System => "system" }
        MessageKind { Text => "text", Thinking => "thinking", Warning => "warning" }
        MessageStatus { Streaming => "streaming", Done => "done", Error => "error", Cancelled => "cancelled" }
        TurnStatus { Running => "running", Waiting => "waiting", Done => "done", Error => "error", Cancelled => "cancelled" }
        CallStatus { Pending => "pending", Running => "running", Done => "done", Error => "error", Cancelled => "cancelled" }
        DecisionKind { Approval => "approval", Question => "question", Plan => "plan", Form => "form" }
        DecisionStatus { Waiting => "waiting", Answered => "answered", Expired => "expired", Cancelled => "cancelled" }
        JobKind { Shell => "shell", Subagent => "subagent" }
        JobStatus { Running => "running", Done => "done", Error => "error", Cancelled => "cancelled" }
        TodoState { Pending => "pending", InProgress => "in_progress", Blocked => "blocked", Done => "done", Cancelled => "cancelled" }
        SurfaceMode { Pixel => "pixel", Document => "document" }
        SurfaceStatus { Open => "open", Closed => "closed" }
        SessionMode { Normal => "normal", Plan => "plan" }
    }
    attrs {
        ID = "id", SCHEMA = "schema", HARNESS = "harness", PROJECT = "project", NODE = "node",
        CREATED = "created", TITLE = "title", CWD = "cwd", MODEL = "model", ROLE = "role",
        MODEL_ROLE = "model_role", EFFORT = "effort", MODE = "mode", PARENT_SESSION = "parent_session",
        PARENT_CALL = "parent_call", DELEGATED_ACCESS = "delegated_access", FORKED_AT = "forked_at", NATIVE_ID = "native_id", EXCLUDED = "excluded", STATUS = "status",
        STARTED = "started", ENDED = "ended", KIND = "kind", TOOL = "tool", CALL_ID = "call_id",
        FORMAT = "format", IS_ERROR = "is_error", TRUNCATED = "truncated", DELEGATION_DETACHED = "delegation_detached", RESULT_ACKNOWLEDGED = "result_acknowledged", WAITING_FOR_INPUT = "waiting_for_input", INPUT_TOKENS = "input_tokens",
        OUTPUT_TOKENS = "output_tokens", CACHE_READ_TOKENS = "cache_read_tokens",
        CACHE_WRITE_TOKENS = "cache_write_tokens", COST = "cost", DURATION_MS = "duration_ms", TOTAL_TOKENS = "total_tokens", CONTEXT_TOKENS = "context_tokens", CONTEXT_WINDOW = "context_window",
        OPTIONS = "options", MULTI = "multi", ANSWER = "answer", BY = "by", REASON = "reason",
        CALL = "call", DEFAULT = "default", TIMEOUT_MS = "timeout_ms", REQUEST_ID = "request_id",
        FIELDS = "fields", COMMAND = "command", SESSION = "session", AGENT = "agent",
        EXIT_CODE = "exit_code", STATE = "state", PHASE = "phase", URI = "uri", NAME = "name",
        WIDTH = "width", HEIGHT = "height", SERVER = "server", COVERS = "covers",
        TOKENS_BEFORE = "tokens_before", SOURCE_SEQ = "source_seq", STALE = "stale",
        DECISIONS = "decisions", FILES = "files", OPEN_ITEMS = "open_items", POINTERS = "pointers",
        TYPE = "type", RAW = "raw", TODO_SERIES = "x-omgui-todo-series",
        EDITOR_FILES = "x-omgui-editor-files", PENDING_REWIND = "x-omgui-pending-rewind",
        CURRENT_TOOL = "x-job-current-tool", CANCELLABLE = "x-job-cancellable",
        RUN_DETAILS = "x-omgui-host-agent-run",
        READ = "read", MENTIONS = "mentions", MEMBERS = "members", EDITED = "edited", RECORD = "record", LAYOUT = "layout",
        APPROVED = "approved",
        PERMISSIONS = "permissions",
        JAM_SETTINGS = "jam_settings",
        RUN = "run", ORIGIN = "origin",
    }
    Session = "session" under [] {
        req ID: Str, req HARNESS: Str, req NODE: Str, req CREATED: Int, opt SCHEMA: Int, opt PROJECT: Str,
        opt TITLE: Str, opt CWD: Str, opt MODEL: Str, opt MODEL_ROLE: Str, opt EFFORT: Str,
        opt MODE: Str(SessionMode), opt PARENT_SESSION: Str, opt PARENT_CALL: Int, opt DELEGATED_ACCESS: Str, opt DELEGATION_DETACHED: Bool, opt FORKED_AT: Int, opt NATIVE_ID: Str,
        opt EXCLUDED: Bool, opt STATUS: Str,
    }
    Turn = "turn" under [Session] {
        opt ID: Str, opt STATUS: Str(TurnStatus), opt STARTED: Int, opt ENDED: Int,
    }
    Message = "message" under [Turn, Session] {
        req ROLE: Str(Role), opt KIND: Str(MessageKind), opt ID: Str, opt MODEL: Str,
        opt STATUS: Str(MessageStatus), opt BY: Str,
    }
    Call = "call" under [Turn] {
        req TOOL: Str, opt STATUS: Str(CallStatus), opt CALL_ID: Str, opt TITLE: Str, opt STARTED: Int,
        opt ENDED: Int,
    }
    Input = "input" under [Call] { opt FORMAT: Str }
    Result = "result" under [Call] { opt FORMAT: Str, opt IS_ERROR: Bool, opt TRUNCATED: Bool }
    Usage = "usage" under [Call, Message, Turn, Job] {
        opt INPUT_TOKENS: Int, opt OUTPUT_TOKENS: Int, opt CACHE_READ_TOKENS: Int, opt CACHE_WRITE_TOKENS: Int,
        opt COST: Float, opt DURATION_MS: Int, opt MODEL: Str, opt TOTAL_TOKENS: Int,
    }
    Decision = "decision" under [Turn, Call, Session] {
        req KIND: Str(DecisionKind), opt STATUS: Str(DecisionStatus), opt TITLE: Str, opt OPTIONS: List,
        opt MULTI: Bool, opt ANSWER: List, opt BY: Str, opt REASON: Str, opt CALL: Int, opt DEFAULT: List,
        opt TIMEOUT_MS: Int, opt REQUEST_ID: Str, opt FIELDS: Str, opt CREATED: Int, opt ENDED: Int, opt HARNESS: Str,
    }
    Job = "job" under [Turn, Call, Session] {
        req KIND: Str(JobKind), opt STATUS: Str(JobStatus), opt ID: Str, opt TITLE: Str, opt COMMAND: Str,
        opt SESSION: Str, opt AGENT: Str, opt HARNESS: Str, opt MODEL: Str, opt REQUEST_ID: Str, opt DELEGATED_ACCESS: Str, opt EXIT_CODE: Int, opt CALL: Int, opt STARTED: Int, opt ENDED: Int,
        opt TRUNCATED: Bool, opt DELEGATION_DETACHED: Bool, opt RESULT_ACKNOWLEDGED: Bool, opt WAITING_FOR_INPUT: Bool,
        opt CURRENT_TOOL: Str, opt CANCELLABLE: Bool, opt CONTEXT_TOKENS: Int, opt CONTEXT_WINDOW: Int,
        opt RUN_DETAILS: Str,
    }
    Todo = "todo" under [Turn, Session] { opt STATE: Str(TodoState), opt ID: Str, opt PHASE: Str, opt TODO_SERIES: Str, opt ORIGIN: Str }
    Surface = "surface" under [Turn, Call, Session] {
        req URI: Str, req MODE: Str(SurfaceMode), opt NAME: Str, opt WIDTH: Int, opt HEIGHT: Int,
        opt SERVER: Str, opt STATUS: Str(SurfaceStatus),
    }
    Compaction = "compaction" under [Session] {
        opt COVERS: List, opt TOKENS_BEFORE: Int, opt MODEL: Str, opt CREATED: Int,
        opt STATUS: Str(JobStatus), opt REASON: Str,
    }
    Digest = "digest" under [Session] {
        req SOURCE_SEQ: Int, opt STALE: Bool, opt DECISIONS: List, opt FILES: List, opt OPEN_ITEMS: List,
        opt POINTERS: List, opt MODEL: Str, opt CREATED: Int,
    }
    Ext = "ext" under *, open = true { req HARNESS: Str, opt TYPE: Str }
    Board = "board" under [] { req ID: Str, req CREATED: Int, opt APPROVED: List, opt PERMISSIONS: Str, opt JAM_SETTINGS: Str }
    Member = "member" under [Board] { req SESSION: Str, req NAME: Str, opt STATUS: Str, opt STATE: Str, opt READ: List, opt CREATED: Int, opt NODE: Str, opt RUN: Str }
    Channel = "channel" under [Board] { req NAME: Str, opt MEMBERS: List, opt BY: Str, opt CREATED: Int, opt ORIGIN: Str }
    Post = "post" under [Channel] { req ID: Str, req TITLE: Str, req BY: Str, opt MENTIONS: List, opt CREATED: Int, opt EDITED: Int }
    Reply = "reply" under [Post] { req ID: Str, req BY: Str, opt MENTIONS: List, opt CREATED: Int, opt EDITED: Int }
    Run = "run" under [Board] { req ID: Str, req NAME: Str, opt RECORD: Str, opt CREATED: Int, opt LAYOUT: Str }
}

/// Adapters can use the x-omgui-host- namespace for new private journal attributes.
/// Keep existing wire names here so older journals receive the same protection.
pub mod native_attr {
    macro_rules! existing {
        ($($id:ident = $key:literal),+ $(,)?) => {
            $(pub const $id: &str = $key;)+
            pub(super) fn contains(name: &str) -> bool { matches!(name, $($id)|+) }
        };
    }
    existing! {
        CLAUDE_FORK = "x-claude-recovery-fork",
        CLAUDE_RESET = "x-claude-rewind-reset",
        CLAUDE_RESUME_AT = "x-claude-resume-at",
        CLAUDE_UUID = "x-claude-uuid",
        OMP_ENTRY = "x-omp-entry",
        OMP_GOAL_BUDGET = "x-goal-budget",
        OMP_GOAL_OBJECTIVE = "x-goal-objective",
        OMP_GOAL_STATUS = "x-goal-status",
        OMP_GOAL_TOKENS = "x-goal-tokens",
        OMP_SESSION_FILE = "x-omp-session-file",
        OMP_REWIND_ENTRY = "x-rewind-entry",
        OPENCODE_MESSAGE = "x-message",
        OPENCODE_PART = "x-part",
        OPENCODE_RESIDUAL = "x-oc",
        OPENCODE_CHILD_SESSION = "x-native-session",
        OPENCODE_REVERT = "x-revert",
    }
}

pub fn is_host_only_attr(name: &str) -> bool {
    matches!(name, attr::NATIVE_ID | attr::EDITOR_FILES | attr::PENDING_REWIND | attr::RUN_DETAILS) || native_attr::contains(name) || name.starts_with("x-omgui-host-")
}

/// Turn and message IDs identify native transcript checkpoints. Session IDs are public.
pub fn is_host_only_field(kind: ElementKind, name: &str) -> bool {
    is_host_only_attr(name) || (name == attr::ID && matches!(kind, ElementKind::Turn | ElementKind::Message))
}

/// Fields a reader outside the owning session may see.
pub fn is_shared_field(kind: ElementKind, name: &str, whole_session: bool) -> bool {
    match kind {
        ElementKind::Session => matches!(name, attr::ID | attr::SCHEMA | attr::HARNESS | attr::NODE | attr::CREATED)
            || (whole_session && name == attr::TITLE),
        _ => !is_host_only_field(kind, name),
    }
}

impl From<ElementKind> for Value {
    fn from(v: ElementKind) -> Self {
        Value::Str(v.as_str().to_owned())
    }
}

impl std::fmt::Display for ElementKind {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(self.as_str())
    }
}

pub mod answer {
    pub const ALLOW_ONCE: &str = "allow_once";
    pub const ALLOW_SESSION: &str = "allow_session";
    pub const DENY: &str = "deny";
    pub const APPROVE: &str = "approve";
    pub const EDIT: &str = "edit";
    pub const REJECT: &str = "reject";
}

#[derive(Debug)]
pub struct AttrSpec {
    pub name: &'static str,
    pub ty: ValueType,
    pub required: bool,
    pub values: &'static [&'static str],
}

#[derive(Debug)]
pub struct ElementSpec {
    pub kind: ElementKind,
    pub parents: &'static [ElementKind],
    pub attrs: &'static [AttrSpec],
    pub open: bool,
}

impl ElementSpec {
    pub fn attr(&self, name: &str) -> Option<&'static AttrSpec> {
        self.attrs.iter().find(|a| a.name == name)
    }

    fn unknown(&self, name: &str) -> Result<()> {
        match self.open || name.starts_with(EXTENSION_PREFIX) {
            true => Ok(()),
            false => fail(Errc::InvalidArgument, format!("<{}> has no attribute `{name}`", self.kind)),
        }
    }
}

fn required(kind: ElementKind, name: &str) -> Result<()> {
    fail(Errc::InvalidArgument, format!("<{kind}> requires attribute `{name}`"))
}

pub fn validate_insert<'a>(
    parent: Option<ElementKind>,
    kind: ElementKind,
    attrs: impl IntoIterator<Item = (&'a str, &'a Value)> + Clone,
) -> Result<()> {
    let spec = kind.spec();
    if !parent.map_or(spec.parents.is_empty(), |p| spec.parents.contains(&p)) {
        let under = parent.map_or("the document".to_owned(), |p| format!("<{p}>"));
        return fail(Errc::InvalidArgument, format!("<{kind}> can't sit under {under}"));
    }
    for (name, value) in attrs.clone() {
        validate_attr(spec, name, value)?;
    }
    match spec.attrs.iter().find(|a| a.required && !attrs.clone().into_iter().any(|(n, _)| n == a.name)) {
        Some(missing) => required(kind, missing.name),
        None => Ok(()),
    }
}

pub fn validate_set(kind: ElementKind, name: &str, value: Option<&Value>) -> Result<()> {
    let spec = kind.spec();
    match (name == TEXT, value) {
        (true, None | Some(Value::Str(_))) => Ok(()),
        (true, Some(_)) => fail(Errc::InvalidArgument, format!("`{TEXT}` takes a string")),
        (false, Some(value)) => validate_attr(spec, name, value),
        (false, None) => match spec.attr(name) {
            Some(a) if a.required => required(kind, a.name),
            Some(_) => Ok(()),
            None => spec.unknown(name),
        },
    }
}

fn validate_attr(spec: &ElementSpec, name: &str, value: &Value) -> Result<()> {
    let kind = spec.kind;
    let Some(attr) = spec.attr(name) else { return spec.unknown(name) };
    let got = value.value_type();
    if got != attr.ty {
        return fail(Errc::InvalidArgument, format!("<{kind} {name}> expects {:?}, got {got:?}", attr.ty));
    }
    match value {
        Value::Str(text) if !attr.values.is_empty() && !attr.values.contains(&text.as_str()) => {
            fail(Errc::InvalidArgument, format!("<{kind} {name}> doesn't allow `{text}`"))
        }
        _ => Ok(()),
    }
}
