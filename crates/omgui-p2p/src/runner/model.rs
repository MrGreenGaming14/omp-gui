use std::collections::HashSet;

use omgui_util::error::{Errc, Error, Result};
use prost::{Message, Oneof};

use crate::source;
use crate::{HistoryHash, NodeId, wire};

const MAX_ITEMS: usize = 64;
const MAX_ID_BYTES: usize = 1024;
const MAX_LABEL_BYTES: usize = 128;
const MAX_EFFECT_BYTES: usize = 256;
const MAX_REASON_BYTES: usize = 4096;
wire::messages! {
    /// An exact input revision from agent history or a source-only file's owner.
    InputPin {
        #[prost(string, tag = "1")] run_id: String,
        #[prost(bytes = "vec", tag = "2")] commit: Vec<u8>,
        #[prost(bytes = "vec", tag = "3")] source: Vec<u8>,
    }
    /// Requirements and semantic effects of a managed run, fixed before placement.
    TaskSpec {
        #[prost(string, tag = "1")] adapter: String,
        #[prost(string, tag = "2")] model: String,
        #[prost(string, repeated, tag = "3")] tools: Vec<String>,
        #[prost(uint64, tag = "4")] memory_bytes: u64,
        #[prost(uint64, tag = "5")] disk_bytes: u64,
        #[prost(message, repeated, tag = "6")] inputs: Vec<InputPin>,
        /// Lowercase, slash-separated semantic resource labels. Empty means exclusive.
        #[prost(string, repeated, tag = "7")] effects: Vec<String>,
    }
    /// Capabilities and capacity explicitly offered to a single personal agent.
    RunnerProfile {
        #[prost(string, repeated, tag = "1")] adapters: Vec<String>,
        #[prost(string, repeated, tag = "2")] models: Vec<String>,
        #[prost(string, repeated, tag = "3")] tools: Vec<String>,
        #[prost(uint64, tag = "4")] memory_bytes: u64,
        #[prost(uint64, tag = "5")] disk_bytes: u64,
        #[prost(uint32, tag = "6")] slots: u32,
        #[prost(int64, tag = "7")] awake_until_ms: i64,
    }
    ResumePoint {
        #[prost(string, tag = "1")] attempt_id: String,
        #[prost(bytes = "vec", tag = "2")] checkpoint: Vec<u8>,
        #[prost(bytes = "vec", tag = "3")] source: Vec<u8>,
    }
    ManagedAssignment {
        #[prost(string, tag = "1")] text: String,
        #[prost(message, optional, tag = "2")] spec: Option<TaskSpec>,
        #[prost(message, optional, tag = "3")] resume: Option<ResumePoint>,
    }
    Probe {
        #[prost(string, tag = "1")] run_id: String,
        #[prost(message, optional, tag = "2")] spec: Option<TaskSpec>,
        #[prost(message, optional, tag = "3")] resume: Option<ResumePoint>,
    }
    Bid {
        #[prost(uint64, tag = "1")] missing_bytes: u64,
        #[prost(int64, tag = "2")] awake_until_ms: i64,
        #[prost(uint32, tag = "3")] slots: u32,
        #[prost(string, tag = "4")] reason: String,
        #[prost(uint64, tag = "5")] memory_bytes: u64,
        #[prost(uint64, tag = "6")] disk_bytes: u64,
    }
    RunState {
        #[prost(string, tag = "1")] run_id: String,
        #[prost(enumeration = "RunPhase", tag = "2")] phase: i32,
        #[prost(bytes = "vec", tag = "3")] runner: Vec<u8>,
        #[prost(string, tag = "4")] attempt_id: String,
        #[prost(bytes = "vec", tag = "5")] checkpoint: Vec<u8>,
        #[prost(string, tag = "6")] reason: String,
        #[prost(string, tag = "7")] last_step: String,
        #[prost(int64, tag = "8")] confirmed_ms: i64,
        #[prost(bool, tag = "9")] uncertain: bool,
        #[prost(bool, optional, tag = "10")] reachable: Option<bool>,
    }
    RunAttempt {
        #[prost(string, tag = "1")] run_id: String,
        #[prost(string, tag = "2")] attempt_id: String,
    }
    EndAttempt {
        #[prost(string, tag = "1")] run_id: String,
        #[prost(string, tag = "2")] attempt_id: String,
        #[prost(bytes = "vec", tag = "3")] checkpoint: Vec<u8>,
        #[prost(string, tag = "4")] reason: String,
        #[prost(bool, tag = "5")] completed: bool,
        #[prost(bool, tag = "6")] uncertain: bool,
    }
    /// Explicit authorization to move a stopped attempt from one exact checkpoint.
    Handoff {
        #[prost(string, tag = "1")] run_id: String,
        #[prost(string, tag = "2")] previous: String,
        #[prost(bytes = "vec", tag = "3")] checkpoint: Vec<u8>,
        #[prost(bytes = "vec", tag = "4")] target: Vec<u8>,
        #[prost(bytes = "vec", tag = "5")] source: Vec<u8>,
    }
}

