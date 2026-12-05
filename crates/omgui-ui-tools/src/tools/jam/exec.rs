use std::collections::{HashMap, VecDeque};
use std::path::Path;
use std::process::Stdio;
use std::time::Duration;

use iced::Task;
use omgui_jam::board::{CONTENT_MAX, TITLE_MAX};
use omgui_jam::run::{Action, Exec, NodeState, Run, approval_key};
use omgui_jam::USER;
use omgui_ui_core::app::{App, FeatureMsg, Message};
use process_wrap::tokio::CommandWrap;
use tokio::io::{AsyncRead, AsyncReadExt};
use tokio::sync::oneshot;

use crate::tools::StateAccess as _;
use super::runner::{self, Key};

#[derive(Default)]
pub(super) struct Programs {
    running: HashMap<(Key, String), Running>,
    generation: u64,
}

struct Running {
    generation: u64,
    cancel: oneshot::Sender<()>,
    author: Author,
}

struct Author { main: String }

#[derive(Clone, Debug)]
struct ResultMsg {
    key: Key,
    path: String,
    generation: u64,
    result: ProcessResult,
}

#[derive(Clone, Debug)]
struct ProcessResult { code: Option<i32>, stdout: String, stderr: String }

impl ProcessResult {
    fn failed(reason: String) -> Self { Self { code: None, stdout: reason, stderr: String::new() } }
}

impl FeatureMsg for ResultMsg {
    fn update(self, app: &mut App) -> Task<Message> {
        let address = (self.key, self.path);
        let running = &mut app.tools_mut().jam.exec.running;
        if !running.get(&address).is_some_and(|entry| entry.generation == self.generation) { return Task::none(); }
        let entry = running.remove(&address).expect("the matching launch is tracked");
        finish(app, &address.0, &address.1, entry.author, |run| {
            run.exited_with_stderr(&address.1, self.result.code, &self.result.stdout, &self.result.stderr)
        })
    }
}

pub fn approve(app: &mut App, root: &str, id: &str, path: &str, yes: bool) -> Task<Message> {
    let key = (root.to_owned(), id.to_owned());
    let Some(run) = runner::run(app, &key) else { return Task::none() };
    let Some(exec) = run.held_exec(path) else { return Task::none() };
    if !yes {
        let author = Author { main: exec.main.clone() };
        return finish(app, &key, path, author, |run| run.denied(path));
    }
    let cwd = run.nodes.iter().find(|node| node.path == path).and_then(|node| node.pending.as_ref())
        .map(|pending| pending.cwd.as_str());
    let command = match cwd {
        Some(cwd) => Ok(approval_key(exec, cwd)),
        None => runner::root_cwd(app, root).map(|cwd| approval_key(exec, &cwd.to_string_lossy())),
    };
    let result = command.and_then(|command| app.services.boards.approve_command(root, &command).map_err(|err| err.to_string()));
    if app.report("Can't approve jam program", result).is_none() { return Task::none(); }
    let task = runner::advance(app, &key, |run| {
        run.program_approved(path, USER);
        run.release(path)
    });
    Task::batch([task, runner::drive(app)])
}

