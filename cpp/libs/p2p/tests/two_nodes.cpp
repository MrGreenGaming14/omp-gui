// Two real `Node`s in one process over loopback (iroh QUIC and the TCP
// fallback): peers, presence, grants, shared sessions, journaled library
// sessions, added protocols and folders. Port of
// `crates/loa-p2p/tests/two_nodes.rs` (`stopping_clears_peer_transports` is in
// node.cpp).

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include "loa/bus/bus.hpp"
#include "loa/bus/store.hpp"
#include "loa/p2p/node.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/time.hpp"
#include "loa/session/library.hpp"
#include "loa/trust/store.hpp"

using namespace loa;
using namespace loa::p2p;
using namespace std::chrono_literals;
using core::Draft;
using core::ElementKind;
using core::Value;
using trust::Action;
namespace attr = core::attr;
namespace stdfs = std::filesystem;

namespace {

struct Discard final : bus::Persist {
    std::expected<void, bus::PersistError> append(const core::Patch&) override { return {}; }
};

runtime::TempDir tempdir() {
    auto dir = runtime::TempDir::create();
    REQUIRE(dir);
    return std::move(*dir);
}

std::shared_ptr<bus::Store> store_in(const stdfs::path& dir) {
    auto store = bus::Store::make(dir / "sessions");
    REQUIRE(store);
    return std::make_shared<bus::Store>(std::move(*store));
}

NodeConfig config(const stdfs::path& dir, std::string name, std::shared_ptr<const bus::Store> store) {
    auto config = NodeConfig::make(dir / "node", std::move(name), "0.4.2");
    config.bind = "127.0.0.1:0";
    config.mdns = false;
    config.tailscale = std::nullopt;
    config.presence_interval = 3600s;
    config.sessions = std::move(store);
    return config;
}

struct Peer {
    runtime::TempDir dir;
    std::shared_ptr<bus::Bus> bus;
    std::shared_ptr<bus::Store> store;
    std::shared_ptr<Node> node;
};

Peer peer(std::string name, const std::function<void(NodeConfig&)>& configure = {}) {
    Peer p{tempdir(), std::make_shared<bus::Bus>(), nullptr, nullptr};
    p.store = store_in(p.dir.path());
    auto c = config(p.dir.path(), std::move(name), p.store);
    if (configure) configure(c);
    auto identity = trust::NodeIdentity::generate();
    REQUIRE(identity);
    auto node = Node::open(std::move(c), *identity, trust::key_source::Keychain{}, std::make_shared<BusSessions>(p.bus));
    REQUIRE_MESSAGE(node, node.error().to_string());
    p.node = *node;
    REQUIRE(p.node->start());
    return p;
}

std::pair<SocketAddr, SocketAddr> addresses(const Node& node) {
    const auto status = node.status();
    const auto* l = std::get_if<endpoint::Listening>(&status.endpoint);
    REQUIRE(l != nullptr);
    return {l->udp.at(0), l->tcp};
}

void meet(Node& owner, Node& guest) {
    auto a = guest.add_peer(owner.key().to_string(), addresses(owner).first);
    REQUIRE_MESSAGE(a, a.error().to_string());
    auto b = owner.add_peer(guest.key().to_string(), addresses(guest).first);
    REQUIRE_MESSAGE(b, b.error().to_string());
}

std::pair<Peer, Peer> pair(std::string owner, std::string guest) {
    auto o = peer(std::move(owner));
    auto g = peer(std::move(guest));
    meet(*o.node, *g.node);
    return {std::move(o), std::move(g)};
}

trust::GrantId grant(Node& owner, const Node& guest, trust::Resource resource, Action action) {
    auto scope = trust::Scope::make(std::move(resource), {action});
    REQUIRE(scope);
    auto id = owner.issue_grant(guest.key().to_string(), {*scope}, std::nullopt, false);
    REQUIRE_MESSAGE(id, id.error().to_string());
    return *id;
}

// Writes a session root, a turn and a user prompt; returns the turn.
core::NodeId seed(bus::SessionWriter& writer, const std::string& id, const Node& node, const std::string& title,
                  const std::string& prompt) {
    const auto ts = runtime::time::now_ms();
    auto root = writer.commit_at(Draft::insert(core::NodeId::DOCUMENT, ElementKind::Session,
                                               {{std::string(attr::ID), Value(id)},
                                                {std::string(attr::HARNESS), Value("omp")},
                                                {std::string(attr::NODE), Value(node.key().to_string())},
                                                {std::string(attr::CREATED), Value(ts)},
                                                {std::string(attr::SCHEMA), Value(1)},
                                                {std::string(attr::TITLE), Value(title)},
                                                {std::string(attr::PROJECT), Value("/home/owner/secret-project")}}),
                                 ts);
    REQUIRE(root);
    auto turn = writer.commit_at(Draft::insert(root->node, ElementKind::Turn), ts);
    REQUIRE(turn);
    REQUIRE(writer.commit_at(
        Draft::insert(turn->node, ElementKind::Message, {{std::string(attr::ROLE), Value("user")}}, prompt), ts));
    return turn->node;
}

// A live session on the owner's bus, with one prompt and an answer.
std::pair<std::shared_ptr<bus::SessionWriter>, core::NodeId> live_session(Peer& owner, const std::string& id) {
    const auto key = trust::to_bus(owner.node->key());
    auto writer = owner.bus->open(
        bus::WriterConfig{bus::SessionId(id), key, key, {}, std::make_unique<Discard>(), owner.node->authorizer()});
    REQUIRE(writer);
    const auto turn = seed(**writer, id, *owner.node, "Fix the parser", "Why does it fail?");
    auto answer = (*writer)->commit_at(
        Draft::insert(turn, ElementKind::Message, {{std::string(attr::ROLE), Value("assistant")}}, "Because"),
        runtime::time::now_ms());
    REQUIRE(answer);
    return {*writer, answer->node};
}

template <class F>
void eventually(const char* what, F check) {
    for (int i = 0; i < 200; ++i) {
        if (check()) return;
        std::this_thread::sleep_for(25ms);
    }
    FAIL("timed out waiting for " << what);
}

std::optional<std::string> text_of(const core::Dom& dom, std::string_view role) {
    for (const auto& n : dom.iter())
        if (n.kind == ElementKind::Message && n.str_attr(attr::ROLE) == role) return n.text;
    return std::nullopt;
}

core::NodeId first_message(const core::Dom& dom) {
    for (const auto& n : dom.iter())
        if (n.kind == ElementKind::Message) return n.id;
    FAIL("no message");
    return {};
}

std::optional<std::string> view_text(const RemoteView& view, std::string_view role) {
    return view.writer()->with_dom([&](const core::Dom& dom) { return text_of(dom, role); });
}

std::vector<trust::GrantId> given(const Node& node) {
    std::vector<trust::GrantId> out;
    for (auto& g : node.grant_infos())
        if (g.direction == GrantDirection::given && !g.ended) out.push_back(g.id);
    return out;
}

std::vector<GrantInfo> received(const Node& node) {
    std::vector<GrantInfo> out;
    for (auto& g : node.grant_infos())
        if (g.direction == GrantDirection::received) out.push_back(g);
    return out;
}

bool has_action(const std::vector<Action>& actions, Action a) { return std::ranges::find(actions, a) != actions.end(); }

} // namespace

