use std::collections::{BTreeMap, HashMap, VecDeque};
use std::future::pending;
use std::path::{Path, PathBuf};
use std::sync::{Arc, LazyLock, Mutex};
use std::time::Duration;

use napi::{Error, Result};
use napi_derive::napi;
use omgui_app::{AppEvent, Application};
use omgui_bus::Store;
use omgui_core::Dom;
use omgui_util::LockExt;
use serde::Serialize;
use tokio::sync::{broadcast, oneshot, watch};
use tokio::task::JoinHandle;
use tokio::time::{Instant, MissedTickBehavior, interval_at, timeout};

use crate::transcript_stream::{Delta, Stream};
use crate::{operation_error, runtime::Lease};

const REPLAY_LIMIT: usize = 512;
const SCAN_INTERVAL: Duration = Duration::from_secs(1);
const MAX_WAIT_MS: u32 = 25_000;

static OBSERVERS: LazyLock<Mutex<HashMap<PathBuf, Observer>>> = LazyLock::new(Mutex::default);

struct Observer {
    feed: Arc<Feed>,
    app: Option<oneshot::Sender<broadcast::Receiver<AppEvent>>>,
    task: JoinHandle<()>,
}

impl Observer {
    fn new(dir: &Path) -> Self {
        let feed = Arc::new(Feed::new());
        let (app, receiver) = oneshot::channel();
        let task = tokio::spawn(observe(dir.join("sessions"), Arc::clone(&feed), receiver));
        Self { feed, app: Some(app), task }
    }

    fn attach(&mut self, app: &Application) {
        if let Some(sender) = self.app.take() {
            let _ = sender.send(app.subscribe());
        }
    }
}

// Called before a newly initialized live application is handed to launch callers.
pub(crate) fn attach(dir: &Path, app: &Application) {
    if let Some(observer) = OBSERVERS.locked().get_mut(dir) {
        observer.attach(app);
    }
}

pub(crate) fn stop(dir: &Path) {
    if let Some(observer) = OBSERVERS.locked().remove(dir) {
        observer.feed.close();
        observer.task.abort();
    }
}

// A conversation and its selected delegated tab can both receive live updates.
// Keep at most those two recent subscriptions, never the writers or application.
pub(crate) fn snapshot(app: &Application, id: &str, bound: bool) -> Result<(Arc<Dom>, Option<String>)> {
    let feed = OBSERVERS.locked().get(app.data_dir()).map(|observer| Arc::clone(&observer.feed));
    if let Some(feed) = feed
        && let Some((dom, token)) = feed.subscribe(app, id, bound)
    {
        return Ok((Arc::new(dom), Some(token)));
    }
    app.snapshot(id).map(|dom| (dom, None)).map_err(|error| operation_error("Read transcript", error))
}

#[napi]
async fn watch_session_changes(data_dir: String, cursor: Option<String>, wait_ms: u32) -> Result<String> {
    let feed = {
        let lease = Lease::acquire(data_dir).await?;
        let mut observers = OBSERVERS.locked();
        let observer = observers.entry(lease.data_dir().to_path_buf())
            .or_insert_with(|| Observer::new(lease.data_dir()));
        // If a live runtime already existed, subscribe before handing out a cursor.
        // Otherwise the runtime attaches here when it initializes its Application.
        if let Some(app) = lease.app() { observer.attach(app); }
        Arc::clone(&observer.feed)
    }; // Never hold a workspace lease while parked on the feed.
    feed.watch(cursor.as_deref(), Duration::from_millis(wait_ms.min(MAX_WAIT_MS).into())).await
}

#[derive(Serialize)]
struct Batch<'a> {
    cursor: String,
    resync: bool,
    changed: Vec<&'a str>,
    removed: Vec<&'a str>,
    #[serde(skip_serializing_if = "Vec::is_empty")]
    deltas: Vec<&'a Delta>,
}