wire::messages! {
    /// Definitive refusal of an unstarted, addressed source-only assignment by its owner.
    SourceDecline {
        #[prost(string, tag = "1")] run_id: String,
        #[prost(string, tag = "2")] attempt_id: String,
        #[prost(message, optional, tag = "3")] pin: Option<InputPin>,
        #[prost(string, tag = "4")] reason: String,
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, prost::Enumeration)]
#[repr(i32)]
pub enum RunPhase {
    Waiting = 0,
    Assigned = 1,
    Running = 2,
    Stopped = 3,
    Completed = 4,
}

#[derive(Clone, PartialEq, Oneof)]
pub enum RunnerOp {
    #[prost(message, tag = "1")]
    Probe(Probe),
    #[prost(message, tag = "2")]
    Ping(()),
    #[prost(string, tag = "3")]
    Status(String),
    #[prost(message, tag = "4")]
    Handoff(Handoff),
    #[prost(message, tag = "5")]
    Begin(RunAttempt),
    #[prost(message, tag = "6")]
    End(EndAttempt),
    /// An owner-only probe. Older runners cannot bid on this operation.
    #[prost(message, tag = "7")]
    ProbeSource(Probe),
    #[prost(string, tag = "8")]
    SummarizeSource(String),
    #[prost(message, tag = "9")]
    DeclineSource(SourceDecline),
}