pub(super) fn start(app: &mut App, key: &Key, exec: Exec) -> Task<Message> {
    let id = program_id(&key.1, &exec.path);
    let enrolled = (|| {
        let boards = &app.services.boards;
        boards.join(&key.0, &id, &exec.label).map_err(|e| e.to_string())?;
        boards.set_member_node(&key.0, &id, &key.1, &exec.path).map_err(|e| e.to_string())?;
        runner::enroll_channels(app, key, &exec.path, &exec.main, exec.channel.as_deref(), &[id])
    })();
    app.report("Can't enroll jam program", enrolled);
    let node = runner::run(app, key).and_then(|run| run.nodes.iter().find(|node| node.path == exec.path));
    let cwd = node.and_then(|node| node.pending.as_ref().or(node.invocation.as_ref()))
        .map_or_else(|| runner::root_cwd(app, &key.0), |invocation| Ok(invocation.cwd.clone().into()));
    if let Ok(cwd) = &cwd {
        let cwd = cwd.to_string_lossy();
        let board = app.services.boards.load(&key.0);
        let full = board.as_ref().is_ok_and(|board| board.permissions.as_deref() == Some("full"));
        let trusted = full || board.is_ok_and(|board| board.approved.contains(&approval_key(&exec, &cwd)));
        if !trusted {
            let task = runner::advance(app, key, |run| {
                run.hold(&exec.path, &cwd);
                Vec::new()
            });
            app.notify(format!("Jam program {} needs approval. Open the Jam tile to review its command.", exec.path));
            return task;
        }
        let approved = node.is_some_and(|node| node.approval.is_some());
        let _ = runner::advance(app, key, |run| {
            if !approved { run.program_approved(&exec.path, if full { "jam mode" } else { USER }); }
            run.program_dispatched(&exec.path, &cwd);
            Vec::new()
        });
    }
    let programs = &mut app.tools_mut().jam.exec;
    programs.generation += 1;
    let generation = programs.generation;
    let key = key.clone();
    let path = exec.path.clone();
    let (cancel, stopped) = oneshot::channel();
    let author = Author { main: exec.main.clone() };
    programs.running.insert((key.clone(), path.clone()), Running { generation, cancel, author });
    Task::future(async move {
        let result = tokio::select! {
            biased;
            _ = stopped => return None,
            result = async {
                match cwd {
                    Ok(cwd) => process(&cwd, &exec).await,
                    Err(err) => ProcessResult::failed(err),
                }
            } => result,
        };
        Some(Message::from(ResultMsg { key, path, generation, result }))
    }).and_then(Task::done)
}

pub(super) fn kill(app: &mut App, key: &Key, path: String) {
    let Some(entry) = app.tools_mut().jam.exec.running.remove(&(key.clone(), path.clone())) else { return };
    drop(entry.cancel);
    post(app, key, &path, entry.author, "cancelled", "Program stopped.");
}

fn finish(app: &mut App, key: &Key, path: &str, author: Author, step: impl FnOnce(&mut Run) -> Vec<Action>) -> Task<Message> {
    let mut report = None;
    let task = runner::advance(app, key, |run| {
        let actions = step(run);
        report = run.nodes.iter().find(|node| node.path == path && matches!(node.state, NodeState::Done | NodeState::Failed))
            .map(|node| (node.outcome.clone(), node.summary.clone()));
        actions
    });
    if let Some((outcome, summary)) = report {
        post(app, key, path, author, outcome.as_deref().unwrap_or("failed"), summary.as_deref().unwrap_or_default());
    }
    Task::batch([task, runner::drive(app)])
}

fn program_id(run: &str, path: &str) -> String { format!("program:{run}:{path}") }

fn post(app: &mut App, key: &Key, path: &str, author: Author, outcome: &str, summary: &str) {
    let (root, run) = key;
    let id = program_id(run, path);
    let boards = &app.services.boards;
    let mut title = format!("{path}: {outcome}").replace(['\r', '\n', '\u{0085}', '\u{2028}', '\u{2029}'], " ");
    if let Some((end, _)) = title.char_indices().nth(TITLE_MAX) { title.truncate(end); }
    let result = boards.post(root, &id, Some(&author.main), &title, &summary[..summary.floor_char_boundary(CONTENT_MAX.min(summary.len()))]);
    app.report("Can't post jam program result", result);
}

struct Job(Box<dyn process_wrap::tokio::ChildWrapper>);

impl Drop for Job {
    fn drop(&mut self) {
        // On Unix, process-wrap's KillOnDrop only sets Tokio's single-child flag.
        #[cfg(unix)]
        let _ = self.0.start_kill();
    }
}

