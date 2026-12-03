use std::fs::{self, OpenOptions};
use std::io::Write;
use std::path::{Path, PathBuf};

use omgui_p2p::{AgentReply, AgentRequest, Checkpoint, EntryKind, HistoryEntry, HistoryHash, HistoryRun, Node, ReportBody, RunnerExit, RunnerWork};
use omgui_util::error::Result;
use ring::digest::{SHA256, digest};
use serde_json::{Value, json};
use tokio::sync::oneshot;
use tokio::task::JoinHandle;

use super::commands::ADAPTER;

const ARTIFACT: &str = "artifact.txt";

pub struct Job {
    run: HistoryRun,
    release: oneshot::Sender<bool>,
    worker: JoinHandle<Result<bool>>,
}

impl Job {
    pub async fn start(node: Node, dir: &Path, run: HistoryRun, attempt: String, resume: Option<HistoryHash>) -> Result<(Self, HistoryHash)> {
        let (ready, started) = oneshot::channel();
        let (release, gate) = oneshot::channel();
        let job_run = run.clone();
        let dir = dir.to_owned();
        let worker = tokio::spawn(async move {
            node.run_assigned(&job_run, &attempt, |work| execute(&node, work, dir, resume, ready, gate)).await
        });
        match started.await {
            Ok(pin) => Ok((Self { run, release, worker }, pin)),
            Err(_) => {
                let outcome = worker.await.unwrap()?;
                panic!("callback didn't announce its checkpoint (start={outcome})");
            }
        }
    }

    pub async fn finish(self, node: &Node, complete: bool) -> Result<Value> {
        self.release.send(complete).unwrap();
        assert!(self.worker.await.unwrap()?);
        let pin = node.history_tip(&self.run)?.expect("callback did not save a checkpoint");
        let checkpoint = node.restore_history(&self.run, pin)?;
        let artifact = checkpoint.entries.iter().find(|entry| entry.name == ARTIFACT).unwrap();
        let artifact_hash: HistoryHash = digest(&SHA256, &artifact.data).as_ref().try_into().unwrap();
        eprintln!("worker {} run={} attempt={} pin={} artifact={:?} sha256={}", node.key(), self.run.run_id,
            checkpoint.attempt_id, super::hex(&pin), std::str::from_utf8(&artifact.data).unwrap(), super::hex(&artifact_hash));
        Ok(json!({"pin": pin, "artifact": artifact.data}))
    }
}

async fn execute(node: &Node, work: RunnerWork, dir: PathBuf, resume: Option<HistoryHash>, ready: oneshot::Sender<HistoryHash>, gate: oneshot::Receiver<bool>) -> Result<RunnerExit> {
    let marker = dir.join("starts").join(&work.run.run_id).join(&work.attempt_id);
    fs::create_dir_all(marker.parent().unwrap())?;
    write_once(&marker, if resume.is_some() { b"resume" } else { b"fresh" })?;
    assert_eq!(work.spec.adapter, ADAPTER);
    let (base, mut checkpoint, fresh) = match (resume, work.checkpoint) {
        (Some(pin), Some(checkpoint)) => {
            assert_eq!(node.restore_history(&work.run, pin)?, checkpoint);
            assert_ne!(checkpoint.attempt_id, work.attempt_id);
            assert_eq!(checkpoint.completed_actions, ["render"]);
            assert_eq!(checkpoint.next_step, "collect");
            (pin, checkpoint, false)
        }
        (None, None) => {
            let first = Checkpoint {
                attempt_id: work.attempt_id.clone(), adapter_version: ADAPTER.into(), next_step: "render".into(),
                completed_actions: vec![], pending_decisions: vec![],
                entries: vec![HistoryEntry { kind: EntryKind::Input, name: "request.txt".into(), data: work.text.as_bytes().into() }],
            };
            let pin = node.commit_history(&work.run, None, &first)?;
            node.publish_checkpoint(&work.run, pin).await?;
            let progress = AgentRequest::Report {
                run_id: work.run.run_id.clone(), attempt_id: work.attempt_id.clone(),
                event_id: "prepared".into(), body: ReportBody::Progress("ready to render".into()),
            };
            assert_eq!(node.agent_call(work.run.agent, progress).await?, AgentReply::Recorded);
            (pin, first, true)
        }
        _ => panic!("missing or unexpected resume checkpoint"),
    };
    ready.send(base).unwrap();
    let complete = gate.await.expect("controller dropped the callback gate");
    // Only typed, bounded artifact work runs here. A resumed attempt must not re-render.
    let index = if fresh {
        assert!(work.text.len() <= 64);
        let bytes = work.text.to_ascii_uppercase().into_bytes();
        assert_eq!(checkpoint.entries[0].data.as_slice(), work.text.as_bytes());
        write_once(&marker.with_extension("rendered"), &bytes)?;
        checkpoint.completed_actions.push("render".into());
        checkpoint.entries.push(HistoryEntry { kind: EntryKind::File, name: ARTIFACT.into(), data: bytes });
        checkpoint.entries.len() - 1
    } else {
        assert!(complete, "fixture successor only collects the rendered file");
        checkpoint.entries.iter().position(|entry| entry.name == ARTIFACT).unwrap()
    };
    if complete { checkpoint.entries[index].kind = EntryKind::Result; }
    checkpoint.attempt_id = work.attempt_id;
    checkpoint.next_step = if complete { "done" } else { "collect" }.into();
    let pin = node.commit_history(&work.run, Some(base), &checkpoint)?;
    Ok(if complete { RunnerExit::Completed { checkpoint: pin } }
        else { RunnerExit::Stopped { checkpoint: pin, reason: "operator stopped after rendering".into() } })
}

fn write_once(path: &Path, bytes: &[u8]) -> std::io::Result<()> {
    OpenOptions::new().write(true).create_new(true).open(path)?.write_all(bytes)
}

pub fn starts(dir: &Path) -> Vec<(String, String, String, Option<Vec<u8>>)> {
    let Ok(runs) = fs::read_dir(dir.join("starts")) else { return vec![]; };
    let mut starts = Vec::new();
    for run in runs.map(|entry| entry.unwrap()) {
        let run_id = run.file_name().into_string().unwrap();
        for attempt in fs::read_dir(run.path()).unwrap().map(|entry| entry.unwrap()) {
            if attempt.path().extension().is_some() { continue; }
            let id = attempt.file_name().into_string().unwrap();
            starts.push((run_id.clone(), id, fs::read_to_string(attempt.path()).unwrap(), fs::read(attempt.path().with_extension("rendered")).ok()));
        }
    }
    starts.sort_unstable();
    starts
}