fn invalid(msg: &'static str) -> Error { Error::new(Errc::InvalidArgument, msg) }

pub(crate) fn key(bytes: &[u8]) -> Result<NodeId> {
    bytes.try_into().ok().and_then(|bytes| NodeId::from_bytes(bytes).ok()).ok_or_else(|| invalid("invalid runner node key"))
}

pub(crate) fn hash(bytes: &[u8]) -> Result<HistoryHash> {
    bytes.try_into().map_err(|_| invalid("invalid runner checkpoint digest"))
}

fn label(s: &str, max: usize) -> bool {
    s.len() <= max && !s.trim().is_empty() && !s.chars().any(char::is_control)
}

fn id(s: &str) -> Result<()> {
    if label(s, MAX_ID_BYTES) { Ok(()) } else { Err(invalid("invalid run or attempt ID")) }
}

fn effect(s: &str) -> bool {
    s.len() <= MAX_EFFECT_BYTES
        && s.split('/').all(|part| {
            !matches!(part, "" | "." | "..")
                && part.bytes().all(|b| b.is_ascii_lowercase() || b.is_ascii_digit() || matches!(b, b'-' | b'_' | b'.' | b'@'))
        })
}

pub(crate) fn executable_run_id(s: &str) -> Result<()> {
    id(s)?;
    if source::is_source(s) || s.starts_with(omgui_trust::FILE_TREE_PREFIX) {
        return Err(invalid("file scopes cannot be executed"));
    }
    Ok(())
}

fn list(items: &[String], valid: impl Fn(&str) -> bool, message: &'static str) -> Result<()> {
    if items.len() > MAX_ITEMS { return Err(invalid(message)); }
    let mut seen = HashSet::with_capacity(items.len());
    if items.iter().any(|s| !valid(s) || !seen.insert(s.as_str())) { return Err(invalid(message)); }
    Ok(())
}

pub(crate) fn effects_overlap(a: &[String], b: &[String]) -> bool {
    let descendant = |child: &str, parent: &str| child.strip_prefix(parent).is_some_and(|suffix| suffix.starts_with('/'));
    a.is_empty() || b.is_empty() || a.iter().any(|x| b.iter().any(|y| x == y || descendant(x, y) || descendant(y, x)))
}

impl TaskSpec {
    pub(crate) fn validate(&self) -> Result<()> {
        if !label(&self.adapter, MAX_LABEL_BYTES) || !label(&self.model, MAX_LABEL_BYTES) { return Err(invalid("task needs an adapter and model")); }
        list(&self.tools, |s| label(s, MAX_LABEL_BYTES), "invalid or duplicate task tool")?;
        list(&self.effects, effect, "invalid or duplicate task effect key")?;
        if self.inputs.len() > MAX_ITEMS { return Err(invalid("too many pinned task inputs")); }
        self.source_owner()?;
        let mut seen = HashSet::with_capacity(self.inputs.len());
        for input in &self.inputs {
            id(&input.run_id)?;
            if input.run_id.starts_with(omgui_trust::FILE_TREE_PREFIX) { return Err(invalid("file trees are not executable inputs")); }
            let commit = hash(&input.commit)?;
            key(&input.source)?;
            if !seen.insert((input.run_id.as_str(), commit)) { return Err(invalid("duplicate pinned task input")); }
        }
        Ok(())
    }

    pub(crate) fn source_owner(&self) -> Result<Option<NodeId>> {
        let Some(pin) = self.inputs.iter().find(|pin| source::is_source(&pin.run_id)) else { return Ok(None); };
        if self.inputs.len() != 1 { return Err(invalid("a source-only file cannot be combined with other inputs")); }
        source::owner_and_id(pin).map(|(owner, _)| Some(owner))
    }
}

impl RunnerProfile {
    pub(crate) fn validate(&self) -> Result<()> {
        for names in [&self.adapters, &self.models, &self.tools] {
            list(names, |s| label(s, MAX_LABEL_BYTES), "invalid or duplicate runner capability")?;
        }
        if self.awake_until_ms < 0 { return Err(invalid("invalid runner wake horizon")); }
        Ok(())
    }

    pub(crate) fn blocker(&self, spec: &TaskSpec, now_ms: i64) -> Option<&'static str> {
        if self.awake_until_ms <= now_ms { Some("runner is not awake") }
        else if !self.adapters.contains(&spec.adapter) { Some("runner lacks the required adapter") }
        else if !self.models.contains(&spec.model) { Some("runner lacks the required model") }
        else if spec.tools.iter().any(|t| !self.tools.contains(t)) { Some("runner lacks a required tool") }
        else if self.memory_bytes < spec.memory_bytes { Some("runner has insufficient memory") }
        else if self.disk_bytes < spec.disk_bytes { Some("runner has insufficient disk space") }
        else if self.slots == 0 { Some("runner has no free slot") }
        else { None }
    }
}

impl ResumePoint {
    fn validate(&self) -> Result<()> {
        id(&self.attempt_id)?;
        hash(&self.checkpoint)?;
        key(&self.source)?;
        Ok(())
    }
}

fn plan(spec: Option<&TaskSpec>, resume: Option<&ResumePoint>) -> Result<()> {
    spec.ok_or_else(|| invalid("managed work requires a task spec"))?.validate()?;
    if let Some(resume) = resume { resume.validate()?; }
    Ok(())
}

impl ManagedAssignment {
    pub(crate) fn validate(&self) -> Result<()> {
        if self.text.is_empty() || self.text.len() > wire::MAX_FRAME_SIZE { return Err(invalid("invalid managed assignment text")); }
        plan(self.spec.as_ref(), self.resume.as_ref())
    }

    pub(crate) fn validate_delivery(&self, run_id: &str, attempt_id: &str) -> Result<()> {
        executable_run_id(run_id)?;
        id(attempt_id)?;
        if self.resume.as_ref().is_some_and(|resume| resume.attempt_id == attempt_id) {
            return Err(invalid("an assignment cannot resume its own attempt"));
        }
        self.validate()
    }
}

impl Probe {
    pub(crate) fn validate(&self) -> Result<()> {
        executable_run_id(&self.run_id)?;
        plan(self.spec.as_ref(), self.resume.as_ref())
    }
}