async fn process(cwd: &Path, exec: &Exec) -> ProcessResult {
    let mut command = if let Some(argv) = &exec.argv {
        let (program, args) = argv.split_first().expect("loaded program argv is nonempty");
        let program = Path::new(program);
        let resolved;
        let program = if program.is_relative() && program.components().count() > 1 {
            resolved = cwd.join(program);
            &resolved
        } else { program };
        omgui_util::exec::command(program, args, &exec.env, Some(cwd))
    } else {
        let script = exec.shell.as_ref().expect("loaded program specifies argv or shell");
        #[cfg(windows)]
        {
            let mut command = omgui_util::exec::command(Path::new("cmd"), &[], &exec.env, Some(cwd));
            command.args(["/D", "/S", "/C"]).raw_arg(format!("\"{script}\""));
            command
        }
        #[cfg(not(windows))]
        omgui_util::exec::command(Path::new("sh"), &["-c".into(), script.clone()], &exec.env, Some(cwd))
    };
    command.stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::piped()).kill_on_drop(true);
    let mut command = CommandWrap::from(command);
    #[cfg(windows)]
    omgui_util::exec::job_tree(&mut command);
    #[cfg(unix)]
    omgui_util::exec::tree(&mut command);
    let mut child = match command.spawn() {
        Ok(child) => Job(child),
        Err(err) => return ProcessResult::failed(format!("Could not start program: {err}")),
    };
    let stdout = child.0.stdout().take().expect("piped stdout");
    let stderr = child.0.stderr().take().expect("piped stderr");
    let (mut out, mut err) = (Tail::default(), Tail::default());
    let result = tokio::time::timeout(Duration::from_millis(exec.timeout_ms), async {
        tokio::try_join!(child.0.wait(), out.drain(stdout), err.drain(stderr))
    }).await;
    let stdout = out.into_text();
    let mut stderr = err.into_text();
    let detail = match result {
        Ok(Ok((status, (), ()))) => match status.code() {
            Some(code) => return ProcessResult { code: Some(code), stdout, stderr },
            None => format!("Program stopped: {status}"),
        },
        Ok(Err(error)) => format!("Could not complete program: {error}"),
        Err(_) => format!("Program timed out after {} ms", exec.timeout_ms),
    };
    if !stderr.is_empty() { stderr.push('\n'); }
    stderr.push_str(&detail);
    ProcessResult { code: None, stdout, stderr }
}

const TAIL_BYTES: usize = 16 * 1024;

#[derive(Default)]
struct Tail {
    bytes: VecDeque<u8>,
    blanks: VecDeque<u8>,
    cropped: bool,
}

impl Tail {
    async fn drain(&mut self, mut pipe: impl AsyncRead + Unpin) -> std::io::Result<()> {
        let mut buf = [0; 4096];
        loop {
            let n = pipe.read(&mut buf).await?;
            if n == 0 { return Ok(()); }
            let bytes = &buf[..n];
            // Keep the last nonempty stdout line even when followed by arbitrary whitespace.
            if let Some(end) = bytes.iter().rposition(|b| !b.is_ascii_whitespace()) {
                let (first, second) = self.blanks.as_slices();
                append_tail(&mut self.bytes, first, &mut self.cropped);
                append_tail(&mut self.bytes, second, &mut self.cropped);
                append_tail(&mut self.bytes, &bytes[..=end], &mut self.cropped);
                self.blanks.clear();
                self.blanks.extend(&bytes[end + 1..]);
            } else {
                append_tail(&mut self.blanks, bytes, &mut false);
            }
        }
    }

    fn into_text(mut self) -> String {
        let bytes = self.bytes.make_contiguous();
        if !self.cropped { return String::from_utf8_lossy(bytes).into_owned(); }
        // A truncated first line must never masquerade as a complete JSON record.
        format!("…{}", String::from_utf8_lossy(bytes))
    }
}

fn append_tail(tail: &mut VecDeque<u8>, bytes: &[u8], cropped: &mut bool) {
    let dropped = (tail.len() + bytes.len()).saturating_sub(TAIL_BYTES);
    if dropped != 0 {
        *cropped = tail[dropped - 1] != b'\n';
        tail.drain(..dropped);
    }
    tail.extend(bytes);
}