TEST_CASE("a shared session is viewed, driven, prompted, forked and revoked") {
    auto [owner, guest] = pair("owner-box", "guest-box");
    const auto seen = guest.node->peers();
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].online);
    CHECK(seen[0].transport == TransportKind::quic);
    CHECK(seen[0].app_version == "0.4.2");
    CHECK(seen[0].name == "owner-box");
    CHECK(seen[0].shared_protocol == true);
    CHECK(seen[0].protocols == std::vector<std::string>{"omp/control/1", "omp/session/1", "omp/folder/1"});

    auto [writer, answer] = live_session(owner, "s-shared");
    auto owner_events = owner.node->events();
    for (auto action : {Action::drive, Action::fork})
        grant(*owner.node, *guest.node, trust::resource::Session{"s-shared"}, action);
    const auto got = received(*guest.node);
    REQUIRE_MESSAGE(got.size() == 2, "both grants were delivered over omp/control/1");
    for (auto& g : got) CHECK((g.peer == owner.node->key() && g.renews_at_ms.has_value()));

    const auto owner_key = owner.node->key().to_string();
    auto listed = guest.node->list_remote(owner_key);
    REQUIRE_MESSAGE(listed, listed.error().to_string());
    REQUIRE(listed->size() == 1);
    CHECK((*listed)[0].title == "Fix the parser");
    CHECK((has_action((*listed)[0].actions, Action::drive) && has_action((*listed)[0].actions, Action::fork)));
    CHECK_MESSAGE(guest.node->remote_sessions().size() == 1, "peer sessions are kept for Recents");

    auto opened = guest.node->open_remote(owner_key, "s-shared");
    REQUIRE_MESSAGE(opened, opened.error().to_string());
    auto& view = **opened;
    CHECK((view.can(Action::drive) && view.can(Action::fork)));
    CHECK(view.source_seq() == writer->seq());
    view.writer()->with_dom([](const core::Dom& dom) {
        CHECK_MESSAGE(!dom.root()->attrs.contains(attr::PROJECT), "project paths stay with the owner");
        CHECK(text_of(dom, "assistant") == "Because");
    });

    REQUIRE(writer->commit_at(Draft::append(answer, " the lexer drops tokens"), runtime::time::now_ms()));
    eventually("the owner's patch on the view",
               [&] { return view_text(view, "assistant") == "Because the lexer drops tokens"; });

    // Drive goes through the owner, the single writer; a stale base is refused.
    const auto visible = view.writer()->with_dom([](const core::Dom& dom) {
        for (const auto& n : dom.iter())
            if (n.str_attr(attr::ROLE) == "assistant") return n.id;
        return core::NodeId{};
    });
    const auto before = view.source_seq();
    auto driven = view.drive(Draft::append(visible, "."));
    REQUIRE_MESSAGE(driven, driven.error().to_string());
    CHECK(*driven == DriveOutcome(drive_outcome::Applied{before + 1}));
    CHECK(writer->with_dom([](const core::Dom& dom) { return text_of(dom, "assistant"); }) ==
          "Because the lexer drops tokens.");
    eventually("the driven patch back on the view", [&] { return view.source_seq() == before + 1; });
    REQUIRE(writer->commit_at(Draft::append(answer, "!"), runtime::time::now_ms()));
    auto stale = view.drive_at(before, Draft::append(visible, "?"));
    REQUIRE(stale);
    CHECK(*stale == DriveOutcome(drive_outcome::Conflict{before + 2}));

    REQUIRE(view.prompt("Now write a test"));
    std::optional<PromptRequested> requested;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!requested && std::chrono::steady_clock::now() < deadline) {
        auto event = owner_events.recv(100ms);
        if (event && *event)
            if (auto* p = std::get_if<PromptRequested>(&**event)) requested = *p;
    }
    REQUIRE(requested);
    CHECK(*requested == PromptRequested{guest.node->key(), "s-shared", "Now write a test"});
    CHECK_FALSE(view.prompt("   "));

    auto forked = guest.node->fork_remote(owner_key, "s-shared");
    REQUIRE_MESSAGE(forked, forked.error().to_string());
    auto journal = guest.store->open(*forked);
    REQUIRE(journal);
    auto dom = journal->first.load();
    REQUIRE(dom);
    CHECK(dom->root()->str_attr(attr::NODE) == guest.node->key().to_string());
    CHECK(dom->root()->str_attr(attr::PARENT_SESSION) == "s-shared");
    CHECK(text_of(*dom, "user") == "Why does it fail?");

    // Revoking stops the view at the owner's next patch and tells the guest.
    for (const auto& id : given(*owner.node)) REQUIRE(owner.node->revoke_grant(id));
    REQUIRE(writer->commit_at(Draft::append(answer, " after revoke"), runtime::time::now_ms()));
    eventually("the view to end", [&] { return view.ended().has_value(); });
    CHECK(view_text(view, "assistant")->find("after revoke") == std::string::npos);
    for (auto& g : received(*guest.node)) CHECK(g.ended);
    CHECK_FALSE(guest.node->open_remote(owner_key, "s-shared"));
}

