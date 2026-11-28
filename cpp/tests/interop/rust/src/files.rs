//! One-shot subcommands over disk formats: journals and snapshots, grant
//! tokens, the node key file, config TOML/YAML and the SQLite stores.

use loa_bus::{Journal, JournalOptions, Store};
use loa_core::{Dom, Draft, ElementKind, NodeId, Value, attr, xml};
use loa_remote::audit::{Action as AuditAction, AuditQuery, AuditSink, NewRecord, Outcome, SqliteAudit};
use loa_settings::app::ConfigStore;
use loa_settings::models::config::OmpConfig;
use loa_settings::models::models_yml::ModelsYml;
use loa_settings::models::selector::Selector;
use loa_trust::{
    Action, Challenge, Denied, FileKeyStore, GrantId, GrantSpec, GrantStore, KeyStore, Narrowing, NodeIdentity, Presented, PublicKey,
    Request, Resource, Revocations, Scope, Verifier, prove, token_scopes,
};
use serde_json::json;
use std::path::Path;
use std::time::{Duration, UNIX_EPOCH};

/// Base timestamp of every generated patch, so journals are byte-identical across languages.
pub const TS: i64 = 1_800_000_000_000;

pub fn options() -> JournalOptions { JournalOptions { snapshot_every: 4, keep_snapshots: 2 } }

pub fn run(command: &str, args: &[String]) {
    let a = |i: usize| args.get(i).map(String::as_str).unwrap_or_else(|| panic!("{command}: missing argument {i}"));
    match command {
        "journal-gen" => journal_gen(Path::new(a(0))),
        "journal-xml" => print!("{}", journal_xml(Path::new(a(0)), a(1), args.get(2).map(|s| s.parse().unwrap()))),
        "journal-info" => println!("{}", journal_info(Path::new(a(0)), a(1))),
        "journal-append" => journal_append(Path::new(a(0)), a(1), a(2)),
        "journal-fork" => journal_fork(Path::new(a(0)), a(1), a(2).parse().unwrap(), a(3)),
        "grants-issue" => grants_issue(a(0), a(1), a(2), a(3), a(4) == "1", a(5).parse().unwrap(), a(6)),
        "grants-receive" => grants_receive(a(0), a(1), a(2), a(3)),
        "grants-reshare" => grants_reshare(a(0), a(1), a(2), a(3), a(4), a(5), a(6).parse().unwrap(), a(7)),
        "grants-verify" => grants_verify(a(0), a(1), a(2), a(3).parse().unwrap(), &args[4..]),
        "key-store" => FileKeyStore::in_dir(Path::new(a(0))).store(&seed(a(1))).unwrap(),
        "key-load" => key_load(a(0)),
        "config-resave" => {
            let config = ConfigStore::new(a(0)).load().unwrap();
            ConfigStore::new(a(1)).save(&config).unwrap();
        }
        "omp-config-edit" => omp_config_edit(a(0)),
        "models-yml-edit" => models_yml_edit(a(0)),
        "audit-add" => audit_add(a(0), a(1), a(2)),
        "audit-dump" => audit_dump(a(0)),
        _ => panic!("unknown command {command}"),
    }
}

pub fn seed(hex: &str) -> [u8; 32] {
    let bytes = hex_decode(hex);
    bytes.try_into().expect("a 32 byte seed")
}

pub fn hex_decode(hex: &str) -> Vec<u8> { (0..hex.len()).step_by(2).map(|i| u8::from_str_radix(&hex[i..i + 2], 16).unwrap()).collect() }

pub fn hex_encode(bytes: &[u8]) -> String { bytes.iter().map(|b| format!("{b:02x}")).collect() }

// ---- journals --------------------------------------------------------------

struct Gen {
    dom: Dom,
    journal: Journal,
    ts: i64,
}

impl Gen {
    fn commit(&mut self, draft: Draft) -> NodeId {
        self.ts += 1;
        let patch = self.dom.commit(draft, self.ts).unwrap();
        self.journal.append_applied(&patch, &self.dom).unwrap();
        patch_node(&patch)
    }
}

fn patch_node(patch: &loa_core::Patch) -> NodeId {
    patch.node
}