enum Change {
    Delta(Delta),
    Touched(String),
    Removed(String),
    Resync,
}

struct Replay {
    seq: u64,
    changes: VecDeque<Change>,
    error: Option<String>,
    closed: bool,
}

impl Replay {
    fn push(&mut self, change: Change) {
        if self.changes.len() == REPLAY_LIMIT { self.changes.pop_front(); }
        self.changes.push_back(change);
        self.seq += 1;
    }
}

struct Feed {
    epoch: String,
    replay: Mutex<Replay>,
    streams: Mutex<VecDeque<Stream>>,
    wake: watch::Sender<()>,
}

impl Feed {
    fn new() -> Self {
        Self {
            epoch: omgui_util::text::random_hex(12),
            replay: Mutex::new(Replay { seq: 0, changes: VecDeque::new(), error: None, closed: false }),
            streams: Mutex::new(VecDeque::new()),
            wake: watch::channel(()).0,
        }
    }

    fn subscribe(&self, app: &Application, id: &str, bound: bool) -> Option<(Dom, String)> {
        let mut selected = self.streams.locked();
        selected.retain(|s| s.session != id);
        if !bound { return None; }
        let live = app.library().live(id)?;
        let (dom, stream) = Stream::start(&live.writer);
        let token = stream.token();
        if selected.len() == 2 { selected.pop_front(); }
        selected.push_back(stream);
        Some((dom, token))
    }

    fn journal(&self, session: &str, after: Option<u64>, seq: u64) {
        let mut selected = self.streams.locked();
        if let Some(index) = selected.iter().position(|s| s.session == session) {
            match selected[index].advance(after, seq) {
                Ok(Some(delta)) => return self.publish([Change::Delta(delta)]),
                Ok(None) => return,
                Err(()) => { selected.remove(index); }
            }
        }
        self.publish([Change::Touched(session.to_owned())]);
    }

    fn binding_changed(&self, session: String) {
        self.streams.locked().retain(|s| s.session != session);
        self.publish([Change::Touched(session)]);
    }

    fn publish(&self, changes: impl IntoIterator<Item = Change>) {
        let mut replay = self.replay.locked();
        let previous = replay.seq;
        for change in changes { replay.push(change); }
        if replay.seq != previous { self.wake.send_replace(()); }
    }

    fn fail(&self, error: String) {
        self.replay.locked().error = Some(error);
        self.wake.send_replace(());
    }

    fn close(&self) {
        self.replay.locked().closed = true;
        self.wake.send_replace(());
    }

    fn reconcile(&self, changes: impl IntoIterator<Item = Change>) {
        let mut replay = self.replay.locked();
        if replay.closed { return; }
        let previous = replay.seq;
        if replay.error.take().is_some() {
            replay.push(Change::Resync);
        } else {
            for change in changes { replay.push(change); }
        }
        if replay.seq != previous { self.wake.send_replace(()); }
    }

    fn reply(&self, after: Option<u64>, timed_out: bool) -> Result<Option<String>> {
        let replay = self.replay.locked();
        if replay.closed { return Err(Error::from_reason("The desktop workspace has shut down")); }
        if let Some(error) = &replay.error { return Err(Error::from_reason(error.clone())); }
        if after == Some(replay.seq) && !timed_out { return Ok(None); }
        let oldest = replay.seq - replay.changes.len() as u64;
        let mut batch = Batch {
            cursor: format!("{}:{}", self.epoch, replay.seq),
            resync: true,
            changed: Vec::new(),
            deltas: Vec::new(),
            removed: Vec::new(),
        };
        if let Some(after) = after.filter(|&after| (oldest..=replay.seq).contains(&after)) {
            // A structural invalidation supersedes every delta for that session
            // in this reply. Removal wins even if the ID is subsequently reused.
            enum Update { Text, Refresh, Removed }
            let mut ids = BTreeMap::new();
            batch.resync = false;
            for change in replay.changes.iter().skip((after - oldest) as usize) {
                match change {
                    Change::Delta(delta) => {
                        ids.entry(delta.session.as_str()).or_insert(Update::Text);
                        batch.deltas.push(delta);
                    }
                    Change::Touched(id) => {
                        let update = ids.entry(id.as_str()).or_insert(Update::Refresh);
                        if matches!(update, Update::Text) { *update = Update::Refresh; }
                    }
                    Change::Removed(id) => { ids.insert(id.as_str(), Update::Removed); }
                    Change::Resync => { batch.resync = true; batch.deltas.clear(); break; }
                }
            }
            if !batch.resync {
                batch.deltas.retain(|delta| matches!(ids.get(delta.session.as_str()), Some(Update::Text)));
                for (id, update) in ids {
                    if matches!(update, Update::Removed) { batch.removed.push(id); } else { batch.changed.push(id); }
                }
            }
        }
        serde_json::to_string(&batch).map(Some).map_err(|error| operation_error("Serialize session changes", error))
    }

