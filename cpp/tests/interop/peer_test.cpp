// A C++ `loa::p2p::Node` and Rust `loa_p2p::Node`s (`loa-interop peer`) on
// loopback with the relay off: omp/control/1 hello and grant delivery over QUIC
// and over the TCP+TLS+yamux fallback, omp/session/1 mirroring (DOM XML compared
// across languages), omp/folder/1 both ways, and mDNS discovery.

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

#include "loa/bus/bus.hpp"
#include "loa/bus/store.hpp"
#include "loa/core/schema.hpp"
#include "loa/core/xml.hpp"
#include "loa/p2p/node.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/time.hpp"
#include "rust_process.hpp"

using namespace loa;
using namespace loa::p2p;
using namespace std::chrono_literals;
using core::Draft;
using core::ElementKind;
using core::Value;
using interop::RustPeer;
namespace fs = std::filesystem;
namespace json = loa::runtime::json;
namespace attr = core::attr;

namespace {

struct Discard final : bus::Persist {
    std::expected<void, bus::PersistError> append(const core::Patch&) override { return {}; }
};

runtime::TempDir tempdir() {
    auto dir = runtime::TempDir::create();
    REQUIRE(dir.has_value());
    return std::move(*dir);
}

std::string slurp(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// 1 300 000 bytes `i % 251`: `peer.rs` `big`, more than one 512 KiB frame.
std::string big() {
    std::string out(1'300'000, '\0');
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<char>(i % 251);
    return out;
}

std::string hex(std::string_view bytes) {
    std::string out;
    for (unsigned char b : bytes) out += std::format("{:02x}", b);
    return out;
}

std::string unhex(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) out += static_cast<char>(std::stoi(std::string(text.substr(i, 2)), nullptr, 16));
    return out;
}

template <class F>
bool eventually(F check, std::chrono::milliseconds limit = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (check()) return true;
        std::this_thread::sleep_for(25ms);
    }
    return check();
}

// A C++ node as the app runs it, with a bus, a session store and a shared folder.
struct CppNode {
    runtime::TempDir dir = tempdir();
    std::shared_ptr<bus::Bus> bus = std::make_shared<bus::Bus>();
    std::shared_ptr<Node> node;
    fs::path share;
    std::map<std::string, std::pair<std::shared_ptr<bus::SessionWriter>, core::NodeId>> owned;

    explicit CppNode(std::string name, bool mdns = false) {
        auto store = bus::Store::make(dir.path() / "sessions");
        REQUIRE(store.has_value());
        auto config = NodeConfig::make(dir.path() / "node", std::move(name), "0.4.2");
        config.bind = "127.0.0.1:0";
        config.mdns = mdns;
        config.tailscale = std::nullopt;
        config.presence_interval = 3600s;
        config.sessions = std::make_shared<const bus::Store>(std::move(*store));
        auto identity = trust::NodeIdentity::generate();
        REQUIRE(identity.has_value());
        auto opened = Node::open(std::move(config), *identity, trust::key_source::Keychain{}, std::make_shared<BusSessions>(bus));
        REQUIRE_MESSAGE(opened.has_value(), opened.error().to_string());
        node = *opened;
        auto started = node->start();
        REQUIRE_MESSAGE(started.has_value(), started.error().to_string());
        // Canonical, like peer.rs: grants name the real path.
        auto base = runtime::fs::canonicalize(dir.path());
        REQUIRE(base.has_value());
        share = *base / "share";
        fs::create_directories(share / "docs");
        std::ofstream(share / "notes.txt", std::ios::binary) << "hello from cpp";
        std::ofstream(share / "docs/big.bin", std::ios::binary) << big();
    }
    ~CppNode() {
        owned.clear();
        node->stop();
    }

    [[nodiscard]] std::string key() const { return node->key().to_string(); }
    [[nodiscard]] endpoint::Listening listening() const {
        const auto status = node->status();
        const auto* l = std::get_if<endpoint::Listening>(&status.endpoint);
        REQUIRE(l != nullptr);
        return *l;
    }
    [[nodiscard]] std::string udp() const { return listening().udp.at(0); }
    [[nodiscard]] std::string tcp() const { return listening().tcp; }