fn role(name: &str) -> [(&'static str, Value); 1] { [(attr::ROLE, Value::from(name))] }

/// Session `s-main`: every op and value type, 12 patches, snapshots every 4.
fn journal_gen(root: &Path) {
    let store = Store::new(root, options()).unwrap();
    let mut g = Gen { dom: Dom::new(), journal: store.create("s-main").unwrap(), ts: TS };
    let attrs = [
        (attr::ID, Value::from("s-main")),
        (attr::HARNESS, Value::from("omp")),
        (attr::NODE, Value::from("5a184b243a6a39c4ec42134972be5113c0f23b321f8b02dbd53012b8e3ba1d43")),
        (attr::CREATED, Value::Int(TS)),
        (attr::SCHEMA, Value::Int(1)),
        (attr::TITLE, Value::from("Interop <&> \"quoted\" 'single'")),
        ("x-flag", Value::Bool(true)),
        ("x-ratio", Value::Float(0.25)),
        ("x-blob", Value::Bytes(vec![0, 1, 2, 255])),
        ("x-mixed", Value::List(vec![Value::Int(1), Value::from("two"), Value::Bytes(vec![3]), Value::Float(-1.5), Value::Bool(false)])),
    ];
    let session = g.commit(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, attrs, ""));
    let turn = g.commit(Draft::insert(session, ElementKind::Turn, std::iter::empty::<(&str, Value)>(), ""));
    g.commit(Draft::insert(turn, ElementKind::Message, role("user"), "Why does it fail?\nline two"));
    let answer = g.commit(Draft::insert(turn, ElementKind::Message, role("assistant"), "Because"));
    g.commit(Draft::append(answer, " the lexer"));
    g.commit(Draft::set(answer, "x-tokens", Value::Int(42)));
    let system = g.commit(Draft::insert_at(turn, 0, ElementKind::Message, role("system"), "first"));
    g.commit(Draft::set_text(system, "rewritten"));
    g.commit(Draft::clear(answer, "x-tokens"));
    g.commit(Draft::remove(system));
    g.commit(Draft::append(answer, " drops tokens \u{fc}\u{2713}"));
    let ext = [(attr::HARNESS, Value::from("omp")), ("x-odd name<\u{e9}>", Value::from("v")), ("raw", Value::Float(1e300))];
    g.commit(Draft::insert(session, ElementKind::Ext, ext, "<raw & data>"));
    g.journal.sync().unwrap();
}

fn journal_xml(root: &Path, id: &str, seq: Option<u64>) -> String {
    let store = Store::new(root, options()).unwrap();
    let dom = match seq {
        Some(seq) => store.open(id).unwrap().0.load_at(seq).unwrap(),
        None => store.read(id).unwrap(),
    };
    xml::to_string(&dom)
}

fn journal_info(root: &Path, id: &str) -> serde_json::Value {
    let store = Store::new(root, options()).unwrap();
    let (journal, truncation) = store.open(id).unwrap();
    let parent = journal.parent().map(|p| json!({"session_id": p.session_id, "forked_at": p.forked_at}));
    json!({
        "session_id": journal.session_id(),
        "parent": parent,
        "last_seq": journal.last_seq(),
        "snapshots": journal.snapshot_seqs().collect::<Vec<_>>(),
        "truncated": truncation.is_some(),
    })
}

/// Appends three patches to the last assistant message of `id`, tagged `tag`.
fn journal_append(root: &Path, id: &str, tag: &str) {
    let store = Store::new(root, options()).unwrap();
    let (journal, _) = store.open(id).unwrap();
    let dom = journal.load().unwrap();
    let answer = dom.iter().filter(|n| n.str_attr(attr::ROLE) == Some("assistant")).last().unwrap().id;
    let ts = TS + 1000 + i64::try_from(dom.seq()).unwrap();
    let mut g = Gen { dom, journal, ts };
    g.commit(Draft::append(answer, format!(" +{tag}")));
    g.commit(Draft::set(answer, "x-appended-by", Value::from(tag)));
    let turn = g.dom.get(answer).unwrap().parent;
    g.commit(Draft::insert(turn, ElementKind::Message, role("user"), format!("from {tag}")));
    g.journal.sync().unwrap();
}

fn journal_fork(root: &Path, source: &str, at: u64, new_id: &str) {
    let store = Store::new(root, options()).unwrap();
    let (journal, _) = store.open(source).unwrap();
    let mut fork = journal.fork(at, new_id).unwrap();
    fork.sync().unwrap();
}

// ---- grants ----------------------------------------------------------------

fn folder_scope(path: &str, action: &str) -> Scope { Scope::new(Resource::Folder { path: path.to_owned() }, [action.parse::<Action>().unwrap()]).unwrap() }

fn public(hex: &str) -> PublicKey { PublicKey::from_hex(hex).unwrap() }

/// Issues a folder grant from `issuer_seed` to `holder` and writes its token.
fn grants_issue(db: &str, issuer_seed: &str, holder: &str, folder: &str, reshare: bool, now_ms: i64, out: &str) {
    let store = GrantStore::open(Path::new(db)).unwrap();
    let issuer = NodeIdentity::from_secret_bytes(&seed(issuer_seed));
    let spec = GrantSpec { scopes: vec![folder_scope(folder, "write")], ttl_ms: loa_trust::DEFAULT_TTL_MS, reshare, until_ms: None };
    let issued = store.issue(&issuer, public(holder), spec, now_ms).unwrap();
    std::fs::write(out, &issued.token).unwrap();
    println!("{}", json!({"id": issued.id.as_str(), "expires_ms": issued.expires_ms}));
}

fn grants_receive(db: &str, own_seed: &str, root: &str, token: &str) {
    let store = GrantStore::open(Path::new(db)).unwrap();
    let own = NodeIdentity::from_secret_bytes(&seed(own_seed)).public_key();
    let received = store.receive(&own, &public(root), &std::fs::read(token).unwrap()).unwrap();
    let scopes = received.scopes().unwrap();
    println!(
        "{}",
        json!({"id": received.id.as_str(), "issuer": received.issuer.to_string(), "expires_ms": received.expires_ms, "reshare": received.reshare, "scopes": scopes})
    );
}

/// Re-shares received grant `parent` (a third-party block signed by the holder) narrowed to `folder`/`action`.
#[allow(clippy::too_many_arguments)]
fn grants_reshare(db: &str, holder_seed: &str, parent: &str, new_holder: &str, folder: &str, action: &str, now_ms: i64, out: &str) {
    let store = GrantStore::open(Path::new(db)).unwrap();
    let holder = NodeIdentity::from_secret_bytes(&seed(holder_seed));
    let narrowing = Narrowing { scopes: Some(vec![folder_scope(folder, action)]), ttl_ms: 5 * 60_000, reshare: false };
    let issued = store.reshare(&holder, &GrantId(parent.to_owned()), public(new_holder), narrowing, now_ms).unwrap();
    std::fs::write(out, &issued.token).unwrap();
    println!("{}", json!({"id": issued.id.as_str(), "expires_ms": issued.expires_ms}));
}

struct NoRevocations;

impl Revocations for NoRevocations {
    fn is_revoked(&self, _: &GrantId) -> bool { false }
}

fn denied_kind(denied: &Denied) -> String {
    match denied {
        Denied::BadToken(_) => "bad_token".into(),
        Denied::BrokenChain { block } => format!("broken_chain {block}"),
        Denied::ReshareForbidden { block } => format!("reshare_forbidden {block}"),
        Denied::NotHolder { .. } => "not_holder".into(),
        Denied::BadProof => "bad_proof".into(),
        Denied::Revoked(_) => "revoked".into(),
        Denied::Expired { expired_ms } => format!("expired {expired_ms}"),
        Denied::NotGranted { action, resource } => format!("not_granted {action} {resource}"),
        Denied::Narrowed { action, resource, block } => format!("narrowed {action} {resource} {block}"),
        Denied::Engine(_) => "engine".into(),
    }
}

/// Verifies `token` presented by `requester_seed` at `now_ms`, then authorizes each `action:path`.
fn grants_verify(root: &str, token: &str, requester_seed: &str, now_ms: i64, requests: &[String]) {
    let token = std::fs::read(token).unwrap();
    let requester = NodeIdentity::from_secret_bytes(&seed(requester_seed));
    let challenge = Challenge::random().unwrap();
    let proof = prove(&requester, &challenge, &token);
    let verifier = Verifier::new(public(root), NoRevocations);
    let mut out = serde_json::Map::new();
    out.insert("scopes".into(), json!(token_scopes(&token, &public(root)).map_err(|e| e.to_string())));
    match verifier.verify(Presented { token: &token, proof: &proof }, &requester.public_key(), &challenge, now_ms) {
        Err(denied) => {
            out.insert("verify".into(), json!(denied_kind(&denied)));
        }
        Ok(grant) => {
            out.insert("verify".into(), json!("ok"));
            out.insert("expires_ms".into(), json!(grant.expires_ms()));
            let chain: Vec<_> = grant.chain().iter().map(|l| json!([l.grant.as_str(), l.issuer.to_string(), l.holder.to_string(), l.expires_ms, l.reshare])).collect();
            out.insert("chain".into(), json!(chain));
            let results: Vec<_> = requests
                .iter()
                .map(|r| {
                    let (action, path) = r.split_once(':').unwrap();
                    let request = Request::folder(action.parse().unwrap(), path);
                    grant.authorize(&request, now_ms).map_or_else(|d| denied_kind(&d), |()| "ok".into())
                })
                .collect();
            out.insert("requests".into(), json!(results));
        }
    }
    println!("{}", serde_json::Value::Object(out));
}

// ---- key file --------------------------------------------------------------

fn key_load(dir: &str) {
    use std::os::unix::fs::PermissionsExt;
    let store = FileKeyStore::in_dir(Path::new(dir));
    let secret = store.load().unwrap().expect("a key file");
    let identity = NodeIdentity::from_secret_bytes(secret.as_slice().try_into().unwrap());
    let mode = std::fs::metadata(Path::new(dir).join("node.key")).unwrap().permissions().mode() & 0o777;
    println!("{} {:o}", identity.public_key(), mode);
}

// ---- YAML ------------------------------------------------------------------

/// The role and provider-order edit both sides apply to omp's `config.yml`.
fn omp_config_edit(path: &str) {
    let mut config = OmpConfig::load(Path::new(path)).unwrap();
    config.set_model_role("default", &[Selector::parse("anthropic/claude-sonnet-4:high").unwrap()]).unwrap();
    config.set_model_role("commit", &[Selector::parse("openai/gpt-y").unwrap(), Selector::parse("anthropic/claude-z").unwrap()]).unwrap();
    config.clear_model_role("plan").unwrap();
    config.set_provider_order(&["anthropic".into(), "openai".into()]).unwrap();
    config.save().unwrap();
}

/// Removes provider `gw` from `models.yml`.
fn models_yml_edit(path: &str) {
    let mut models = ModelsYml::load(Path::new(path)).unwrap();
    assert!(models.remove_provider("gw").unwrap());
    models.save().unwrap();
}

// ---- remote audit ----------------------------------------------------------

fn audit_add(db: &str, host: &str, detail: &str) {
    let audit = SqliteAudit::open(Path::new(db)).unwrap();
    let at = UNIX_EPOCH + Duration::from_millis(1_800_000_000_123);
    let record = NewRecord { at, host: host.into(), session_id: "s-1".into(), action: AuditAction::Command, target: "ls -la".into(), outcome: Outcome::Ok, detail: detail.into() };
    audit.record(record).unwrap();
}

fn audit_dump(db: &str) {
    let audit = SqliteAudit::open(Path::new(db)).unwrap();
    let rows = audit.query(&AuditQuery::default()).unwrap();
    let rows: Vec<_> = rows
        .iter()
        .map(|r| {
            let at = r.at.duration_since(UNIX_EPOCH).unwrap().as_millis() as i64;
            json!([r.id, at, r.host, r.session_id, r.action.as_str(), r.target, r.outcome.as_str(), r.detail])
        })
        .collect();
    println!("{}", json!(rows));
}
