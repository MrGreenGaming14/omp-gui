use super::*;
use crate::key::{Slot, load_identity};
use crate::token::{Chain, attenuate, token_scopes};
use Action::*;
use futures::executor::block_on;
use omgui_core::NodeId;
use omgui_util::error::{Errc, Error, Result};

const NOW: i64 = 1_800_000_000_000;
const TTL: i64 = 60_000;
const AGENT_ACTIONS: [Action; 5] = [Read, Submit, Approve, Run, Handoff];

fn key(byte: u8) -> NodeIdentity { NodeIdentity::from_secret_bytes(&[byte; 32]) }
fn scope(resource: Resource, action: Action) -> Scope { Scope::new(resource, [action]).unwrap() }
fn store() -> GrantStore { GrantStore::open(std::path::Path::new(":memory:")).unwrap() }
fn session(id: &str, project: Option<&str>, created_ms: i64) -> SessionFacts { SessionFacts { id: id.into(), project: project.map(str::to_owned), created_ms } }
fn abs(path: &str) -> String { if cfg!(windows) && path.starts_with('/') { format!("C:{}", path.replace('/', "\\")) } else { path.to_owned() } }
fn folder(path: &str) -> Resource { Resource::Folder { path: abs(path) } }
fn verify(root: &NodeIdentity, store: &GrantStore, holder: &NodeIdentity, token: &[u8], now: i64) -> Result<VerifiedGrant> {
    let challenge = Challenge([19; 32]);
    store.verify(&root.public_key(), token, &prove(holder, &challenge, token), &holder.public_key(), &challenge, now)
}
fn issue(root: &NodeIdentity, store: &GrantStore, holder: &NodeIdentity, scopes: Vec<Scope>, reshare: bool) -> IssuedGrant {
    store.issue(root, holder.public_key(), GrantSpec { scopes, ttl_ms: TTL, reshare, until_ms: None }, NOW).unwrap()
}
fn fails<T: std::fmt::Debug>(result: Result<T>, code: Errc, text: &str) -> bool { matches!(result, Err(Error { code: c, msg }) if c == code && msg.contains(text)) }