    std::optional<PeerInfo> peer(const std::string& key) const {
        for (auto& p : node->peers())
            if (p.key.to_string() == key) return p;
        return std::nullopt;
    }

    trust::GrantId grant(const std::string& holder, trust::Resource resource, trust::Action action) {
        auto scope = trust::Scope::make(std::move(resource), {action});
        REQUIRE(scope.has_value());
        auto id = node->issue_grant(holder, {*scope}, std::nullopt, false);
        REQUIRE_MESSAGE(id.has_value(), id.error().to_string());
        return *id;
    }

    std::vector<GrantInfo> received() const {
        std::vector<GrantInfo> out;
        for (auto& g : node->grant_infos())
            if (g.direction == GrantDirection::received) out.push_back(g);
        return out;
    }

    // The session `peer.rs` `session` writes, patch for patch.
    void session(const std::string& id) {
        const auto me = trust::to_bus(node->key());
        auto writer = bus->open(bus::WriterConfig{bus::SessionId(id), me, me, {}, std::make_unique<Discard>(), node->authorizer()});
        REQUIRE(writer.has_value());
        const auto ts = runtime::time::now_ms();
        auto root = (*writer)->commit_at(Draft::insert(core::NodeId::DOCUMENT, ElementKind::Session,
                                                       {{std::string(attr::ID), Value(id)},
                                                        {std::string(attr::HARNESS), Value("omp")},
                                                        {std::string(attr::NODE), Value(key())},
                                                        {std::string(attr::CREATED), Value(ts)},
                                                        {std::string(attr::SCHEMA), Value(1)},
                                                        {std::string(attr::TITLE), Value("Fix the parser")},
                                                        {std::string(attr::PROJECT), Value("/home/owner/secret-project")}}),
                                         ts);
        REQUIRE(root.has_value());
        auto turn = (*writer)->commit_at(Draft::insert(root->node, ElementKind::Turn), ts);
        REQUIRE(turn.has_value());
        REQUIRE((*writer)->commit_at(
            Draft::insert(turn->node, ElementKind::Message, {{std::string(attr::ROLE), Value("user")}}, "Why does it fail?"), ts));
        auto answer = (*writer)->commit_at(
            Draft::insert(turn->node, ElementKind::Message, {{std::string(attr::ROLE), Value("assistant")}}, "Because"), ts);
        REQUIRE(answer.has_value());
        owned[id] = {*writer, answer->node};
    }
    void append(const std::string& id, const std::string& text) {
        auto& [writer, answer] = owned.at(id);
        REQUIRE(writer->commit_at(Draft::append(answer, text), runtime::time::now_ms()));
    }
    std::string owned_xml(const std::string& id) {
        return owned.at(id).first->with_dom([](const core::Dom& d) { return core::xml::to_string(d); });
    }
};

std::string view_xml(const RemoteView& view) {
    return view.writer()->with_dom([](const core::Dom& d) { return core::xml::to_string(d); });
}

const json::Value* find_by(const json::Value& list, std::string_view field, std::string_view value) {
    for (const auto& item : *list.as_array())
        if (const auto* f = item.find(field); f && f->as_string() && *f->as_string() == value) return &item;
    return nullptr;
}

// Each side adds the other by `address(other)`; both must then see the other online over `kind`.
void meet(CppNode& cpp, RustPeer& rust, bool tcp) {
    const std::string kind = tcp ? "tcp" : "quic";
    // QUIC first: given only a TCP address QUIC gets no answer and the fallback connects.
    auto added = cpp.node->add_peer(rust.key(), tcp ? rust.tcp() : rust.udp());
    REQUIRE_MESSAGE(added.has_value(), added.error().to_string());
    auto seen = cpp.peer(rust.key());
    REQUIRE(seen.has_value());
    CHECK(seen->online);
    CHECK(seen->transport == (tcp ? TransportKind::tcp : TransportKind::quic));
    CHECK(seen->app_version == "0.4.2");
    CHECK(seen->shared_protocol == true);
    CHECK(cpp.node->peer_name(seen->key) == "rust");

    rust.call("add-peer " + cpp.key() + " " + (tcp ? cpp.tcp() : cpp.udp()));
    const auto peers = rust.call("peers");
    const auto* me = find_by(peers, "key", cpp.key());
    REQUIRE(me != nullptr);
    CHECK(*me->find("online")->as_bool());
    CHECK(RustPeer::str(*me, "transport") == kind);
    CHECK(RustPeer::str(*me, "name") == "cpp");
    CHECK(RustPeer::str(*me, "app_version") == "0.4.2");
    // Rust parsed the C++ hello's protocol list as its own.
    json::Array expected;
    for (const auto& label : local_protocols()) expected.push_back(label);
    CHECK(json::dump(*me->find("protocols")) == json::dump(expected));
}