TEST_CASE("view-only grants refuse drive and hide other prompts") {
    auto [owner, guest] = pair("owner", "guest");
    auto [writer, unused] = live_session(owner, "s-view");
    const auto root = writer->with_dom([](const core::Dom& dom) { return dom.root()->id; });
    auto second = writer->commit_at(Draft::insert(root, ElementKind::Turn), runtime::time::now_ms());
    REQUIRE(second);
    REQUIRE(writer->commit_at(
        Draft::insert(second->node, ElementKind::Message, {{std::string(attr::ROLE), Value("user")}}, "only this one"),
        runtime::time::now_ms()));

    grant(*owner.node, *guest.node, trust::resource::Prompt{"s-view", second->node}, Action::view);
    const auto owner_key = owner.node->key().to_string();
    auto listed = guest.node->list_remote(owner_key);
    REQUIRE(listed);
    REQUIRE(listed->size() == 1);
    CHECK((*listed)[0].partial);
    CHECK((*listed)[0].actions.empty());
    CHECK((*listed)[0].title.empty());

    auto opened = guest.node->open_remote(owner_key, "s-view");
    REQUIRE_MESSAGE(opened, opened.error().to_string());
    auto& view = **opened;
    const auto messages = view.writer()->with_dom([](const core::Dom& dom) {
        std::vector<std::string> out;
        for (const auto& n : dom.iter())
            if (n.kind == ElementKind::Message) out.push_back(n.text);
        return out;
    });
    CHECK(messages == std::vector<std::string>{"only this one"});
    const auto message = view.writer()->with_dom(first_message);
    auto drive = view.drive(Draft::append(message, "!"));
    REQUIRE_MESSAGE(!drive, "view-only grants can't drive");
    CHECK(drive.error().to_string() == "the peer refused: no drive grant on s-view");
    auto prompt = view.prompt("hi");
    REQUIRE_FALSE(prompt);
    CHECK(prompt.error().to_string() == "the peer refused: the peer refused: the grant does not allow driving this session");
    CHECK_FALSE(guest.node->prompt_remote(owner_key, "s-view", "hi"));
    CHECK_FALSE(guest.node->fork_remote(owner_key, "s-view"));

    // The owner's own drive authorizer refuses the peer the same way.
    auto request = writer->request(trust::to_bus(guest.node->key()), std::nullopt, Draft::append(core::NodeId{5}, "!"), 1);
    REQUIRE_FALSE(request);
    CHECK(bus::to_string(request.error()).find("no drive grant on s-view for this peer") != std::string::npos);
}