#[test]
fn authorize_matrix_covers_every_kind_and_prefix_traps() {
    let (root, alice, store) = (key(1), key(2), store());
    let given = vec![
        scope(Resource::Session { id: "one".into() }, Suggest),
        scope(Resource::Prompt { session: "two".into(), turn: NodeId(3) }, View),
        scope(Resource::Project { id: "work".into() }, Fork),
        scope(Resource::FutureSessions { after_ms: NOW }, Drive),
        scope(Resource::Ssh { host: "box".into() }, Read),
        scope(Resource::Surface { uri: "surface://browser/tab".into() }, View),
        scope(Resource::Sandbox, Exec),
        scope(folder("/srv/share"), Write),
    ];
    let issued = issue(&root, &store, &alice, given.clone(), false);
    let grant = verify(&root, &store, &alice, &issued.token, NOW).unwrap();
    let (one, two, onex) = (session("one", None, 0), session("two", None, 0), session("one-more", None, 0));
    let (work, new, old) = (session("w", Some("work"), 0), session("n", None, NOW), session("o", Some("workshop"), NOW - 1));
    let paths = ["/srv/share/docs/deep", "/srv/share", "/srv/shared", "/srv", "srv/share", "/srv/share/../etc"].map(abs);
    let rows = [
        (Request::session(Suggest, &one), true), (Request::session(View, &one), true), (Request::session(Drive, &one), false),
        (Request::session(View, &onex), false), (Request::turn(View, &two, NodeId(3)), true), (Request::turn(View, &two, NodeId(4)), false),
        (Request::session(View, &two), false), (Request::session(Fork, &work), true), (Request::session(Drive, &work), false),
        (Request::session(Drive, &new), true), (Request::session(View, &old), false), (Request::ssh(Read, "box"), true),
        (Request::ssh(Exec, "box"), false), (Request::ssh(Read, "box2"), false), (Request::surface(View, "surface://browser/tab"), true),
        (Request::surface(Drive, "surface://browser/tab"), false), (Request::surface(View, "surface://browser/tab2"), false),
        (Request::sandbox(Exec), true), (Request::folder(Write, &paths[0]), true), (Request::folder(Read, &paths[1]), true),
        (Request::folder(Read, &paths[2]), false), (Request::folder(Read, &paths[3]), false), (Request::folder(Read, &paths[4]), false),
        (Request::folder(Read, &paths[5]), false), (Request::ssh(Read, "/srv/share"), false),
    ];
    for (request, allowed) in rows {
        let result = grant.authorize(&request, NOW);
        assert!(if allowed { result.is_ok() } else { fails(result.clone(), Errc::PermissionDenied, "right on this") }, "{request:?}: {result:?}");
    }
    assert!(fails(grant.authorize(&Request::sandbox(Exec), NOW + TTL), Errc::PermissionDenied, "expired"));
    for scope in &given {
        assert!(fails(Scope::new(scope.resource.clone(), [Handoff]), Errc::InvalidArgument, "`handoff`"), "{:?}", scope.resource);
    }
    let sorted = |mut s: Vec<Scope>| { s.sort_by_key(|s| format!("{:?}", s.resource)); s };
    assert_eq!(sorted(token_scopes(&issued.token, &root.public_key()).unwrap()), sorted(given));

    for action in AGENT_ACTIONS {
        let request = Request::personal_agent(action);
        assert!(fails(grant.authorize(&request, NOW), Errc::PermissionDenied, "right on this personal agent"));

        let scopes = vec![scope(Resource::PersonalAgent, action)];
        let issued = issue(&root, &store, &alice, scopes.clone(), false);
        assert_eq!(token_scopes(&issued.token, &root.public_key()).unwrap(), scopes);
        let enrollment = verify(&root, &store, &alice, &issued.token, NOW).unwrap();
        let last_live_ms = issued.expires_ms - 1;
        enrollment.authorize(&request, last_live_ms).unwrap();
        assert!(fails(enrollment.authorize(&request, issued.expires_ms), Errc::PermissionDenied, "expired"));
        for other in AGENT_ACTIONS.into_iter().filter(|other| *other != action) {
            assert!(
                fails(enrollment.authorize(&Request::personal_agent(other), NOW), Errc::PermissionDenied, "right on this personal agent"),
                "{action} must not grant {other}",
            );
        }
        assert!(fails(enrollment.authorize(&Request::sandbox(Exec), NOW), Errc::PermissionDenied, "right on this sandbox"));
    }
    assert!(fails(Scope::new(Resource::PersonalAgent, [Exec]), Errc::InvalidArgument, "`exec`"));
    assert!(fails(Scope::new(Resource::Sandbox, [Run]), Errc::InvalidArgument, "`run`"));
    assert_grant_cannot_be_reshared(&root, &store, &alice, scope(Resource::PersonalAgent, Read));

    assert!(fails(Scope::new(Resource::Ssh { host: "b".into() }, [View]), Errc::InvalidArgument, "`view`"));
    assert!(fails(Scope::new(Resource::Project { id: "p".into() }, []), Errc::InvalidArgument, "at least one action"));
    assert_eq!(Scope::new(Resource::Surface { uri: "s".into() }, [Drive]).unwrap().actions, [View, Drive].into());
    for bad in ["relative", "/a/../b", "/a/", "/a//b", ""] {
        assert!(fails(Scope::new(folder(bad), [Read]), Errc::InvalidArgument, "normalized absolute path"), "{bad:?}");
    }
}

fn assert_grant_cannot_be_reshared(root: &NodeIdentity, issuer: &GrantStore, alice: &NodeIdentity, restricted: Scope) {
    let scopes = vec![scope(Resource::Sandbox, Exec), restricted];
    let spec = GrantSpec { scopes: scopes.clone(), ttl_ms: TTL, reshare: true, until_ms: None };
    assert!(fails(issuer.issue(root, alice.public_key(), spec, NOW), Errc::InvalidArgument, "may not be re-shared"));

    let enrollment = issue(root, issuer, alice, scopes, false);
    let (holder, bob) = (store(), key(3));
    holder.receive(&alice.public_key(), &root.public_key(), &enrollment.token).unwrap();
    let narrowing = Narrowing { scopes: None, ttl_ms: TTL, reshare: false };
    assert!(fails(holder.reshare(alice, &enrollment.id, bob.public_key(), narrowing, NOW), Errc::PermissionDenied, "may not be re-shared"));

    // A holder that bypasses GrantStore::reshare still cannot present a delegated token.
    let chain = Chain::parse(&enrollment.token, &root.public_key()).unwrap();
    let token = attenuate(&chain, alice, &GrantId::random(), &bob.public_key(), None, enrollment.expires_ms, false).unwrap();
    assert!(fails(verify(root, issuer, &bob, &token, NOW), Errc::PermissionDenied, "may not be re-shared"));
}