// Grants delivered over omp/control/1 both ways, then revoked both ways.
void exchange_grants(CppNode& cpp, RustPeer& rust) {
    // C++ issues; the token reaches Rust over control.
    const auto given = cpp.grant(rust.key(), trust::resource::Session{"s-any"}, trust::Action::view);
    auto grants = rust.call("grants");
    const auto* held = find_by(grants, "id", given.as_str());
    REQUIRE_MESSAGE(held != nullptr, json::dump(grants));
    CHECK(RustPeer::str(*held, "direction") == "received");
    CHECK(RustPeer::str(*held, "peer") == cpp.key());
    CHECK(*held->find("renews")->as_bool());
    CHECK(json::dump(*held->find("scopes")) == R"([{"resource":{"kind":"session","id":"s-any"},"actions":["view"]}])");

    // Rust issues; the token reaches C++.
    const auto rust_id = *rust.call("grant " + cpp.key() + " session s-other drive").as_string();
    auto received = cpp.received();
    REQUIRE(received.size() == 1);
    CHECK(received[0].id.as_str() == rust_id);
    CHECK(received[0].peer.to_string() == rust.key());
    CHECK(received[0].renews_at_ms.has_value());
    CHECK_FALSE(received[0].ended);

    // Held grants renew over control.
    const auto renewed = rust.call("renew-due");
    CHECK(json::dump(renewed) == "[]");

    // Revocations travel too.
    REQUIRE(cpp.node->revoke_grant(given));
    grants = rust.call("grants");
    CHECK(*find_by(grants, "id", given.as_str())->find("ended")->as_bool());
    rust.call("revoke " + rust_id);
    CHECK(cpp.received().at(0).ended);
}

} // namespace

TEST_CASE("control over QUIC: hello and grant delivery both ways, relay off") {
    RustPeer rust;
    CppNode cpp("cpp");
    meet(cpp, rust, false);
    exchange_grants(cpp, rust);
}

TEST_CASE("control over the TCP+TLS+yamux fallback: hello and grant delivery both ways") {
    RustPeer rust;
    CppNode cpp("cpp");
    meet(cpp, rust, true);
    exchange_grants(cpp, rust);
}