TEST_CASE("grants wait for offline holders, renew over tcp and stop after revocation") {
    auto owner = peer("owner");
    // A margin wider than the 10 min token life: every held token is due at once.
    auto guest = peer("guest", [](NodeConfig& c) { c.renew_margin_ms = 20 * 60'000; });
    const auto guest_key = guest.node->key().to_string();
    REQUIRE(owner.node->add_peer(guest_key, addresses(*guest.node).first));
    CHECK(owner.node->peers()[0].online);
    guest.node->stop();
    owner.node->refresh_presence();
    CHECK_MESSAGE(!owner.node->peers()[0].online, "a peer that stops answering is offline");

    const auto id = grant(*owner.node, *guest.node, trust::resource::Session{"s"}, Action::view);
    CHECK(guest.node->grant_infos().empty());
    REQUIRE(guest.node->start());
    // Only the owner's TCP address, before any QUIC contact: QUIC gets no answer, the fallback connects.
    REQUIRE(guest.node->add_peer(owner.node->key().to_string(), addresses(*owner.node).second));
    CHECK(guest.node->peers()[0].transport == TransportKind::tcp);
    // The guest restarted on new ports; the owner learns them like a user would.
    REQUIRE(owner.node->remove_peer(guest_key));
    REQUIRE(owner.node->add_peer(guest_key, addresses(*guest.node).first));
    auto held = guest.node->grant_infos();
    REQUIRE_MESSAGE(held.size() == 1, "the waiting grant was delivered once the holder answered");
    CHECK(held[0].id == id);
    const auto first = held[0].expires_ms.value();
    std::this_thread::sleep_for(5ms);
    const auto outcomes = guest.node->renew_due();
    REQUIRE(outcomes.size() == 1);
    CHECK(std::holds_alternative<trust::renew_outcome::Renewed>(outcomes[0]));
    CHECK(guest.node->grant_infos()[0].expires_ms.value() > first);

    REQUIRE(owner.node->revoke_grant(id));
    CHECK(guest.node->grant_infos()[0].ended);
    CHECK_MESSAGE(guest.node->renew_due().empty(), "a refused grant stops renewing");
}

namespace {

// Every session in a `Library`, live or only journaled, as the app's peer
// adapter lists them: live writers' DOMs, else the journal read back.
struct LibrarySessions final : LocalSessions {
    explicit LibrarySessions(std::shared_ptr<loa::session::Library> library) : library(std::move(library)) {}

    std::vector<LocalSession> sessions() const override {
        auto listings = library->store().list();
        if (!listings) return {};
        std::vector<LocalSession> out;
        for (const auto& listing : *listings) {
            const auto* info = std::get_if<bus::SessionInfo>(&listing);
            if (!info) continue;
            std::optional<LocalSession> s;
            if (auto live = library->live(info->id)) {
                if (live->writer->is_writer())
                    s = live->writer->with_dom([](const core::Dom& dom) { return LocalSession::from_dom(dom); });
            } else if (auto dom = library->load(info->id)) {
                s = LocalSession::from_dom(*dom);
            }
            if (s) out.push_back(std::move(*s));
        }
        std::ranges::sort(out, [](const LocalSession& a, const LocalSession& b) {
            if (a.facts.created_ms != b.facts.created_ms) return a.facts.created_ms > b.facts.created_ms;
            return a.facts.id < b.facts.id;
        });
        return out;
    }

    std::shared_ptr<bus::SessionWriter> writer(std::string_view id) const override {
        auto live = library->open(id);
        if (!live || !live->writer->is_writer()) return nullptr;
        return live->writer;
    }

    std::shared_ptr<loa::session::Library> library;
};

// The app's indirection: the library's writers ask the node, which exists only after the library.
struct Late final : bus::Authorize {
    std::expected<void, bus::Denied> authorize(const bus::SessionId& session, const bus::NodeKey& requester,
                                               const core::Draft& draft, const core::Dom& dom) const override {
        std::shared_ptr<bus::Authorize> inner;
        {
            std::scoped_lock lock(mutex);
            inner = node;
        }
        if (!inner) return std::unexpected(bus::Denied{"no node yet"});
        return inner->authorize(session, requester, draft, dom);
    }
    mutable std::mutex mutex;
    std::shared_ptr<bus::Authorize> node;
};

} // namespace

TEST_CASE("journaled library sessions are listed, viewed and driven by peers") {
    auto dir = tempdir();
    auto store = store_in(dir.path());
    auto identity = trust::NodeIdentity::generate();
    REQUIRE(identity);
    auto late = std::make_shared<Late>();
    auto library = std::make_shared<loa::session::Library>(*store, std::make_shared<bus::Bus>(),
                                                      trust::to_bus(identity->public_key()), late);
    // The app's one grant store, outside the node's directory.
    auto grants = trust::GrantStore::open(dir.path() / "grants.db");
    REQUIRE(grants);
    auto shared = std::make_shared<trust::GrantStore>(std::move(*grants));
    auto opened = Node::open_with_grants(config(dir.path(), "owner", store), *identity, trust::key_source::Keychain{},
                                         std::make_shared<LibrarySessions>(library), shared);
    REQUIRE_MESSAGE(opened, opened.error().to_string());
    auto owner = *opened;
    {
        std::scoped_lock lock(late->mutex);
        late->node = owner->authorizer();
    }
    REQUIRE(owner->start());

    // A session written, then closed: it lives only in its journal.
    auto created = library->create("s-journaled");
    REQUIRE(created);
    seed(*created->writer, "s-journaled", *owner, "Journaled", "hello");
    auto closed = library->close("s-journaled");
    REQUIRE(closed);
    CHECK(*closed);
    const auto resources = owner->resources();
    CHECK_MESSAGE(std::ranges::any_of(resources, [](const auto& r) { return r.second == "Journaled"; }),
                  "closed sessions are grant resources");

    auto guest = peer("guest");
    meet(*owner, *guest.node);
    grant(*owner, *guest.node, trust::resource::Session{"s-journaled"}, Action::drive);
    auto issued = shared->issued();
    REQUIRE(issued);
    CHECK_MESSAGE(issued->size() == 1, "the node writes into the shared store");
    auto listed = guest.node->list_remote(owner->key().to_string());
    REQUIRE_MESSAGE(listed, listed.error().to_string());
    REQUIRE(listed->size() == 1);
    CHECK((*listed)[0].title == "Journaled");

    auto view = guest.node->open_remote(owner->key().to_string(), "s-journaled");
    REQUIRE_MESSAGE(view, view.error().to_string());
    const auto message = (*view)->writer()->with_dom(first_message);
    auto driven = (*view)->drive(Draft::append(message, " there"));
    REQUIRE_MESSAGE(driven, driven.error().to_string());
    CHECK(std::holds_alternative<drive_outcome::Applied>(*driven));
    // The owner journals the peer's change like its own.
    REQUIRE(library->close("s-journaled"));
    auto journal = store->open("s-journaled");
    REQUIRE(journal);
    auto dom = journal->first.load();
    REQUIRE(dom);
    CHECK(text_of(*dom, "user") == "hello there");
    view->reset();
    guest.node->stop();
    owner->stop();
}

namespace {

// Echoes every byte back on the stream.
struct Echo final : PeerProtocol {
    void serve(const NodeId&, Stream stream) override {
        std::uint8_t buf[256];
        while (true) {
            auto n = stream.recv->read(buf);
            if (!n || *n == 0) break;
            if (!stream.send->write_all(std::span(buf, *n))) break;
        }
        (void)stream.send->shutdown();
    }
};

} // namespace

TEST_CASE("added protocols serve only peers with a covering grant") {
    auto owner = peer("owner-box");
    auto guest = peer("guest-box");
    const std::pair<trust::Resource, Action> required{trust::resource::Sandbox{}, Action::exec};
    owner.node->add_protocol("loa-echo", 1, required, std::make_shared<Echo>());
    owner.node->stop();
    REQUIRE(owner.node->start());
    const auto resources = owner.node->resources();
    CHECK(std::ranges::any_of(resources, [](const auto& r) {
        return std::holds_alternative<trust::resource::Sandbox>(r.first) && r.second == SANDBOX_LABEL;
    }));
    meet(*owner.node, *guest.node);

    auto refused = guest.node->open_stream(owner.node->key(), "loa-echo", 1);
    REQUIRE_FALSE(refused);
    CHECK(refused.error().kind() == NodeError::Kind::refused);
    grant(*owner.node, *guest.node, trust::resource::Ssh{"box"}, Action::exec);
    CHECK_MESSAGE(!guest.node->open_stream(owner.node->key(), "loa-echo", 1), "another resource doesn't cover it");

    const auto id = grant(*owner.node, *guest.node, trust::resource::Sandbox{}, Action::exec);
    eventually("the sandbox grant at the guest",
               [&] { return guest.node->granting_peers(required) == std::vector<NodeId>{owner.node->key()}; });
    auto stream = guest.node->open_stream(owner.node->key(), "loa-echo", 1);
    REQUIRE_MESSAGE(stream, stream.error().to_string());
    const std::string ping = "ping";
    REQUIRE(stream->send->write_all(std::span(reinterpret_cast<const std::uint8_t*>(ping.data()), ping.size())));
    REQUIRE(stream->send->shutdown());
    std::string echoed;
    std::uint8_t buf[64];
    while (true) {
        auto n = stream->recv->read(buf);
        REQUIRE(n);
        if (*n == 0) break;
        echoed.append(reinterpret_cast<const char*>(buf), *n);
    }
    CHECK(echoed == "ping");

    REQUIRE(owner.node->revoke_grant(id));
    CHECK_FALSE(guest.node->open_stream(owner.node->key(), "loa-echo", 1));
}

TEST_CASE("folder grants list, read and write only inside the folder") {
    auto [owner, guest] = pair("owner-box", "guest-box");
    auto files = tempdir();
    auto base = runtime::fs::canonicalize(files.path());
    REQUIRE(base);
    const auto share = *base / "share";
    stdfs::create_directories(share / "docs");
    auto write = [](const stdfs::path& p, std::string_view bytes) { std::ofstream(p, std::ios::binary) << bytes; };
    auto read = [](const stdfs::path& p) {
        std::ifstream in(p, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    auto as_bytes = [](std::string_view s) {
        return std::span(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    };
    write(*base / "secret.txt", "outside");
    // More than one 512 KiB frame.
    std::string big(1'300'000, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>(i % 251);
    write(share / "docs/big.bin", big);
    write(share / "notes.txt", "hello");
    const auto folder = share.string();
    const auto owner_key = owner.node->key().to_string();
    auto& g = *guest.node;
    auto refused = g.list_folder(owner_key, folder, "");
    REQUIRE_FALSE(refused);
    CHECK(refused.error().kind() == NodeError::Kind::refused);

    // A read grant: list, read (several frames), no writes, nothing outside.
    const auto id = grant(*owner.node, g, trust::resource::Folder{folder}, Action::read);
    eventually("the folder grant at the guest", [&] { return !g.shared_folders().empty(); });
    CHECK(g.shared_folders() == std::vector<SharedFolder>{{owner.node->key(), folder, false}});
    auto entries = g.list_folder(owner_key, folder, "");
    REQUIRE_MESSAGE(entries, entries.error().to_string());
    REQUIRE(entries->size() == 2);
    CHECK(((*entries)[0].name == "docs" && (*entries)[0].dir));
    CHECK(((*entries)[1].name == "notes.txt" && !(*entries)[1].dir));
    auto got = g.read_folder_file(owner_key, folder, "docs/big.bin");
    REQUIRE(got);
    CHECK(std::string(got->begin(), got->end()) == big);
    auto docs = g.list_folder(owner_key, folder + "/docs", "");
    REQUIRE(docs);
    CHECK(docs->at(0).size == big.size());
    for (auto escape : {"../secret.txt", "/etc/hostname", "docs/../../secret.txt"}) {
        CAPTURE(escape);
        CHECK_FALSE(g.read_folder_file(owner_key, folder, escape));
    }
    CHECK_MESSAGE(!g.list_folder(owner_key, base->string(), ""), "the folder above");
    auto denied = g.write_folder_file(owner_key, folder, "notes.txt", as_bytes("changed"));
    REQUIRE_FALSE(denied);
    CHECK(denied.error().kind() == NodeError::Kind::refused);
    CHECK(denied.error().message().find("no grant") != std::string::npos);

    // A write grant writes, in several frames too.
    grant(*owner.node, g, trust::resource::Folder{folder}, Action::write);
    eventually("the write grant at the guest", [&] {
        const auto f = g.shared_folders();
        return !f.empty() && f.front().can_write;
    });
    REQUIRE(g.write_folder_file(owner_key, folder, "docs/copy.bin", as_bytes(big)));
    CHECK(read(share / "docs/copy.bin") == big);
    REQUIRE(g.write_folder_file(owner_key, folder, "empty.txt", {}));
    CHECK(read(share / "empty.txt").empty());
    REQUIRE(g.write_folder_file(owner_key, folder, "notes.txt", as_bytes("updated")));
    CHECK(read(share / "notes.txt") == "updated");
    stdfs::create_symlink("notes.txt", share / "link.txt");
    CHECK_FALSE(g.write_folder_file(owner_key, folder, "link.txt", as_bytes("changed")));
    CHECK(read(share / "notes.txt") == "updated");
    CHECK(stdfs::is_symlink(stdfs::symlink_status(share / "link.txt")));
    CHECK_FALSE(g.write_folder_file(owner_key, folder, "../escaped.txt", as_bytes("x")));
    CHECK_FALSE(stdfs::exists(*base / "escaped.txt"));
    const auto resources = owner.node->resources();
    CHECK(std::ranges::any_of(resources, [&](const auto& r) {
        const auto* f = std::get_if<trust::resource::Folder>(&r.first);
        return f && f->path == folder && r.second == "Folder " + folder;
    }));

    // Revoking the read grant leaves the write grant working; revoking it too ends access.
    REQUIRE(owner.node->revoke_grant(id));
    CHECK(g.list_folder(owner_key, folder, ""));
    for (const auto& gid : given(*owner.node)) REQUIRE(owner.node->revoke_grant(gid));
    CHECK_FALSE(g.list_folder(owner_key, folder, ""));
}
