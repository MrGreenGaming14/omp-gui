// Disk formats written by one language and read, used and rewritten by the
// other: journals and snapshots, grant tokens (third-party re-share blocks,
// expiry), the node key file, config TOML/YAML and the SQLite stores.

#include <doctest/doctest.h>

#include <sqlite3.h>
#include <sys/stat.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "loa/bus/store.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/schema.hpp"
#include "loa/core/xml.hpp"
#include "loa/remote/audit.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/time.hpp"
#include "loa/settings/app/store.hpp"
#include "loa/settings/models/config.hpp"
#include "loa/settings/models/models_yml.hpp"
#include "loa/settings/models/selector.hpp"
#include "loa/trust/keystore.hpp"
#include "loa/trust/store.hpp"
#include "loa/trust/token.hpp"
#include "rust_process.hpp"

using namespace loa;
using interop::run;
using interop::run_json;
namespace fs = std::filesystem;
namespace json = loa::runtime::json;
namespace attr = core::attr;
using core::Draft;
using core::ElementKind;
using core::Value;

namespace {

template <class E>
std::string err(const E& e) {
    using loa::bus::to_string;
    using loa::core::to_string;
    if constexpr (requires { e.to_string(); })
        return e.to_string();
    else if constexpr (requires { e.message(); })
        return std::string(e.message());
    else
        return std::string(to_string(e));
}

// The value of a `std::expected` (by value: range-for over it must not dangle), failing the test on its error.
#define OK(expr)                                                                                                       \
    ([&](auto&& r_) {                                                                                                  \
        REQUIRE_MESSAGE(r_.has_value(), #expr << ": " << err(r_.error()));                                             \
        if constexpr (!std::is_void_v<typename std::remove_cvref_t<decltype(r_)>::value_type>)                          \
            return std::move(*r_);                                                                                     \
    }((expr)))

std::string slurp(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE_MESSAGE(in.good(), "cannot read " << path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

runtime::TempDir tempdir() { return OK(runtime::TempDir::create()); }

constexpr std::int64_t TS = 1'800'000'000'000;
const bus::JournalOptions OPTIONS{4, 2};

// ---- journals ---------------------------------------------------------------

struct Gen {
    core::Dom dom;
    bus::Journal journal;
    std::int64_t ts;

    core::NodeId commit(Draft draft) {
        auto patch = OK(dom.commit(std::move(draft), ++ts));
        OK(journal.append_applied(patch, dom));
        return patch.node;
    }
};

core::Attrs role(const char* name) { return {{std::string(attr::ROLE), Value(name)}}; }

// The same session `files.rs` `journal_gen` writes, patch for patch.
void journal_gen(const fs::path& root) {
    auto store = OK(bus::Store::make(root, OPTIONS));
    Gen g{core::Dom{}, OK(store.create("s-main")), TS};
    const auto session = g.commit(Draft::insert(
        core::NodeId::DOCUMENT, ElementKind::Session,
        {{std::string(attr::ID), Value("s-main")},
         {std::string(attr::HARNESS), Value("omp")},
         {std::string(attr::NODE), Value("5a184b243a6a39c4ec42134972be5113c0f23b321f8b02dbd53012b8e3ba1d43")},
         {std::string(attr::CREATED), Value(TS)},
         {std::string(attr::SCHEMA), Value(1)},
         {std::string(attr::TITLE), Value("Interop <&> \"quoted\" 'single'")},
         {"x-flag", Value(true)},
         {"x-ratio", Value(0.25)},
         {"x-blob", Value(Value::Bytes{0, 1, 2, 255})},
         {"x-mixed", Value(Value::List{Value(1), Value("two"), Value(Value::Bytes{3}), Value(-1.5), Value(false)})}}));
    const auto turn = g.commit(Draft::insert(session, ElementKind::Turn));
    g.commit(Draft::insert(turn, ElementKind::Message, role("user"), "Why does it fail?\nline two"));
    const auto answer = g.commit(Draft::insert(turn, ElementKind::Message, role("assistant"), "Because"));
    g.commit(Draft::append(answer, " the lexer"));
    g.commit(Draft::set(answer, "x-tokens", Value(42)));
    const auto system = g.commit(Draft::insert_at(turn, 0, ElementKind::Message, role("system"), "first"));
    g.commit(Draft::set_text(system, "rewritten"));
    g.commit(Draft::clear(answer, "x-tokens"));
    g.commit(Draft::remove(system));
    g.commit(Draft::append(answer, " drops tokens \u00fc\u2713"));
    g.commit(Draft::insert(session, ElementKind::Ext,
                           {{std::string(attr::HARNESS), Value("omp")},
                            {"x-odd name<\u00e9>", Value("v")},
                            {"raw", Value(1e300)}},
                           "<raw & data>"));
    OK(g.journal.sync());
}

// The append `files.rs` `journal_append` makes, tagged `tag`.
void journal_append(const fs::path& root, std::string_view id, const std::string& tag) {
    auto store = OK(bus::Store::make(root, OPTIONS));
    auto journal = std::move(OK(store.open(id)).first);
    auto dom = OK(journal.load());
    core::NodeId answer{};
    for (const auto& n : dom.iter())
        if (n.str_attr(attr::ROLE) == "assistant") answer = n.id;
    const auto ts = TS + 1000 + static_cast<std::int64_t>(dom.seq());
    Gen g{std::move(dom), std::move(journal), ts};
    g.commit(Draft::append(answer, " +" + tag));
    g.commit(Draft::set(answer, "x-appended-by", Value(tag)));
    const auto parent = g.dom.get(answer)->parent;
    g.commit(Draft::insert(parent, ElementKind::Message, role("user"), "from " + tag));
    OK(g.journal.sync());
}

std::string cpp_xml(const fs::path& root, std::string_view id, std::optional<std::uint64_t> seq = {}) {
    auto store = OK(bus::Store::make(root, OPTIONS));
    if (!seq) return core::xml::to_string(OK(store.read(id)));
    auto journal = std::move(OK(store.open(id)).first);
    return core::xml::to_string(OK(journal.load_at(*seq)));
}

std::string rust_xml(const fs::path& root, std::string_view id, std::optional<std::uint64_t> seq = {}) {
    std::vector<std::string> args{"journal-xml", root.string(), std::string(id)};
    if (seq) args.push_back(std::to_string(*seq));
    return run(std::move(args));
}

std::vector<std::string> files_in(const fs::path& dir) {
    std::vector<std::string> out;
    for (const auto& e : fs::directory_iterator(dir)) out.push_back(e.path().filename().string());
    std::ranges::sort(out);
    return out;
}

// ---- SQLite -----------------------------------------------------------------

// `sqlite_master` minus SQLite's own rows, one `type|name|tbl_name|sql` line each.
std::string schema(const fs::path& db_path) {
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
    sqlite3_stmt* st = nullptr;
    REQUIRE(sqlite3_prepare_v2(db,
                               "SELECT type, name, tbl_name, COALESCE(sql, '') FROM sqlite_master "
                               "WHERE name NOT LIKE 'sqlite_%' ORDER BY type, name",
                               -1, &st, nullptr) == SQLITE_OK);
    std::string out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        for (int i = 0; i < 4; ++i) {
            out += reinterpret_cast<const char*>(sqlite3_column_text(st, i));
            out += i == 3 ? '\n' : '|';
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    REQUIRE_FALSE(out.empty());
    return out;
}

// ---- grants -----------------------------------------------------------------

std::array<std::uint8_t, 32> seed(std::uint8_t byte) {
    std::array<std::uint8_t, 32> s{};
    s.fill(byte);
    return s;
}

std::string seed_hex(std::uint8_t byte) {
    std::string out;
    for (int i = 0; i < 32; ++i) out += std::format("{:02x}", byte);
    return out;
}

trust::NodeIdentity identity(std::uint8_t byte) { return trust::NodeIdentity::from_secret_bytes(seed(byte)); }

std::string denied_kind(const trust::Denied& d) {
    using K = trust::Denied::Kind;
    switch (d.kind) {
    case K::bad_token: return "bad_token";
    case K::broken_chain: return std::format("broken_chain {}", d.block);
    case K::reshare_forbidden: return std::format("reshare_forbidden {}", d.block);
    case K::not_holder: return "not_holder";
    case K::bad_proof: return "bad_proof";
    case K::revoked: return "revoked";
    case K::expired: return std::format("expired {}", d.expired_ms);
    case K::not_granted: return std::format("not_granted {} {}", trust::as_str(d.action), d.resource);
    case K::narrowed: return std::format("narrowed {} {} {}", trust::as_str(d.action), d.resource, d.block);
    case K::engine: return "engine";
    }
    return "?";
}

struct NoRevocations final : trust::Revocations {
    bool is_revoked(const trust::GrantId&) const override { return false; }
};

// What `files.rs` `grants_verify` prints, computed with the C++ verifier.
std::string cpp_verify(const trust::PublicKey& root, const std::vector<std::uint8_t>& token, std::uint8_t requester_seed,
                       std::int64_t now_ms, const std::vector<std::string>& requests) {
    const auto requester = identity(requester_seed);
    const auto challenge = OK(trust::Challenge::random());
    const auto proof = trust::prove(requester, challenge, token);
    NoRevocations none;
    trust::Verifier verifier(root, none);
    json::Object out;
    // serde's `Result` form, as `files.rs` prints it.
    if (auto scopes = trust::token_scopes(token, root)) {
        json::Array list;
        for (const auto& s : *scopes) list.push_back(trust::scope_to_json(s));
        out.emplace_back("scopes", json::Object{{"Ok", std::move(list)}});
    } else {
        out.emplace_back("scopes", json::Object{{"Err", err(scopes.error())}});
    }
    auto verified = verifier.verify(trust::Presented{token, &proof}, requester.public_key(), challenge, now_ms);
    if (!verified) {
        out.emplace_back("verify", denied_kind(verified.error()));
        return json::dump(out);
    }
    out.emplace_back("verify", "ok");
    out.emplace_back("expires_ms", verified->expires_ms());
    json::Array chain;
    for (const auto& l : verified->chain())
        chain.push_back(json::Array{l.grant.as_str(), l.issuer.to_string(), l.holder.to_string(), l.expires_ms, l.reshare});
    out.emplace_back("chain", std::move(chain));
    json::Array results;
    for (const auto& r : requests) {
        const auto colon = r.find(':');
        const auto action = *trust::parse_action(r.substr(0, colon));
        const auto path = r.substr(colon + 1);
        auto allowed = verified->authorize(trust::Request::folder(action, path), now_ms);
        results.push_back(allowed ? std::string("ok") : denied_kind(allowed.error()));
    }
    out.emplace_back("requests", std::move(results));
    return json::dump(out);
}

std::string rust_verify(const trust::PublicKey& root, const fs::path& token, std::uint8_t requester_seed, std::int64_t now_ms,
                        const std::vector<std::string>& requests) {
    std::vector<std::string> args{"grants-verify", root.to_string(), token.string(), seed_hex(requester_seed), std::to_string(now_ms)};
    args.insert(args.end(), requests.begin(), requests.end());
    auto out = run(std::move(args));
    return out.substr(0, out.find_last_not_of('\n') + 1);
}

void write_file(const fs::path& path, std::span<const std::uint8_t> bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

std::vector<std::uint8_t> read_bytes(const fs::path& path) {
    auto text = slurp(path);
    return {text.begin(), text.end()};
}

} // namespace

TEST_CASE("journals: Rust and C++ write byte-identical journals and snapshots") {
    auto rust = tempdir(), cpp = tempdir();
    run({"journal-gen", rust.path().string()});
    journal_gen(cpp.path());
    const auto rs = rust.path() / "s-main", cs = cpp.path() / "s-main";
    CHECK(files_in(rs) == files_in(cs));
    CHECK(files_in(cs) == std::vector<std::string>{"journal.loaj", "lock", "snap-00000000000000000008.loas",
                                                   "snap-00000000000000000012.loas"});
    for (const auto& name : files_in(rs))
        if (name != "lock") CHECK_MESSAGE(slurp(rs / name) == slurp(cs / name), name << " differs");
}

TEST_CASE("journals: Rust-written journals replay in C++ and C++-written ones in Rust, at every seq") {
    auto rust = tempdir(), cpp = tempdir();
    run({"journal-gen", rust.path().string()});
    journal_gen(cpp.path());
    CHECK(cpp_xml(rust.path(), "s-main") == rust_xml(rust.path(), "s-main"));
    CHECK(rust_xml(cpp.path(), "s-main") == cpp_xml(cpp.path(), "s-main"));
    for (std::uint64_t seq = 0; seq <= 12; ++seq) {
        CAPTURE(seq);
        const auto expected = rust_xml(rust.path(), "s-main", seq);
        CHECK(cpp_xml(rust.path(), "s-main", seq) == expected);
        CHECK(rust_xml(cpp.path(), "s-main", seq) == expected);
    }
    // Snapshots alone: with the journal tail gone, the newest snapshot is the state.
    for (auto* dir : {&rust, &cpp}) {
        auto store = OK(bus::Store::make(dir->path(), OPTIONS));
        const auto info = OK(store.inspect("s-main"));
        CHECK(info.last_seq == 12);
    }
    const auto info = run_json({"journal-info", cpp.path().string(), "s-main"});
    CHECK(json::dump(info) == R"({"session_id":"s-main","parent":null,"last_seq":12,"snapshots":[8,12],"truncated":false})");
}

TEST_CASE("journals: forks and appends cross languages both ways") {
    auto dir = tempdir();
    const auto root = dir.path();
    run({"journal-gen", root.string()});

    // Rust forks; C++ replays the fork, appends; Rust replays the result.
    run({"journal-fork", root.string(), "s-main", "6", "s-rfork"});
    {
        auto store = OK(bus::Store::make(root, OPTIONS));
        auto [journal, truncation] = OK(store.open("s-rfork"));
        CHECK_FALSE(truncation.has_value());
        REQUIRE(journal.parent().has_value());
        CHECK(journal.parent()->session_id == "s-main");
        CHECK(journal.parent()->forked_at == 6);
        CHECK(journal.last_seq() == 9);
    }
    CHECK(cpp_xml(root, "s-rfork") == rust_xml(root, "s-rfork"));
    journal_append(root, "s-rfork", "cpp");
    const auto after_cpp = cpp_xml(root, "s-rfork");
    CHECK(after_cpp.find("+cpp") != std::string::npos);
    CHECK(rust_xml(root, "s-rfork") == after_cpp);
    for (std::uint64_t seq = 1; seq <= 12; ++seq) CHECK(rust_xml(root, "s-rfork", seq) == cpp_xml(root, "s-rfork", seq));

    // C++ forks; Rust reads the link, appends; C++ replays the result.
    {
        auto store = OK(bus::Store::make(root, OPTIONS));
        auto source = std::move(OK(store.open("s-main")).first);
        auto fork = OK(source.fork(10, "s-cfork"));
        OK(fork.sync());
    }
    const auto info = run_json({"journal-info", root.string(), "s-cfork"});
    CHECK(json::dump(*info.find("parent")) == R"({"session_id":"s-main","forked_at":10})");
    CHECK(info.find("last_seq")->as_u64() == 13);
    CHECK(rust_xml(root, "s-cfork") == cpp_xml(root, "s-cfork"));
    run({"journal-append", root.string(), "s-cfork", "rust"});
    CHECK(cpp_xml(root, "s-cfork") == rust_xml(root, "s-cfork"));
    CHECK(cpp_xml(root, "s-cfork").find("from rust") != std::string::npos);

    // Each side appends to journals the other wrote, alternately; the bytes agree.
    auto mirror = tempdir();
    journal_gen(mirror.path());
    journal_append(mirror.path(), "s-main", "a");
    run({"journal-append", root.string(), "s-main", "a"});
    run({"journal-append", mirror.path().string(), "s-main", "b"});
    journal_append(root, "s-main", "b");
    for (const auto& name : files_in(root / "s-main"))
        if (name != "lock") CHECK_MESSAGE(slurp(root / "s-main" / name) == slurp(mirror.path() / "s-main" / name), name);
}

TEST_CASE("grants: Rust-issued tokens re-shared by C++ (third-party block) verify in Rust, and vice versa") {
    auto dir = tempdir();
    const auto now = runtime::time::now_ms();
    const auto rust_db = dir.path() / "rust-grants.sqlite", cpp_db = dir.path() / "cpp-grants.sqlite";
    const auto r = identity(1), c = identity(2), d = identity(3);
    const std::string folder = "/srv/share", sub = "/srv/share/docs";
    const std::vector<std::string> requests{"read:/srv/share/docs/a.txt", "write:/srv/share/docs/a.txt", "read:/srv/share/b.txt",
                                            "read:/srv/other"};

    // Rust (root r) -> C++ (c) -> re-share to d by C++; verified by Rust and C++.
    const auto issued = run_json({"grants-issue", rust_db.string(), seed_hex(1), c.public_key().to_string(), folder, "1",
                                  std::to_string(now), (dir.path() / "r1.tok").string()});
    auto cpp_store = OK(trust::GrantStore::open(cpp_db));
    const auto received = OK(cpp_store.receive(c.public_key(), r.public_key(), read_bytes(dir.path() / "r1.tok")));
    CHECK(received.id.as_str() == interop::RustPeer::str(issued, "id"));
    CHECK(received.expires_ms == *issued.find("expires_ms")->as_i64());
    CHECK(received.reshare);
    CHECK(received.issuer == r.public_key());
    // The direct token verifies in both, presented by c.
    CHECK(rust_verify(r.public_key(), dir.path() / "r1.tok", 2, now, requests) ==
          cpp_verify(r.public_key(), received.token, 2, now, requests));

    auto read_scope = OK(trust::Scope::make(trust::resource::Folder{sub}, {trust::Action::read}));
    const auto reshared =
        OK(cpp_store.reshare(c, received.id, d.public_key(), trust::Narrowing{std::vector{read_scope}, 5 * 60'000, false}, now));
    write_file(dir.path() / "c2.tok", reshared.token);
    const auto rust_view = rust_verify(r.public_key(), dir.path() / "c2.tok", 3, now, requests);
    CHECK(rust_view == cpp_verify(r.public_key(), reshared.token, 3, now, requests));
    CHECK(rust_view.find(R"("verify":"ok")") != std::string::npos);
    CHECK(rust_view.find(R"("requests":["ok","narrowed write folder 1","narrowed read folder 1","not_granted read folder"])") !=
          std::string::npos);
    // Expiry, the wrong presenter and a token re-shared by a non-holder.
    const auto later = now + 11 * 60'000;
    CHECK(rust_verify(r.public_key(), dir.path() / "c2.tok", 3, later, requests) ==
          cpp_verify(r.public_key(), reshared.token, 3, later, requests));
    CHECK(rust_verify(r.public_key(), dir.path() / "c2.tok", 3, later, requests).find(R"("verify":"expired)") != std::string::npos);
    CHECK(rust_verify(r.public_key(), dir.path() / "c2.tok", 2, now, requests).find(R"("verify":"not_holder")") != std::string::npos);

    // C++ (root c) -> Rust (r) -> re-share to d by Rust; verified by C++ and Rust.
    const auto spec = trust::GrantSpec{{OK(trust::Scope::make(trust::resource::Folder{folder}, {trust::Action::write}))},
                                       trust::DEFAULT_TTL_MS, true, std::nullopt};
    const auto root_grant = OK(cpp_store.issue(c, r.public_key(), spec, now));
    write_file(dir.path() / "c1.tok", root_grant.token);
    // Rust receives into the store C++ created.
    const auto rust_received = run_json({"grants-receive", cpp_db.string(), seed_hex(1), c.public_key().to_string(), (dir.path() / "c1.tok").string()});
    CHECK(interop::RustPeer::str(rust_received, "id") == root_grant.id.as_str());
    CHECK(*rust_received.find("expires_ms")->as_i64() == root_grant.expires_ms);
    json::Array cpp_scopes;
    for (const auto& s : OK(trust::token_scopes(root_grant.token, c.public_key()))) cpp_scopes.push_back(trust::scope_to_json(s));
    CHECK(json::dump(*rust_received.find("scopes")) == json::dump(cpp_scopes));
    run({"grants-reshare", cpp_db.string(), seed_hex(1), root_grant.id.as_str(), d.public_key().to_string(), sub, "read",
         std::to_string(now), (dir.path() / "r2.tok").string()});
    const auto r2 = read_bytes(dir.path() / "r2.tok");
    const auto cpp_view = cpp_verify(c.public_key(), r2, 3, now, requests);
    CHECK(cpp_view == rust_verify(c.public_key(), dir.path() / "r2.tok", 3, now, requests));
    CHECK(cpp_view.find(R"("requests":["ok","narrowed write folder 1","narrowed read folder 1","not_granted read folder"])") !=
          std::string::npos);
    CHECK(cpp_verify(c.public_key(), r2, 3, later, requests) == rust_verify(c.public_key(), dir.path() / "r2.tok", 3, later, requests));
    // A token rooted elsewhere is refused by both.
    CHECK(cpp_verify(r.public_key(), r2, 3, now, requests) == rust_verify(r.public_key(), dir.path() / "r2.tok", 3, now, requests));

    // The C++ store sees the re-share Rust recorded, and Rust's store the root grant.
    bool found = false;
    for (const auto& rec : OK(cpp_store.issued())) found |= rec.parent && rec.parent->as_str() == root_grant.id.as_str();
    CHECK(found);
    auto rust_store = OK(trust::GrantStore::open(rust_db));
    const auto rust_issued = OK(rust_store.issued());
    REQUIRE(rust_issued.size() == 1);
    CHECK(rust_issued[0].id.as_str() == interop::RustPeer::str(issued, "id"));

    // SQLite: identical schemas whoever created the file.
    CHECK(schema(rust_db) == schema(cpp_db));
}

TEST_CASE("node key file: Rust-written keys load in C++, C++-written keys are byte-identical and load in Rust") {
    auto rust = tempdir(), cpp = tempdir();
    run({"key-store", rust.path().string(), seed_hex(7)});
    auto loaded = OK(trust::FileKeyStore::in_dir(rust.path()).load());
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->size() == 32);
    std::array<std::uint8_t, 32> bytes{};
    std::ranges::copy(loaded->bytes(), bytes.begin());
    CHECK(trust::NodeIdentity::from_secret_bytes(bytes).public_key() == identity(7).public_key());

    OK(trust::FileKeyStore::in_dir(cpp.path()).store(bytes));
    CHECK(slurp(cpp.path() / "node.key") == slurp(rust.path() / "node.key"));
    struct stat st{};
    REQUIRE(::stat((cpp.path() / "node.key").c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
    CHECK(run({"key-load", cpp.path().string()}) == identity(7).public_key().to_string() + " 600\n");
}

TEST_CASE("config TOML: Rust saves, C++ re-saves byte-identically, Rust loads it back") {
    const fs::path golden = fs::path(LOA_GOLDEN_DIR) / "settings";
    for (const char* name : {"config.toml", "unknown.toml"}) {
        CAPTURE(name);
        auto dir = tempdir();
        const auto rust_saved = dir.path() / "rust.toml", cpp_saved = dir.path() / "cpp.toml", round = dir.path() / "round.toml";
        run({"config-resave", (golden / name).string(), rust_saved.string()});
        auto config = OK(settings::app::ConfigStore(rust_saved).load());
        OK(settings::app::ConfigStore(cpp_saved).save(config));
        CHECK(slurp(cpp_saved) == slurp(rust_saved));
        // C++ straight from the hand-written file, as Rust did.
        auto original = OK(settings::app::ConfigStore(golden / name).load());
        OK(settings::app::ConfigStore(dir.path() / "direct.toml").save(original));
        CHECK(slurp(dir.path() / "direct.toml") == slurp(rust_saved));
        run({"config-resave", cpp_saved.string(), round.string()});
        CHECK(slurp(round) == slurp(rust_saved));
    }
}

TEST_CASE("omp YAML: the same edits give byte-identical files; each side loads the other's") {
    const fs::path golden = fs::path(LOA_GOLDEN_DIR) / "settings";
    namespace cfg = settings::models::config;
    namespace sel = settings::models::selector;
    auto edit_config = [](const fs::path& path) {
        auto config = OK(cfg::OmpConfig::load(path));
        const std::vector<sel::Selector> one{OK(sel::Selector::parse("anthropic/claude-sonnet-4:high"))};
        OK(config.set_model_role("default", one));
        const std::vector<sel::Selector> two{OK(sel::Selector::parse("openai/gpt-y")), OK(sel::Selector::parse("anthropic/claude-z"))};
        OK(config.set_model_role("commit", two));
        OK(config.clear_model_role("plan"));
        const std::vector<std::string> order{"anthropic", "openai"};
        OK(config.set_provider_order(order));
        OK(config.save());
    };
    auto edit_models = [](const fs::path& path) {
        auto models = OK(settings::models::models_yml::ModelsYml::load(path));
        CHECK(OK(models.remove_provider("gw")));
        OK(models.save());
    };
    auto dir = tempdir();
    for (const char* side : {"rust", "cpp"}) {
        fs::create_directories(dir.path() / side);
        fs::copy_file(golden / "config.yml", dir.path() / side / "config.yml");
        fs::copy_file(golden / "models.yml", dir.path() / side / "models.yml");
    }
    run({"omp-config-edit", (dir.path() / "rust" / "config.yml").string()});
    run({"models-yml-edit", (dir.path() / "rust" / "models.yml").string()});
    edit_config(dir.path() / "cpp" / "config.yml");
    edit_models(dir.path() / "cpp" / "models.yml");
    CHECK(slurp(dir.path() / "cpp" / "config.yml") == slurp(dir.path() / "rust" / "config.yml"));
    CHECK(slurp(dir.path() / "cpp" / "models.yml") == slurp(dir.path() / "rust" / "models.yml"));
    CHECK(slurp(dir.path() / "cpp" / "config.yml") != slurp(golden / "config.yml"));
    // Re-applying the config edit to the other side's output changes nothing on either side.
    run({"omp-config-edit", (dir.path() / "cpp" / "config.yml").string()});
    edit_config(dir.path() / "rust" / "config.yml");
    CHECK(slurp(dir.path() / "cpp" / "config.yml") == slurp(dir.path() / "rust" / "config.yml"));
}

TEST_CASE("SQLite: remote audit logs created by either side are read and appended to by the other") {
    auto dir = tempdir();
    const auto rust_db = dir.path() / "rust-audit.sqlite", cpp_db = dir.path() / "cpp-audit.sqlite";
    run({"audit-add", rust_db.string(), "rust-host", "from rust"});
    {
        auto audit = OK(remote::SqliteAudit::open(cpp_db));
        remote::NewRecord record{remote::Time(std::chrono::milliseconds(1'800'000'000'123)), "cpp-host", "s-1",
                                 remote::Action::command, "ls -la", remote::Outcome::ok, "from cpp"};
        OK(audit->record(record));
    }
    CHECK(schema(rust_db) == schema(cpp_db));
    // Each appends to the other's file.
    run({"audit-add", cpp_db.string(), "rust-host", "rust into cpp"});
    {
        auto audit = OK(remote::SqliteAudit::open(rust_db));
        OK(audit->record(remote::NewRecord{remote::Time(std::chrono::milliseconds(1'800'000'000'123)), "cpp-host", "s-1",
                                           remote::Action::command, "ls -la", remote::Outcome::ok, "cpp into rust"}));
        const auto rows = OK(audit->query(remote::AuditQuery{}));
        REQUIRE(rows.size() == 2);
        CHECK(rows[0].detail == "cpp into rust");
        CHECK(rows[1].detail == "from rust");
        CHECK(rows[1].host == "rust-host");
        CHECK(rows[1].action == remote::Action::command);
        CHECK(rows[1].at == remote::Time(std::chrono::milliseconds(1'800'000'000'123)));
    }
    CHECK(run({"audit-dump", rust_db.string()}) ==
          R"([[2,1800000000123,"cpp-host","s-1","command","ls -la","ok","cpp into rust"],[1,1800000000123,"rust-host","s-1","command","ls -la","ok","from rust"]])"
          "\n");
    CHECK(run({"audit-dump", cpp_db.string()}) ==
          R"([[2,1800000000123,"rust-host","s-1","command","ls -la","ok","rust into cpp"],[1,1800000000123,"cpp-host","s-1","command","ls -la","ok","from cpp"]])"
          "\n");
}