TEST_CASE("session mirroring: a Rust-owned session viewed by C++ and Rust gives the same DOM XML, and back") {
    RustPeer owner;
    RustPeer other({"--name", "rust-viewer"});
    CppNode cpp("cpp");
    meet(cpp, owner, false);
    other.call("add-peer " + owner.key() + " " + owner.udp());
    owner.call("add-peer " + other.key() + " " + other.udp());

    owner.call("session s-rust");
    for (const auto* action : {"drive", "fork"}) {
        owner.call(std::format("grant {} session s-rust {}", cpp.key(), action));
        owner.call(std::format("grant {} session s-rust {}", other.key(), action));
    }
    auto listed = cpp.node->list_remote(owner.key());
    REQUIRE_MESSAGE(listed.has_value(), listed.error().to_string());
    REQUIRE(listed->size() == 1);
    CHECK((*listed)[0].title == "Fix the parser");
    CHECK(json::dump(other.call("list-remote " + owner.key())).find(R"("title":"Fix the parser")") != std::string::npos);

    auto opened = cpp.node->open_remote(owner.key().c_str(), "s-rust");
    REQUIRE_MESSAGE(opened.has_value(), opened.error().to_string());
    auto& view = **opened;
    other.call("open " + owner.key() + " s-rust");
    auto rust_view = [&] { return other.call("view s-rust"); };
    CHECK(view.source_seq() == rust_view().find("source_seq")->as_u64());
    CHECK(view_xml(view) == RustPeer::str(rust_view(), "xml"));
    CHECK(view_xml(view).find("secret-project") == std::string::npos);

    // Owner patches stream to both mirrors.
    owner.call("session-append s-rust  the lexer drops tokens");
    CHECK(eventually([&] { return *rust_view().find("source_seq")->as_u64() == view.source_seq() &&
                                  view_xml(view).find("drops tokens") != std::string::npos; }));
    CHECK(view_xml(view) == RustPeer::str(rust_view(), "xml"));

    // C++ drives through the Rust owner; a stale base conflicts.
    const auto before = view.source_seq();
    auto visible = view.writer()->with_dom([](const core::Dom& d) {
        for (const auto& n : d.iter())
            if (n.str_attr(attr::ROLE) == "assistant") return n.id;
        return core::NodeId{};
    });
    auto driven = view.drive(Draft::append(visible, " (cpp)"));
    REQUIRE_MESSAGE(driven.has_value(), driven.error().to_string());
    CHECK(*driven == DriveOutcome(drive_outcome::Applied{before + 1}));
    CHECK(owner.call("session-xml s-rust").as_string()->find("Because the lexer drops tokens (cpp)") != std::string::npos);
    CHECK(eventually([&] { return view.source_seq() == before + 1 && *rust_view().find("source_seq")->as_u64() == before + 1; }));
    auto stale = view.drive_at(before, Draft::append(visible, "?"));
    REQUIRE(stale.has_value());
    CHECK(*stale == DriveOutcome(drive_outcome::Conflict{before + 1}));
    // Rust drives too; every mirror converges.
    CHECK(json::dump(other.call("drive s-rust -  (rust)")) == std::format(R"({{"applied":{}}})", before + 2));
    CHECK(eventually([&] { return view.source_seq() == before + 2; }));
    const auto final_xml = view_xml(view);
    CHECK(final_xml.find("(cpp) (rust)") != std::string::npos);
    CHECK(final_xml == RustPeer::str(rust_view(), "xml"));

    // Prompts reach the Rust owner from C++.
    REQUIRE(view.prompt("Now write a test"));
    CHECK(eventually([&] { return json::dump(owner.call("prompts")).find("Now write a test") != std::string::npos; }));
    CHECK(json::dump(owner.call("prompts")) == std::format(R"([["{}","s-rust","Now write a test"]])", cpp.key()));

    // Forks of the Rust session made by C++ and by Rust agree but for the forking node.
    auto forked = cpp.node->fork_remote(owner.key(), "s-rust");
    REQUIRE_MESSAGE(forked.has_value(), forked.error().to_string());
    auto cpp_fork = cpp.node->config().sessions->read(*forked);
    REQUIRE(cpp_fork.has_value());
    const auto rust_fork = other.call("fork " + owner.key() + " s-rust");
    auto normalize = [](std::string xml, const std::string& id, const std::string& node) {
        for (auto [from, to] : {std::pair{id, std::string("FORK")}, std::pair{node, std::string("NODE")}})
            for (std::size_t at; (at = xml.find(from)) != std::string::npos;) xml.replace(at, from.size(), to);
        return xml;
    };
    // `created` differs by when each fork ran; drop it.
    auto drop_created = [](std::string xml) {
        const auto at = xml.find("created=\"");
        if (at != std::string::npos) xml.erase(at, xml.find('"', at + 9) - at + 1);
        return xml;
    };
    CHECK(drop_created(normalize(core::xml::to_string(*cpp_fork), *forked, cpp.key())) ==
          drop_created(normalize(RustPeer::str(rust_fork, "xml"), RustPeer::str(rust_fork, "id"), other.key())));

    // C++ owns, Rust and a second C++ node mirror it.
    CppNode cpp2("cpp-viewer");
    cpp2.node->add_peer(cpp.key(), cpp.udp());
    cpp.node->add_peer(cpp2.key(), cpp2.udp());
    auto events = cpp.node->events();
    cpp.session("s-cpp");
    for (auto action : {trust::Action::drive, trust::Action::fork}) {
        cpp.grant(owner.key(), trust::resource::Session{"s-cpp"}, action);
        cpp.grant(cpp2.key(), trust::resource::Session{"s-cpp"}, action);
    }
    const auto rust_listed = owner.call("list-remote " + cpp.key());
    REQUIRE(rust_listed.as_array()->size() == 1);
    CHECK(RustPeer::str(rust_listed.as_array()->at(0), "title") == "Fix the parser");
    owner.call("open " + cpp.key() + " s-cpp");
    auto cpp_view = cpp2.node->open_remote(cpp.key(), "s-cpp");
    REQUIRE_MESSAGE(cpp_view.has_value(), cpp_view.error().to_string());
    auto mirror = [&] { return owner.call("view s-cpp"); };
    CHECK(RustPeer::str(mirror(), "xml") == view_xml(**cpp_view));
    cpp.append("s-cpp", " the lexer");
    CHECK(eventually([&] { return RustPeer::str(mirror(), "assistant") == "Because the lexer"; }));
    CHECK(json::dump(owner.call("drive s-cpp -  (rust)")).find("applied") != std::string::npos);
    CHECK(cpp.owned_xml("s-cpp").find("Because the lexer (rust)") != std::string::npos);
    CHECK(eventually([&] { return (*cpp_view)->source_seq() == *mirror().find("source_seq")->as_u64() &&
                                  view_xml(**cpp_view).find("(rust)") != std::string::npos; }));
    CHECK(RustPeer::str(mirror(), "xml") == view_xml(**cpp_view));
    owner.call("prompt s-cpp from rust");
    std::optional<PromptRequested> prompt;
    CHECK(eventually([&] {
        while (auto event = events.try_recv())
            if (event->has_value())
                if (auto* p = std::get_if<PromptRequested>(&**event)) prompt = *p;
        return prompt.has_value();
    }));
    REQUIRE(prompt.has_value());
    CHECK(prompt->peer.to_string() == owner.key());
    CHECK(prompt->session == "s-cpp");
    CHECK(prompt->text == "from rust");
    const auto rust_fork2 = owner.call("fork " + cpp.key() + " s-cpp");
    auto cpp_fork2 = cpp2.node->fork_remote(cpp.key(), "s-cpp");
    REQUIRE(cpp_fork2.has_value());
    auto cpp_fork2_dom = cpp2.node->config().sessions->read(*cpp_fork2);
    REQUIRE(cpp_fork2_dom.has_value());
    CHECK(drop_created(normalize(core::xml::to_string(*cpp_fork2_dom), *cpp_fork2, cpp2.key())) ==
          drop_created(normalize(RustPeer::str(rust_fork2, "xml"), RustPeer::str(rust_fork2, "id"), owner.key())));

    // Revoking ends the Rust mirror at the owner's next patch.
    for (auto& g : cpp.node->grant_infos())
        if (g.direction == GrantDirection::given && g.peer.to_string() == owner.key()) REQUIRE(cpp.node->revoke_grant(g.id));
    cpp.append("s-cpp", " after revoke");
    CHECK(eventually([&] { return !mirror().find("ended")->is_null(); }));
    CHECK(RustPeer::str(mirror(), "xml").find("after revoke") == std::string::npos);
}