#[test]
fn maestro_handoff_revocation_leaves_existing_agent_rights_intact() {
    let (root, alice, issuer) = (key(1), key(2), store());
    let prior = [Read, Submit, Approve, Run];
    let legacy = issue(&root, &issuer, &alice, vec![Scope::new(Resource::PersonalAgent, prior).unwrap()], false);
    let handoff = issue(&root, &issuer, &alice, vec![scope(Resource::PersonalAgent, Handoff)], false);
    let request = Request::personal_agent(Handoff);
    verify(&root, &issuer, &alice, &handoff.token, NOW).unwrap().authorize(&request, NOW).unwrap();

    issuer.revoke(&root.public_key(), &handoff.id, NOW + 1).unwrap();
    assert!(fails(verify(&root, &issuer, &alice, &handoff.token, NOW + 2), Errc::PermissionDenied, "revoked"));
    let legacy = verify(&root, &issuer, &alice, &legacy.token, NOW + 2).unwrap();
    assert!(fails(legacy.authorize(&request, NOW + 2), Errc::PermissionDenied, "right on this personal agent"));
    for action in prior {
        legacy.authorize(&Request::personal_agent(action), NOW + 2).unwrap();
    }
}

#[test]
fn maestro_history_scope_is_exact_read_only_and_expires() {
    let (root, alice, store) = (key(1), key(2), store());
    let (agent, other_agent) = (key(3).public_key().to_string(), key(4).public_key().to_string());
    let run_id = "run";
    let resource = Resource::RunHistory { agent: agent.clone(), run_id: run_id.into() };
    let scopes = vec![scope(resource.clone(), Read)];
    let issued = issue(&root, &store, &alice, scopes.clone(), false);
    assert_eq!(token_scopes(&issued.token, &root.public_key()).unwrap(), scopes);
    let history = verify(&root, &store, &alice, &issued.token, NOW).unwrap();
    let request = Request::run_history(Read, &agent, run_id);
    history.authorize(&request, issued.expires_ms - 1).unwrap();
    assert!(fails(history.authorize(&request, issued.expires_ms), Errc::PermissionDenied, "expired"));
    for denied in [
        Request::run_history(Read, &agent, "run-more"),
        Request::run_history(Read, &other_agent, run_id),
        Request::personal_agent(Read),
    ] {
        assert!(fails(history.authorize(&denied, NOW), Errc::PermissionDenied, "right on this"), "{denied:?}");
    }
    for &action in Action::ALL.iter().filter(|&&a| a != Read) {
        assert!(fails(Scope::new(resource.clone(), [action]), Errc::InvalidArgument, "don't support"), "{action}");
        assert!(fails(history.authorize(&Request::run_history(action, &agent, run_id), NOW), Errc::PermissionDenied, "right on this"));
    }

    let issued = issue(&root, &store, &alice, vec![scope(Resource::PersonalAgent, Read), scope(Resource::Ssh { host: agent.clone() }, Read)], false);
    let unrelated = verify(&root, &store, &alice, &issued.token, NOW).unwrap();
    assert!(fails(unrelated.authorize(&request, NOW), Errc::PermissionDenied, "right on this run history"));
}

#[test]
fn maestro_history_scope_requires_a_canonical_agent_and_nonempty_run() {
    let agent = key(1).public_key().to_string();
    for (agent, run_id) in [
        (agent.to_uppercase(), "run"),
        (agent[..63].to_owned(), "run"),
        ("x".repeat(64), "run"),
        (agent, ""),
    ] {
        let resource = Resource::RunHistory { agent, run_id: run_id.into() };
        assert!(fails(Scope::new(resource, [Read]), Errc::InvalidArgument, "canonical agent public key"));
    }
}