impl Bid {
    pub(crate) fn validate(&self) -> Result<()> {
        if self.awake_until_ms < 0 || self.reason.len() > MAX_REASON_BYTES || (self.reason.is_empty() && (self.awake_until_ms == 0 || self.slots == 0)) {
            return Err(invalid("invalid runner bid"));
        }
        Ok(())
    }
}

impl RunState {
    pub(crate) fn validate(&self) -> Result<()> {
        executable_run_id(&self.run_id)?;
        let phase = RunPhase::try_from(self.phase).map_err(|_| invalid("invalid runner phase"))?;
        if self.confirmed_ms < 0 || self.reason.len() > MAX_REASON_BYTES || self.last_step.len() > MAX_ID_BYTES {
            return Err(invalid("invalid run state"));
        }
        if phase == RunPhase::Waiting {
            if !self.runner.is_empty() || !self.attempt_id.is_empty() || !self.checkpoint.is_empty() || self.reachable.is_some() || self.uncertain {
                return Err(invalid("waiting run cannot have an attempt"));
            }
            return Ok(());
        }
        key(&self.runner)?;
        id(&self.attempt_id)?;
        if self.uncertain && phase != RunPhase::Stopped { return Err(invalid("only a stopped attempt can be uncertain")); }
        if !self.checkpoint.is_empty() || (matches!(phase, RunPhase::Stopped | RunPhase::Completed) && !self.uncertain) {
            hash(&self.checkpoint)?;
        }
        Ok(())
    }
}

impl RunAttempt {
    pub(crate) fn validate(&self) -> Result<()> {
        executable_run_id(&self.run_id)?;
        id(&self.attempt_id)
    }
}

impl EndAttempt {
    pub(crate) fn validate(&self) -> Result<()> {
        executable_run_id(&self.run_id)?;
        id(&self.attempt_id)?;
        if self.reason.len() > MAX_REASON_BYTES || (self.completed && self.uncertain) {
            return Err(invalid("invalid terminal runner outcome"));
        }
        if !self.uncertain || !self.checkpoint.is_empty() { hash(&self.checkpoint)?; }
        Ok(())
    }
}

impl Handoff {
    pub(crate) fn validate(&self) -> Result<()> {
        executable_run_id(&self.run_id)?;
        id(&self.previous)?;
        hash(&self.checkpoint)?;
        key(&self.target)?;
        key(&self.source)?;
        Ok(())
    }
}

impl SourceDecline {
    pub(crate) fn validate(&self) -> Result<()> {
        executable_run_id(&self.run_id)?;
        id(&self.attempt_id)?;
        let pin = self.pin.as_ref().ok_or_else(|| invalid("missing declined source pin"))?;
        source::owner_and_id(pin)?;
        hash(&pin.commit)?;
        if source::definitive_decline(&self.reason).is_none() { return Err(invalid("invalid source decline")); }
        Ok(())
    }
}