TEST_CASE("folders: C++ lists, reads and writes a Rust share, and Rust a C++ share") {
    RustPeer rust;
    CppNode cpp("cpp");
    meet(cpp, rust, false);
    const auto content = big();

    // Rust shares; C++ uses it.
    const auto rust_share = rust.share();
    CHECK_FALSE(cpp.node->list_folder(rust.key(), rust_share, "").has_value());
    rust.call("grant " + cpp.key() + " folder " + rust_share + " write");
    rust.call("grant " + cpp.key() + " folder " + rust_share + " read");
    const auto shared = cpp.node->shared_folders();
    REQUIRE(shared.size() == 1);
    CHECK(shared[0].path == rust_share);
    CHECK(shared[0].can_write);
    auto entries = cpp.node->list_folder(rust.key(), rust_share, "");
    REQUIRE_MESSAGE(entries.has_value(), entries.error().to_string());
    CHECK(*entries == std::vector<FolderEntry>{{"docs", true, 0}, {"notes.txt", false, 15}});
    auto docs = cpp.node->list_folder(rust.key(), rust_share, "docs");
    REQUIRE(docs.has_value());
    CHECK(*docs == std::vector<FolderEntry>{{"big.bin", false, content.size()}});
    auto got = cpp.node->read_folder_file(rust.key(), rust_share, "docs/big.bin");
    REQUIRE(got.has_value());
    CHECK(std::string(got->begin(), got->end()) == content);
    CHECK_FALSE(cpp.node->read_folder_file(rust.key(), rust_share, "../secret.txt").has_value());
    const std::span bytes(reinterpret_cast<const std::uint8_t*>(content.data()), content.size());
    REQUIRE(cpp.node->write_folder_file(rust.key(), rust_share, "docs/copy.bin", bytes));
    CHECK(slurp(fs::path(rust_share) / "docs/copy.bin") == content);
    REQUIRE(cpp.node->write_folder_file(rust.key(), rust_share, "empty.txt", {}));
    CHECK(fs::file_size(fs::path(rust_share) / "empty.txt") == 0);

    // C++ shares; Rust uses it.
    const auto mine = cpp.share.string();
    CHECK_FALSE(rust.try_call("list-folder " + cpp.key() + " " + mine).has_value());
    cpp.grant(rust.key(), trust::resource::Folder{mine}, trust::Action::read);
    CHECK(json::dump(rust.call("shared-folders")) == std::format(R"([["{}","{}",false]])", cpp.key(), mine));
    CHECK(json::dump(rust.call("list-folder " + cpp.key() + " " + mine)) == R"([["docs",true,0],["notes.txt",false,14]])");
    CHECK(json::dump(rust.call("list-folder " + cpp.key() + " " + mine + " docs")) ==
          std::format(R"([["big.bin",false,{}]])", content.size()));
    CHECK(unhex(*rust.call("read-folder " + cpp.key() + " " + mine + " docs/big.bin").as_string()) == content);
    CHECK(unhex(*rust.call("read-folder " + cpp.key() + " " + mine + " notes.txt").as_string()) == "hello from cpp");
    CHECK_FALSE(rust.try_call("write-folder " + cpp.key() + " " + mine + " notes.txt " + hex("changed")).has_value());
    cpp.grant(rust.key(), trust::resource::Folder{mine}, trust::Action::write);
    rust.call("write-folder " + cpp.key() + " " + mine + " docs/from-rust.bin " + hex(content.substr(0, 700'000)));
    CHECK(slurp(cpp.share / "docs/from-rust.bin") == content.substr(0, 700'000));
    rust.call("write-folder " + cpp.key() + " " + mine + " notes.txt " + hex("updated"));
    CHECK(slurp(cpp.share / "notes.txt") == "updated");
    CHECK_FALSE(rust.try_call("write-folder " + cpp.key() + " " + mine + " ../escaped.txt " + hex("x")).has_value());
    CHECK_FALSE(fs::exists(cpp.share.parent_path() / "escaped.txt"));
}

TEST_CASE("mDNS: a C++ node and a Rust node find each other on the LAN") {
    RustPeer rust({"--mdns", "--bind", "0.0.0.0:0"});
    CppNode cpp("cpp", true);
    auto rust_sees = [&] { return find_by(rust.call("nearby"), "key", cpp.key()) != nullptr; };
    auto cpp_sees = [&] {
        for (const auto& n : cpp.node->nearby())
            if (n.key.to_string() == rust.key()) return true;
        return false;
    };
    const bool both = eventually([&] { return rust_sees() && cpp_sees(); }, 20s);
    const auto rust_mdns = RustPeer::str(rust.call("info"), "mdns");
    const auto cpp_mdns = cpp.node->status().mdns;
    INFO("Rust mDNS: " << rust_mdns << "; C++ mDNS: " << static_cast<int>(cpp_mdns.state) << " " << cpp_mdns.detail);
    CHECK(rust_sees());
    CHECK(cpp_sees());
    if (both) {
        const auto nearby = rust.call("nearby");
        const auto* seen = find_by(nearby, "key", cpp.key());
        REQUIRE(seen != nullptr);
        CHECK_MESSAGE(json::dump(*seen->find("name")) == R"("cpp")", json::dump(*seen));
        CHECK(RustPeer::str(*seen, "source") == "Mdns");
        CHECK_FALSE(seen->find("addresses")->as_array()->empty());
        for (const auto& n : cpp.node->nearby())
            if (n.key.to_string() == rust.key()) {
                CHECK(n.name == "rust");
                CHECK(n.source == NearbySource::mdns);
                CHECK_FALSE(n.addresses.empty());
            }
    }
}