#[test]
fn maestro_file_writer_needs_the_exact_workspace_authority_and_never_grants_execution() {
    let (root, storage, writer, grants) = (key(1), key(2), key(3), store());
    let id = "files-v1-a0123456789bcdef0123456789abcdef";
    let agent = root.public_key().to_string();
    let workspace = |id: &str| Resource::RunHistory { agent: agent.clone(), run_id: id.into() };
    let right = scope(workspace(id), Write);
    let token = issue(&root, &grants, &writer, vec![right.clone()], false);
    let proof = verify(&root, &grants, &writer, &token.token, NOW).unwrap();
    for a in [Read, Write] { proof.authorize(&Request::run_history(a, &agent, id), NOW).unwrap(); }
    for denied in [Request::personal_agent(Run), Request::personal_agent(Approve), Request::run_history(Write, &agent, "run")] {
        assert_eq!(proof.authorize(&denied, NOW).unwrap_err().code, Errc::PermissionDenied);
    }
    for other in ["files-v1-", "files-v1-0123", "files-v1-A0123456789bcdef0123456789abcdef", "source-v1-private"] {
        assert_eq!(Scope::new(workspace(other), [Write]).unwrap_err().code, Errc::InvalidArgument);
    }
    let spec = |scopes| GrantSpec { scopes, ttl_ms: TTL, reshare: false, until_ms: None };
    assert_eq!(grants.issue(&storage, writer.public_key(), spec(vec![right.clone()]), NOW).unwrap_err().code, Errc::PermissionDenied);
    assert_eq!(grants.issue(&root, writer.public_key(), spec(vec![right.clone(), scope(Resource::PersonalAgent, Read)]), NOW).unwrap_err().code, Errc::InvalidArgument);
    let delegable = GrantSpec { reshare: true, ..spec(vec![right.clone()]) };
    assert!(fails(grants.issue(&root, writer.public_key(), delegable, NOW), Errc::InvalidArgument, "may not be re-shared"));
    let holder = store();
    holder.receive(&writer.public_key(), &root.public_key(), &token.token).unwrap();
    let narrowing = Narrowing { scopes: None, ttl_ms: TTL, reshare: false };
    assert!(fails(holder.reshare(&writer, &token.id, storage.public_key(), narrowing, NOW), Errc::PermissionDenied, "may not be re-shared"));

    // Verification must also reject a perfectly signed token minted outside our issuance API.
    let wrong = crate::token::mint(&storage, &GrantId::random(), &writer.public_key(), &[right], NOW + TTL, false).unwrap();
    let grant = verify(&storage, &grants, &writer, &wrong, NOW).unwrap();
    assert_eq!(grant.authorize(&Request::run_history(Write, &agent, id), NOW).unwrap_err().code, Errc::PermissionDenied);
}

#[test]
fn maestro_history_grants_cannot_be_reshared() {
    let (root, alice, store) = (key(1), key(2), store());
    let resource = Resource::RunHistory { agent: root.public_key().to_string(), run_id: "run".into() };
    assert_grant_cannot_be_reshared(&root, &store, &alice, scope(resource, Read));
}

