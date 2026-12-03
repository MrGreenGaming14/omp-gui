use super::{ResumePoint, TaskSpec, hash, key};
use crate::protocols::history::InputCost;
use crate::{Checkpoint, HistoryRun, Node, NodeId};
use crate::source;
use omgui_util::error::{Errc, Result, fail};
use std::collections::HashMap;

struct Pin<'a> { run: &'a str, id: &'a [u8], source: &'a [u8], previous: Option<&'a str> }

fn pins<'a>(run: &'a str, spec: &'a TaskSpec, resume: Option<&'a ResumePoint>) -> impl Iterator<Item = Pin<'a>> {
    spec.inputs.iter().filter(|p| !source::is_source(&p.run_id))
        .map(|p| Pin { run: &p.run_id, id: &p.commit, source: &p.source, previous: None })
        .chain(resume.map(|p| Pin { run, id: &p.checkpoint, source: &p.source, previous: Some(&p.attempt_id) }))
}

pub(super) async fn cost(node: &Node, agent: NodeId, run: &str, spec: &TaskSpec, resume: Option<&ResumePoint>) -> Result<u64> {
    let mut graphs = HashMap::<&str, InputCost>::new();
    let mut bytes = 0;
    for p in pins(run, spec, resume) {
        let scope = HistoryRun { agent, run_id: p.run.to_owned() };
        let (source, pin) = (key(p.source)?, hash(p.id)?);
        bytes += if p.previous.is_none() && source == agent && crate::protocols::attachments::is_input(p.run) {
            crate::protocols::history::input_cost(node, &scope, pin, run).await?
        } else {
            graphs.entry(p.run).or_default().missing(node, source, &scope, pin, p.previous.map(|a| (a, spec.adapter.as_str()))).await?
        };
    }
    Ok(bytes)
}

pub(crate) async fn prepare_inputs(node: &Node, agent: NodeId, run: &str, spec: &TaskSpec, resume: Option<&ResumePoint>) -> Result<Option<Checkpoint>> {
    let mut restored = None;
    for p in pins(run, spec, resume) {
        let scope = HistoryRun { agent, run_id: p.run.to_owned() };
        let (source, pin) = (key(p.source)?, hash(p.id)?);
        let (n, r) = (node.clone(), scope.clone());
        let cached = match tokio::task::spawn_blocking(move || n.0.history.complete(&r, pin)).await? {
            Err(e) if e.code == Errc::Corrupt && source != node.key() => false,
            other => other?,
        };
        if !cached {
            if source == node.key() { return fail(Errc::NotFound, "the pinned input is missing on its source"); }
            node.replicate_history(source, &scope, Some(pin)).await?;
        }
        if let Some(previous) = p.previous {
            let n = node.clone();
            let snapshot = tokio::task::spawn_blocking(move || {
                if n.history_tip(&scope)? != Some(pin) { return fail(Errc::Conflict, "the local run history has diverged from the handoff checkpoint"); }
                n.restore_history(&scope, pin)
            }).await??;
            if snapshot.attempt_id != previous || snapshot.adapter_version != spec.adapter { return fail(Errc::Conflict, "handoff checkpoint does not match the stopped attempt and adapter"); }
            restored = Some(snapshot);
        }
    }
    Ok(restored)
}