    async fn watch(&self, cursor: Option<&str>, wait: Duration) -> Result<String> {
        let after = cursor.and_then(|cursor| {
            let (epoch, seq) = cursor.split_once(':')?;
            if epoch != self.epoch { return None; }
            seq.parse().ok()
        });
        // Subscribe before checking replay; a publication between the check and
        // suspension advances the watch version even when no caller was waiting.
        let mut wake = self.wake.subscribe();
        let receive = async {
            loop {
                if let Some(batch) = self.reply(after, false)? { return Ok(batch); }
                wake.changed().await.expect("feed owns the sender");
            }
        };
        match timeout(wait, receive).await {
            Ok(reply) => reply,
            Err(_) => Ok(self.reply(after, true)?.expect("timeout always returns a batch")),
        }
    }
}

async fn next_event(app: &mut Option<broadcast::Receiver<AppEvent>>) -> std::result::Result<AppEvent, broadcast::error::RecvError> {
    match app {
        Some(receiver) => receiver.recv().await,
        None => pending().await,
    }
}

fn diff<'a, F: PartialEq>(before: &'a HashMap<String, F>, after: &'a HashMap<String, F>) -> impl Iterator<Item = Change> + 'a {
    let touched = after.iter().filter(|(id, value)| before.get(*id) != Some(*value))
        .map(|(id, _)| Change::Touched(id.clone()));
    let removed = before.keys().filter(|id| !after.contains_key(*id)).cloned().map(Change::Removed);
    touched.chain(removed)
}