#[test]
fn reshare_chain_narrows_needs_the_holder_key_and_stops_at_revocation() {
    let (root, alice, bob, carol) = (key(6), key(7), key(8), key(9));
    let (issuer, alice_store, bob_store, carol_store) = (store(), store(), store(), store());
    let one = Resource::Session { id: "one".into() };
    let parent = issue(&root, &issuer, &alice, vec![scope(one.clone(), Drive), scope(folder("/srv"), Write)], true);
    alice_store.receive(&alice.public_key(), &root.public_key(), &parent.token).unwrap();
    let narrowing = Narrowing { scopes: Some(vec![scope(one, View), scope(folder("/srv/docs"), Read)]), ttl_ms: 2 * TTL, reshare: true };
    let child = alice_store.reshare(&alice, &parent.id, bob.public_key(), narrowing, NOW).unwrap();
    assert_eq!(child.expires_ms, parent.expires_ms);

    let nonce = Challenge([17; 32]);
    let stolen = prove(&carol, &nonce, &child.token);
    let present = |who: &NodeIdentity| issuer.verify(&root.public_key(), &child.token, &stolen, &who.public_key(), &nonce, NOW);
    assert!(fails(present(&carol), Errc::PermissionDenied, "was issued to"));
    assert!(fails(present(&bob), Errc::Auth, "proof"));

    let grant = verify(&root, &issuer, &bob, &child.token, NOW).unwrap();
    assert_eq!(grant.chain().len(), 2);
    let s1 = session("one", None, NOW);
    assert!(grant.authorize(&Request::session(View, &s1), NOW).is_ok());
    assert!(grant.authorize(&Request::folder(Read, &abs("/srv/docs/x")), NOW).is_ok());
    for denied in [Request::session(Drive, &s1), Request::folder(Read, &abs("/srv")), Request::folder(Write, &abs("/srv/docs"))] {
        assert!(fails(grant.authorize(&denied, NOW), Errc::PermissionDenied, "re-share 1 narrowed"), "{denied:?}");
    }

    bob_store.receive(&bob.public_key(), &root.public_key(), &child.token).unwrap();
    let last = Narrowing { scopes: Some(vec![scope(folder("/srv/docs"), Read)]), ttl_ms: TTL, reshare: false };
    let grandchild = bob_store.reshare(&bob, &child.id, carol.public_key(), last, NOW).unwrap();
    let carols = verify(&root, &issuer, &carol, &grandchild.token, NOW).unwrap();
    assert!(carols.authorize(&Request::folder(Read, &abs("/srv/docs")), NOW).is_ok());
    assert!(carols.authorize(&Request::session(View, &s1), NOW).is_err());
    carol_store.receive(&carol.public_key(), &root.public_key(), &grandchild.token).unwrap();
    let again = Narrowing { scopes: None, ttl_ms: TTL, reshare: false };
    assert!(fails(carol_store.reshare(&carol, &grandchild.id, alice.public_key(), again, NOW), Errc::PermissionDenied, "may not be re-shared"));

    issuer.revoke(&root.public_key(), &parent.id, NOW + 1).unwrap();
    assert!(fails(verify(&root, &issuer, &carol, &grandchild.token, NOW + 2), Errc::PermissionDenied, "revoked"));
    assert!(fails(issuer.renew(&root, &parent.id, &alice.public_key(), NOW + 2), Errc::PermissionDenied, "revoked"));
}

#[test]
fn renewal_refreshes_honours_the_end_and_stops_after_refusal() {
    let (root, alice, issuer, holder) = (key(15), key(16), store(), store());
    let issued = issue(&root, &issuer, &alice, vec![scope(Resource::Session { id: "s".into() }, View)], false);
    holder.receive(&alice.public_key(), &root.public_key(), &issued.token).unwrap();
    assert!(fails(issuer.renew(&root, &issued.id, &key(99).public_key(), NOW), Errc::PermissionDenied, "doesn't hold"));
    let renew = |_: PublicKey, id: GrantId| {
        let answer = issuer.renew(&root, &id, &alice.public_key(), NOW + 40_000).map(|g| g.token);
        async move { answer.map_err(|e| Error::new(Errc::Rejected, e.msg)) }
    };
    let round = |now| block_on(holder.renew_due(&alice.public_key(), 30_000, now, renew)).unwrap();
    assert!(round(NOW + 20_000).is_empty());
    assert!(matches!(round(NOW + 40_000).as_slice(), [(_, Ok(_))]));

    let until = NOW + TTL / 2;
    assert_eq!(issuer.extend(&root, &issued.id, Some(until), NOW).unwrap().expires_ms, until);
    assert!(fails(issuer.renew(&root, &issued.id, &alice.public_key(), until), Errc::PermissionDenied, "has ended"));
    issuer.extend(&root, &issued.id, None, until).unwrap();
    let records = issuer.issued().unwrap();
    assert_eq!((records.len(), records[0].holder, records[0].until_ms), (1, alice.public_key(), None));

    issuer.revoke(&root.public_key(), &issued.id, NOW + 41_000).unwrap();
    assert!(issuer.issued().unwrap()[0].revoked_ms.is_some());
    assert!(matches!(round(NOW + 80_000).as_slice(), [(_, Err(Error { code: Errc::Rejected, .. }))]));
    assert!(round(NOW + 200_000).is_empty());
}