impl RunnerOp {
    pub(crate) fn validate(&self) -> Result<()> {
        match self {
            Self::Probe(p) | Self::ProbeSource(p) => {
                p.validate()?;
                let is_source = p.spec.as_ref().is_some_and(|spec| spec.inputs.first().is_some_and(|pin| source::is_source(&pin.run_id)));
                if is_source != matches!(self, Self::ProbeSource(_)) { return Err(invalid("incorrect runner probe for the input kind")); }
                Ok(())
            }
            Self::Ping(()) => Ok(()),
            Self::Status(run_id) => executable_run_id(run_id),
            Self::Handoff(h) => h.validate(),
            Self::Begin(a) => a.validate(),
            Self::End(e) => e.validate(),
            Self::SummarizeSource(id) if crate::protocols::attachments::valid_submission_id(id) => Ok(()),
            Self::SummarizeSource(_) => Err(invalid("invalid source submission ID")),
            Self::DeclineSource(decline) => decline.validate(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn task(effects: &[&str]) -> TaskSpec {
        TaskSpec { adapter: "native".into(), model: "local/model".into(), effects: effects.iter().map(|s| (*s).into()).collect(), ..Default::default() }
    }

    #[test]
    fn maestro_runner_effects_overlap_by_resource_not_string_prefix() {
        let mailbox = task(&["mail/alice@example.org"]);
        let thread = task(&["mail/alice@example.org/thread-17"]);
        let sibling = task(&["mail/alice@example.org/thread-170"]);
        let other = task(&["mail/bob@example.org", "repo/acme"]);
        let unknown = task(&[]);
        assert!(effects_overlap(&thread.effects, &thread.effects));
        assert!(effects_overlap(&mailbox.effects, &thread.effects));
        assert!(effects_overlap(&thread.effects, &mailbox.effects));
        assert!(!effects_overlap(&thread.effects, &sibling.effects));
        assert!(!effects_overlap(&mailbox.effects, &other.effects));
        assert!(effects_overlap(&mailbox.effects, &unknown.effects));
        assert!(effects_overlap(&unknown.effects, &other.effects));
    }

    #[test]
    fn maestro_runner_rejects_noncanonical_or_duplicate_effects() {
        assert!(task(&["repo/acme/src", "mail/alice@example.org"]).validate().is_ok());
        for bad in ["", "Repo/acme", "/repo", "repo/", "repo//acme", "repo/../acme", "repo/./acme", "repo\\acme", "repo/café", "repo/acme ", "repo/%61cme"] {
            assert!(task(&[bad]).validate().is_err(), "accepted effect {bad:?}");
        }
        assert!(task(&["repo/acme", "repo/acme"]).validate().is_err());
    }

    #[test]
    fn maestro_runner_rejects_ambiguous_or_malformed_pins() {
        let source = omgui_trust::NodeIdentity::from_secret_bytes(&[1; 32]).public_key();
        let source = NodeId::try_from(source).unwrap();
        let pin = InputPin { run_id: "input".into(), commit: vec![1; 32], source: source.as_bytes().to_vec() };
        let mut spec = task(&[]);
        spec.inputs.push(pin.clone());
        assert!(spec.validate().is_ok());
        spec.inputs.push(pin);
        assert!(spec.validate().is_err());
        spec.inputs.pop();
        spec.inputs[0].source.pop();
        assert!(spec.validate().is_err());
        spec.inputs[0].source = source.as_bytes().to_vec();
        spec.inputs[0].commit.pop();
        assert!(spec.validate().is_err());
    }

    #[test]
    fn maestro_recovery_source_probe_is_canonical_and_never_mixed() {
        let owner = iroh::SecretKey::from_bytes(&[1; 32]).public();
        let other = iroh::SecretKey::from_bytes(&[2; 32]).public();
        let mut pin = InputPin { run_id: source::scope(owner, &"a".repeat(32)).unwrap(),
            source: owner.as_bytes().to_vec(), commit: vec![3; 32] };
        let mut spec = task(&[]);
        spec.inputs.push(pin.clone());
        assert_eq!(spec.source_owner().unwrap(), Some(owner));
        let probe = Probe { run_id: "run".into(), spec: Some(spec.clone()), resume: None };
        assert!(RunnerOp::ProbeSource(probe.clone()).validate().is_ok());
        assert!(RunnerOp::Probe(probe).validate().is_err());
        assert!(executable_run_id(&pin.run_id).is_err());
        pin.source = other.as_bytes().to_vec();
        spec.inputs[0] = pin.clone();
        assert!(spec.validate().is_err(), "source scope cannot name another owner");
        pin.source = owner.as_bytes().to_vec();
        spec.inputs[0] = pin.clone();
        pin.run_id = "input-v1-some-portable-input".into();
        spec.inputs.push(pin);
        assert!(spec.validate().is_err(), "cannot combine a source-only file with any other input");
        spec.inputs.remove(0);
        spec.inputs[0].run_id = format!("{}malformed", omgui_trust::FILE_TREE_PREFIX);
        assert!(spec.validate().is_err(), "reserved file tree scopes are not runnable inputs");
    }

    #[test]
    fn maestro_runner_terminal_state_needs_checkpoint_unless_uncertain() {
        let mut end = EndAttempt { run_id: "run".into(), attempt_id: "attempt".into(), reason: "interrupted".into(), ..Default::default() };
        assert!(end.validate().is_err());
        end.uncertain = true;
        assert!(end.validate().is_ok());
        end.completed = true;
        assert!(end.validate().is_err());
        end.uncertain = false;
        end.checkpoint = vec![2; 32];
        assert!(end.validate().is_ok());
    }
}