async fn observe(root: PathBuf, feed: Arc<Feed>, mut attach: oneshot::Receiver<broadcast::Receiver<AppEvent>>) {
    let root: Arc<Path> = root.into();
    let scan = || {
        let root = Arc::clone(&root);
        tokio::task::spawn_blocking(move || Store::fingerprints(&root))
    };
    let mut timer = interval_at(Instant::now() + SCAN_INTERVAL, SCAN_INTERVAL);
    timer.set_missed_tick_behavior(MissedTickBehavior::Skip);
    let mut scan_task = scan();
    let mut scanning = true;
    let mut fingerprints = None;
    let mut app = None;
    // Observation cursors belong to the live bindings, not to Chat reads.
    let mut observed = HashMap::new();
    let mut attaching = true;
    loop {
        tokio::select! {
            receiver = &mut attach, if attaching => {
                attaching = false;
                app = receiver.ok();
            }
            event = next_event(&mut app) => match event {
                Ok(AppEvent::Journal { session, seq }) => {
                    feed.journal(&session, observed.get(&session).copied(), seq);
                    observed.insert(session, seq);
                }
                Ok(AppEvent::Bound { session } | AppEvent::Unbound { session } | AppEvent::Closed { session }) => {
                    observed.remove(&session);
                    feed.binding_changed(session);
                }
                Ok(AppEvent::Problem { .. }) => {}
                Err(error) => {
                    if error == broadcast::error::RecvError::Closed { app = None; }
                    observed.clear();
                    feed.streams.locked().clear();
                    feed.publish([Change::Resync]);
                }
            },
            // History-only reads and other processes have no Application events.
            // Reconcile metadata without replaying or opening journals for writing.
            _ = timer.tick(), if !scanning => {
                scan_task = scan();
                scanning = true;
            }
            result = &mut scan_task, if scanning => {
                scanning = false;
                match result {
                    Ok(Ok(current)) => {
                        if let Some(before) = &fingerprints {
                            // A bound writer already publishes every edit. Don't
                            // turn its disk fingerprint into a full read each second.
                            let selected = feed.streams.locked();
                            feed.reconcile(diff(before, &current).filter(|change| {
                                !matches!(change, Change::Touched(id) if selected.iter().any(|s| s.session == *id))
                            }));
                        } else {
                            // The first call can precede the scan; close the setup gap
                            // by invalidating any reads made before this baseline.
                            feed.reconcile([Change::Resync]);
                        }
                        fingerprints = Some(current);
                    }
                    Ok(Err(error)) => feed.fail(format!("Scan session changes: {error}")),
                    Err(error) => feed.fail(format!("Run session change scan: {error}")),
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::{Value, json};

    async fn read(feed: &Feed, cursor: Option<&str>) -> Value {
        serde_json::from_str(&feed.watch(cursor, Duration::ZERO).await.unwrap()).unwrap()
    }

    #[tokio::test]
    async fn streams_only_visible_assistant_text_until_a_correction_or_gap() {
        use omgui_core::{DomWriter, ElementKind, NodeId, TurnStatus, Value as Attr, attr};

        let dir = tempfile::tempdir().unwrap();
        let app = Application::open_local(dir.path().into(), omgui_bus::NodeKey([0; 32]), "fixture".into()).unwrap();
        let writer = app.library().create("s").unwrap().writer;
        let w = DomWriter::new(&*writer).at(1);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Attr::from("s")), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
        let feed = Feed::new();
        let start = || {
            let (_, stream) = Stream::start(&writer);
            let token = stream.token();
            *feed.streams.locked() = VecDeque::from([stream]);
            token
        };
        let token = start();
        let first = read(&feed, None).await;
        let cursor = first["cursor"].as_str();
        let before = writer.seq();
        let message = w.insert(turn, ElementKind::Message, [(attr::ROLE, "assistant"), (attr::STATUS, "streaming")], "").unwrap();
        w.append(message, "  ").unwrap();
        feed.journal("s", Some(before), writer.seq());
        assert_eq!(read(&feed, cursor).await["cursor"], first["cursor"]);
        let before = writer.seq();
        w.append(message, "café").unwrap();
        let through = writer.seq();
        w.append(message, " is open").unwrap();
        feed.journal("s", Some(before), through);
        feed.journal("s", Some(through), writer.seq());
        let batch = read(&feed, cursor).await;
        assert_eq!(batch["changed"], json!(["s"]));
        assert_eq!(batch["deltas"], json!([
            {"session":"s","stream":token,"from":0,"to":1,"id":message.to_string(),"role":"assistant","text":"  café"},
            {"session":"s","stream":token,"from":1,"to":2,"id":message.to_string(),"role":"assistant","text":" is open"}
        ]));
        let before = writer.seq();
        w.set_text(message, "corrected").unwrap();
        feed.journal("s", Some(before), writer.seq());
        let corrected = read(&feed, cursor).await;
        assert_eq!(corrected["changed"], json!(["s"]));
        assert!(corrected.get("deltas").is_none(), "a correction supersedes earlier appends");

        let thought = w.insert(turn, ElementKind::Message,
            [(attr::ROLE, "assistant"), (attr::KIND, "thinking"), (attr::STATUS, "streaming")], "existing").unwrap();
        let next = start();
        let before = writer.seq();
        w.append(thought, " thought").unwrap();
        feed.journal("s", Some(before), writer.seq());
        let batch = read(&feed, corrected["cursor"].as_str()).await;
        assert_eq!(batch["deltas"], json!([
            {"session":"s","stream":next,"from":0,"to":1,"id":thought.to_string(),"role":"reasoning","text":" thought"}
        ]));
        let private = w.ext(turn, "omp", "debug", "private").unwrap();
        start();
        let before = writer.seq();
        w.append(private, " hidden").unwrap();
        feed.journal("s", Some(before), writer.seq());
        let hidden = read(&feed, batch["cursor"].as_str()).await;
        assert_eq!(hidden["changed"], json!(["s"]));
        assert!(hidden.get("deltas").is_none());

        start();
        let before = writer.seq();
        for _ in 0..300 { w.append(thought, "x").unwrap(); }
        feed.journal("s", Some(before), writer.seq());
        let lagged = read(&feed, hidden["cursor"].as_str()).await;
        assert_eq!(lagged["changed"], json!(["s"]));
        assert!(lagged.get("deltas").is_none(), "never emit partial text from an overrun subscription");

        // The observer batches a correction and a later append. Chat took
        // its snapshot between them; the append alone would be misleading.
        let before = writer.seq();
        w.set_text(thought, "revised").unwrap();
        start();
        w.append(thought, " again").unwrap();
        feed.journal("s", Some(before), writer.seq());
        let revised = read(&feed, lagged["cursor"].as_str()).await;
        assert_eq!(revised["changed"], json!(["s"]));
        assert!(revised.get("deltas").is_none());

        // Chat reads the finished turn before the application observer runs.
        // The background session list must still learn about the completion.
        let before = writer.seq();
        w.set(turn, attr::STATUS, TurnStatus::Done).unwrap();
        start();
        feed.journal("s", Some(before), writer.seq());
        let finished = read(&feed, revised["cursor"].as_str()).await;
        assert_eq!(finished["changed"], json!(["s"]));
        assert!(finished.get("deltas").is_none());
    }

    #[tokio::test]
    async fn a_delegated_tab_and_parent_stream_independently() {
        use omgui_core::{DomWriter, ElementKind, NodeId, TurnStatus, Value as Attr, attr};

        let dir = tempfile::tempdir().unwrap();
        let app = Application::open_local(dir.path().into(), omgui_bus::NodeKey([0; 32]), "fixture".into()).unwrap();
        let feed = Feed::new();
        let start = |id: &str| {
            let writer = app.library().create(id).unwrap().writer;
            let w = DomWriter::new(&*writer).at(1);
            let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
                (attr::ID, Attr::from(id)), (attr::HARNESS, "omp".into()), (attr::NODE, "fixture".into()), (attr::CREATED, 1i64.into()),
            ], "").unwrap();
            let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Running)], "").unwrap();
            let (snapshot, token) = feed.subscribe(&app, id, true).unwrap();
            let message = w.insert(turn, ElementKind::Message, [(attr::ROLE, "assistant"), (attr::STATUS, "streaming")], id).unwrap();
            (writer, message, token, snapshot.seq())
        };
        let (parent, _, parent_token, parent_seq) = start("parent");
        let (child, message, child_token, child_seq) = start("child");
        let first = read(&feed, None).await;
        feed.journal("parent", Some(parent_seq), parent.seq());
        feed.journal("child", Some(child_seq), child.seq());
        let both = read(&feed, first["cursor"].as_str()).await;
        assert_eq!(both["deltas"][0]["stream"], parent_token);
        assert_eq!(both["deltas"][1]["stream"], child_token);
        feed.binding_changed("parent".into());
        let before = child.seq();
        DomWriter::new(&*child).at(2).append(message, " still working").unwrap();
        feed.journal("child", Some(before), child.seq());
        let after = read(&feed, both["cursor"].as_str()).await;
        assert_eq!(after["deltas"][0]["text"], " still working");
    }

    #[tokio::test]
    async fn cursor_replays_interleaved_changes_and_expires_at_the_bounded_window() {
        let feed = Feed::new();
        let first = read(&feed, None).await;
        assert_eq!(first["resync"], true);
        let first = first["cursor"].as_str();
        feed.publish([
            Change::Touched("edited".into()), Change::Touched("edited".into()),
            Change::Removed("gone".into()), Change::Touched("gone".into()),
        ]);
        let batch = read(&feed, first).await;
        assert_eq!(batch["changed"], json!(["edited"]));
        assert_eq!(batch["removed"], json!(["gone"]));
        assert_eq!(batch["resync"], false);
        let last = batch["cursor"].as_str();
        feed.publish((0..REPLAY_LIMIT).map(|_| Change::Touched("recent".into())));
        assert_eq!(read(&feed, last).await["changed"], json!(["recent"]));
        feed.publish([Change::Touched("latest".into())]);
        assert_eq!(read(&feed, last).await["resync"], true);
        assert_eq!(read(&Feed::new(), first).await["resync"], true);
    }

    #[tokio::test]
    async fn pending_reader_wakes_for_setup_resync_and_shutdown() {
        let feed = Feed::new();
        let first = read(&feed, None).await;
        let waiting = feed.watch(first["cursor"].as_str(), Duration::from_secs(1));
        tokio::pin!(waiting);
        assert!(futures::poll!(&mut waiting).is_pending());
        feed.reconcile([Change::Resync]);
        let batch: Value = serde_json::from_str(&waiting.await.unwrap()).unwrap();
        assert_eq!(batch["resync"], true);
        let waiting = feed.watch(batch["cursor"].as_str(), Duration::from_secs(1));
        tokio::pin!(waiting);
        assert!(futures::poll!(&mut waiting).is_pending());
        feed.close();
        feed.reconcile([Change::Resync]);
        assert!(waiting.await.unwrap_err().to_string().contains("shut down"));
    }

    #[tokio::test]
    async fn reconciles_external_updates_and_resyncs_after_a_scan_failure() {
        let feed = Feed::new();
        let before = HashMap::from([("gone".to_owned(), 1), ("edited".to_owned(), 1), ("same".to_owned(), 1)]);
        let after = HashMap::from([("new".to_owned(), 1), ("edited".to_owned(), 2), ("same".to_owned(), 1)]);
        let first = read(&feed, None).await;
        feed.reconcile(diff(&before, &after));
        let batch = read(&feed, first["cursor"].as_str()).await;
        assert_eq!(batch["changed"], json!(["edited", "new"]));
        assert_eq!(batch["removed"], json!(["gone"]));
        let cursor = batch["cursor"].as_str();
        feed.fail("scan failed".into());
        assert!(feed.watch(cursor, Duration::ZERO).await.is_err());
        feed.reconcile(diff(&after, &after));
        assert_eq!(read(&feed, cursor).await["resync"], true);
    }

    #[tokio::test]
    async fn observes_store_changes_without_an_application() {
        use crate::runtime::test_host::{response, with_workspace};

        with_workspace(async |dir| {
            let root = Path::new(dir).join("sessions");
            let first = response(watch_session_changes(dir.into(), None, 0).await);
            let wait = async |batch: &Value| {
                let cursor = batch["cursor"].as_str().unwrap();
                response(watch_session_changes(dir.into(), Some(cursor.into()), 4_000).await)
            };
            let baseline = wait(&first).await;
            assert_eq!(baseline["resync"], true);
            assert!(!root.exists(), "a history observer must not create a session store");

            let store = Store::new(root, Default::default()).unwrap();
            drop(store.create("external").unwrap());
            let added = wait(&baseline).await;
            assert_eq!(added["changed"], json!(["external"]));

            store.delete("external").unwrap();
            assert_eq!(wait(&added).await["removed"], json!(["external"]));
        }).await;
    }
}