#[test]
fn key_file_migrates_into_the_primary_store_and_bad_values_never_switch() {
    let dir = std::env::temp_dir().join(format!("omgui-trust-keys-{}", std::process::id()));
    let (primary, file) = (dir.join("primary.key"), dir.join("node.key"));
    Slot::File(file.clone()).store(&[5; 32]).unwrap();
    #[cfg(unix)]
    assert_eq!(std::os::unix::fs::PermissionsExt::mode(&std::fs::metadata(&file).unwrap().permissions()) & 0o777, 0o600);
    let (moved, source) = load_identity(&Slot::File(primary.clone()), &file).unwrap();
    assert_eq!((moved.public_key(), source), (key(5).public_key(), KeySource::Keychain));
    assert!(!file.exists() && std::fs::read(&primary).unwrap() == [5; 32]);
    std::fs::write(&primary, [1, 2, 3]).unwrap();
    assert!(fails(load_identity(&Slot::File(primary), &file), Errc::Corrupt, "3 bytes"));
    assert!(!file.exists());
    let _ = std::fs::remove_dir_all(&dir);
}

#[cfg(windows)]
#[test]
fn persisted_key_does_not_inherit_access() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("node.key");
    Slot::File(path.clone()).store(&[7; 32]).unwrap();
    Slot::File(path.clone()).store(&[8; 32]).unwrap();
    assert_eq!(std::fs::read(&path).unwrap(), [8; 32]);
    let out = std::process::Command::new("icacls.exe").arg(&path).output().unwrap();
    let text = String::from_utf8_lossy(&out.stdout);
    assert_eq!(text.lines().take_while(|line| !line.trim().is_empty()).count(), 1, "{text}");
    assert!(!text.contains("(I)"), "{text}");
    let who = std::process::Command::new("whoami").output().unwrap();
    let account = String::from_utf8_lossy(&who.stdout).trim().to_lowercase();
    assert!(text.lines().next().unwrap().to_lowercase().contains(&format!("{account}:(f)")), "{text}");
}

#[test]
fn one_key_for_iroh_biscuit_and_the_bus() {
    let id = key(42);
    let iroh = iroh_base::SecretKey::from_bytes(id.secret_bytes()).public();
    assert_eq!(PublicKey::from(iroh), id.public_key());
    assert_eq!(iroh_base::PublicKey::try_from(id.public_key()).unwrap(), iroh);
    assert_eq!(iroh.to_string().parse::<PublicKey>().unwrap().to_string(), iroh.to_string());
    assert_eq!(PublicKey::from(omgui_bus::NodeKey::from(id.public_key())), id.public_key());
    let signature = id.sign(b"dial me");
    iroh.verify(b"dial me", &iroh_base::Signature::from_bytes(&signature)).unwrap();
    assert!(id.public_key().verify(b"dial me", &signature) && !id.public_key().verify(b"dial you", &signature));
    assert!("not a key".parse::<PublicKey>().is_err());
}

#[test]
fn tokens_minted_before_the_kind_table_still_verify() {
    let token = include_bytes!("../tests/fixtures/v1_reshared_token.bin");
    let (root, store) = (key(1), store());
    let grant = verify(&root, &store, &key(3), token, NOW).unwrap();
    assert_eq!(grant.chain().len(), 2);
    let one = session("one", None, 0);
    assert!(grant.authorize(&Request::session(View, &one), NOW).is_ok());
    if cfg!(unix) {
        assert!(grant.authorize(&Request::folder(Read, "/srv/share/docs/a"), NOW).is_ok());
    }
    assert!(fails(grant.authorize(&Request::session(Drive, &one), NOW), Errc::PermissionDenied, "narrowed"));
    assert!(fails(grant.authorize(&Request::sandbox(Exec), NOW), Errc::PermissionDenied, "narrowed"));
    let scopes = token_scopes(token, &root.public_key()).unwrap();
    assert!(!scopes.iter().any(|scope| scope.resource == Resource::PersonalAgent));
    assert!(scopes.contains(&scope(Resource::Prompt { session: "two".into(), turn: NodeId(3) }, View)));
    assert!(scopes.contains(&scope(Resource::FutureSessions { after_ms: NOW }, Suggest)));
    for action in AGENT_ACTIONS {
        let denied = grant.authorize(&Request::personal_agent(action), NOW).unwrap_err();
        assert_eq!(denied.code, Errc::PermissionDenied);
    }
    let agent = root.public_key().to_string();
    assert!(!scopes.iter().any(|scope| matches!(scope.resource, Resource::RunHistory { .. })));
    assert_eq!(grant.authorize(&Request::run_history(Read, &agent, "one"), NOW).unwrap_err().code, Errc::PermissionDenied);
}
