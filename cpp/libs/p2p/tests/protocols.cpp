// The protocol layer on a minimal loopback TCP `NodeHost` (TLS 1.3 + yamux):
// hello validation, proofs, refusals, slow subscribers and grant renewal over
// omp/control/1. The two-node scenarios of `crates/loa-p2p/tests/two_nodes.rs`
// run on the real `Node` in two_nodes.cpp.

#include <doctest/doctest.h>

#include <asio.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>

#include "loa/bus/bus.hpp"
#include "loa/bus/store.hpp"
#include "loa/p2p/auth.hpp"
#include "loa/p2p/protocols/control.hpp"
#include "loa/p2p/protocols/extra.hpp"
#include "loa/p2p/protocols/folder.hpp"
#include "loa/p2p/protocols/session.hpp"
#include "loa/p2p/sessions.hpp"
#include "loa/p2p/tcp.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/time.hpp"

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

// A node: grant store, bus sessions and the protocols on a loopback TCP transport.
class TestNode final : public NodeHost, public std::enable_shared_from_this<TestNode> {
  public:
    static std::shared_ptr<TestNode> make(std::string name, std::vector<AddedProtocol> added = {}) {
        auto identity = trust::NodeIdentity::generate();
        REQUIRE(identity);
        auto store = trust::GrantStore::open_in_memory();
        REQUIRE(store);
        auto node = std::shared_ptr<TestNode>(new TestNode(std::move(name), *identity,
                                                           std::make_shared<trust::GrantStore>(std::move(*store))));
        std::weak_ptr<NodeHost> weak = node;
        Router router;
        router.handler(wire::CONTROL, served(weak, control::serve));
        router.handler(wire::SESSION, served(weak, session::serve));
        router.handler(wire::FOLDER, served(weak, folder::serve));
        for (auto& protocol : added)
            router.handler(protocol.label(), served(weak, [protocol](NodeHost& host, const Connection& conn, Stream s) {
                               return extra::serve(host, conn, std::move(s), protocol);
                           }));
        auto tcp = Tcp::bind(identity->secret_bytes(), "127.0.0.1:0", std::move(router));
        REQUIRE(tcp);
        node->tcp_ = *tcp;
        return node;
    }

    ~TestNode() override { tcp_->close(); }

    NodeId key() const override { return grants_.key(); }
    GrantService& grants() const override { return grants_; }
    LocalSessions& local_sessions() const override { return *sessions_; }
    wire::Hello hello() const override {
        wire::Hello hello{"0.4.2", {}, name_};
        for (auto label : wire::LOCAL) hello.protocols.push_back({std::string(label.substr(0, label.rfind('/'))), 1});
        return hello;
    }
    void observe(const NodeId& peer, const wire::Hello& hello, TransportKind) override {
        std::scoped_lock lock(mutex_);
        seen_[peer] = hello;
    }
    void changed() override {
        std::scoped_lock lock(mutex_);
        ++changes_;
    }
    void prompt_requested(PromptRequested request) override {
        std::scoped_lock lock(mutex_);
        prompts_.push_back(std::move(request));
    }
    void answer_requested(AnswerRequested request) override {
        std::scoped_lock lock(mutex_);
        answers_.push_back(std::move(request));
    }
    Result<Connection> dial(const NodeId& peer, std::string_view alpn) override {
        std::vector<SocketAddr> hints;
        {
            std::scoped_lock lock(mutex_);
            if (auto it = addresses_.find(peer); it != addresses_.end()) hints.push_back(it->second);
        }
        return tcp_->dial(peer, hints, alpn);
    }
    Result<Connection> dial_any(const SocketAddr& addr, std::string_view alpn) override { return tcp_->dial_any(addr, alpn); }

    SocketAddr address() const { return tcp_->local_addrs().at(0); }
    void meet(const TestNode& other) {
        std::scoped_lock lock(mutex_);
        addresses_[other.key()] = other.address();
    }
    std::optional<wire::Hello> seen(const NodeId& peer) {
        std::scoped_lock lock(mutex_);
        auto it = seen_.find(peer);
        return it == seen_.end() ? std::nullopt : std::optional(it->second);
    }
    std::vector<PromptRequested> prompts() {
        std::scoped_lock lock(mutex_);
        return prompts_;
    }

    // Issues a grant to `guest` and delivers it over control.
    trust::GrantId grant(TestNode& guest, trust::Resource resource, Action action) {
        auto scope = trust::Scope::make(std::move(resource), {action});
        REQUIRE(scope);
        auto issued = grants_.store->issue(grants_.identity, guest.key(),
                                           trust::GrantSpec{{*scope}, trust::DEFAULT_TTL_MS, false, std::nullopt},
                                           runtime::time::now_ms());
        REQUIRE(issued);
        auto delivered = control::call_peer(*this, guest.key(), wire::GrantDelivery{issued->token, {}});
        REQUIRE_MESSAGE(delivered, delivered.error().to_string());
        return issued->id;
    }

    void revoke(TestNode& guest, const trust::GrantId& id) {
        REQUIRE(grants_.store->revoke(key(), id, runtime::time::now_ms()));
        const auto& text = id.as_str();
        auto told = control::call_peer(*this, guest.key(), wire::GrantRevocation{Bytes(text.begin(), text.end())});
        REQUIRE_MESSAGE(told, told.error().to_string());
    }

    std::vector<trust::GrantId> given() const {
        std::vector<trust::GrantId> out;
        for (auto& g : grants_.infos())
            if (g.direction == GrantDirection::given && !g.ended) out.push_back(g.id);
        return out;
    }

    // A live session on this node's bus with a prompt and an answer; the writer and the answer.
    std::pair<std::shared_ptr<bus::SessionWriter>, core::NodeId> session(const std::string& id) {
        const auto me = trust::to_bus(key());
        auto writer = bus_->open(bus::WriterConfig{bus::SessionId(id), me, me, {}, std::make_unique<Discard>(), grants_.access});
        REQUIRE(writer);
        const auto ts = runtime::time::now_ms();
        auto root = (*writer)->commit_at(Draft::insert(core::NodeId::DOCUMENT, ElementKind::Session,
                                                       {{std::string(attr::ID), Value(id)},
                                                        {std::string(attr::HARNESS), Value("omp")},
                                                        {std::string(attr::NODE), Value(key().to_string())},
                                                        {std::string(attr::CREATED), Value(ts)},
                                                        {std::string(attr::SCHEMA), Value(1)},
                                                        {std::string(attr::TITLE), Value("Fix the parser")},
                                                        {std::string(attr::PROJECT), Value("/home/owner/secret-project")}}),
                                         ts);
        REQUIRE(root);
        auto turn = (*writer)->commit_at(Draft::insert(root->node, ElementKind::Turn), ts);
        REQUIRE(turn);
        REQUIRE((*writer)->commit_at(
            Draft::insert(turn->node, ElementKind::Message, {{std::string(attr::ROLE), Value("user")}}, "Why does it fail?"), ts));
        auto answer = (*writer)->commit_at(
            Draft::insert(turn->node, ElementKind::Message, {{std::string(attr::ROLE), Value("assistant")}}, "Because"), ts);
        REQUIRE(answer);
        return {*writer, answer->node};
    }

  private:
    TestNode(std::string name, trust::NodeIdentity identity, std::shared_ptr<trust::GrantStore> store)
        : name_(std::move(name)), grants_(std::move(store), std::move(identity), 3 * 60'000),
          bus_(std::make_shared<bus::Bus>()), sessions_(std::make_shared<BusSessions>(bus_)) {}

    std::string name_;
    mutable GrantService grants_;
    std::shared_ptr<bus::Bus> bus_;
    std::shared_ptr<BusSessions> sessions_;
    std::shared_ptr<Tcp> tcp_;
    std::mutex mutex_;
    std::map<NodeId, SocketAddr> addresses_;
    std::map<NodeId, wire::Hello> seen_;
    std::vector<PromptRequested> prompts_;
    std::vector<AnswerRequested> answers_;
    int changes_ = 0;
};

std::pair<std::shared_ptr<TestNode>, std::shared_ptr<TestNode>> pair(std::string owner, std::string guest,
                                                                     std::vector<AddedProtocol> added = {}) {
    auto a = TestNode::make(std::move(owner), std::move(added));
    auto b = TestNode::make(std::move(guest));
    a->meet(*b);
    b->meet(*a);
    return {a, b};
}

template <class F>
void eventually(const char* what, F check) {
    for (int i = 0; i < 400; ++i) {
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

} // namespace

TEST_CASE("hello validation") {
    CHECK(control::valid_hello(wire::Hello{"1", {{"omp/control", 1}}, ""}));
    CHECK_FALSE(control::valid_hello(wire::Hello{"", {}, ""}));
    CHECK_FALSE(control::valid_hello(wire::Hello{"1", {{"", 1}}, ""}));
    CHECK_FALSE(control::valid_hello(wire::Hello{"1", {{"omp/control", 0}}, ""}));
}

TEST_CASE("a grant proved against a fresh challenge counts; a replayed proof does not") {
    auto [owner, guest] = pair("owner", "guest");
    owner->grant(*guest, trust::resource::Session{"s"}, Action::view);
    const auto guest_key = trust::to_bus(guest->key());

    // Fresh: the guest answers this very challenge.
    {
        auto [a, b] = duplex(64 * 1024);
        std::thread requester([&, b = std::move(b)]() mutable { REQUIRE(guest->grants().present(owner->key(), b)); });
        REQUIRE(owner->grants().challenge(guest->key(), a));
        requester.join();
        CHECK(owner->grants().access->live_grants(guest_key, runtime::time::now_ms()).size() == 1);
    }

    // Replayed: a proof captured from an earlier challenge, presented to a new one.
    auto received = guest->grants().store->received_all();
    REQUIRE(received);
    REQUIRE(received->size() == 1);
    const auto token = received->front().token;
    auto old = trust::Challenge::random();
    REQUIRE(old);
    const auto stale = trust::prove(guest->grants().identity, *old, token);
    auto [a, b] = duplex(64 * 1024);
    std::thread replayer([&, b = std::move(b)]() mutable {
        auto challenge = wire::expect<wire::Frame>(*b.recv);
        REQUIRE(challenge);
        wire::Present present{{{token, Bytes(stale.bytes.begin(), stale.bytes.end())}}};
        REQUIRE(wire::send(*b.send, wire::Frame{wire::Body(present)}));
    });
    REQUIRE(owner->grants().challenge(guest->key(), a));
    replayer.join();
    CHECK(owner->grants().access->live_grants(guest_key, runtime::time::now_ms()).empty());
}

TEST_CASE("sessions without a grant are not listed or opened") {
    auto [owner, guest] = pair("owner", "guest");
    owner->session("s-private");
    auto listed = session::list(*guest, owner->key());
    REQUIRE(listed);
    CHECK(listed->empty());
    auto opened = session::open(*guest, owner->key(), "s-private");
    REQUIRE_FALSE(opened);
    CHECK(opened.error().to_string() == "the peer refused: no view grant on s-private");
    auto missing = session::open(*guest, owner->key(), "nope");
    REQUIRE_FALSE(missing);
    CHECK(missing.error().to_string() == "the peer refused: no such session");
}

TEST_CASE("a subscriber that falls 4096 events behind is cut off") {
    auto [owner, guest] = pair("owner", "guest");
    auto [writer, answer] = owner->session("s-slow");
    owner->grant(*guest, trust::resource::Session{"s-slow"}, Action::view);
    auto conn = guest->dial(owner->key(), wire::SESSION);
    REQUIRE(conn);
    auto stream = (*conn)->open_stream();
    REQUIRE(stream);
    REQUIRE(wire::send(*stream->send, wire::Frame{wire::Body(wire::Subscribe{"s-slow", 0})}));
    REQUIRE(guest->grants().present(owner->key(), *stream));
    auto seed = wire::expect<wire::Frame>(*stream->recv);
    REQUIRE(seed);
    REQUIRE(std::holds_alternative<wire::Seed>(*seed->body));
    // The owner blocks on the unread stream while its bus queue overflows.
    const std::string chunk(4096, 'x');
    for (std::size_t i = 0; i < SUBSCRIBER_QUEUE * 3; ++i)
        REQUIRE(writer->commit_at(Draft::append(answer, chunk), runtime::time::now_ms()));
    std::optional<std::string> last;
    std::size_t updates = 0;
    while (true) {
        auto frame = wire::recv<wire::Frame>(*stream->recv);
        REQUIRE(frame);
        if (!*frame) break;
        if (auto* ack = std::get_if<wire::Ack>(&*(*frame)->body)) last = ack->error;
        else ++updates;
    }
    CHECK(last == "fell behind; open the session again");
    CHECK(updates < SUBSCRIBER_QUEUE * 3);
    (*conn)->close(0, "done");
}

TEST_CASE("grants renew over control and stop after revocation") {
    auto [owner, guest] = pair("owner", "guest");
    auto id = owner->grant(*guest, trust::resource::Session{"s"}, Action::view);
    auto held = guest->grants().store->received(id);
    REQUIRE(held);
    REQUIRE(*held);
    const auto first = (**held).expires_ms;
    std::this_thread::sleep_for(5ms);

    control::RenewVia via(guest);
    asio::io_context io;
    std::optional<std::expected<std::vector<std::uint8_t>, trust::RenewFailure>> renewed;
    asio::co_spawn(io, [&]() -> asio::awaitable<void> { renewed = co_await via.renew(owner->key(), id); }, asio::detached);
    io.run();
    REQUIRE(renewed);
    REQUIRE_MESSAGE(*renewed, renewed->error().to_string());
    auto stored = guest->grants().store->receive_renewal(guest->key(), owner->key(), id, **renewed);
    REQUIRE(stored);
    CHECK(stored->expires_ms > first);

    owner->revoke(*guest, id);
    CHECK(guest->grants().infos().at(0).ended);
    CHECK_FALSE(guest->grants().holds_from(owner->key()));
    io.restart();
    renewed.reset();
    asio::co_spawn(io, [&]() -> asio::awaitable<void> { renewed = co_await via.renew(owner->key(), id); }, asio::detached);
    io.run();
    REQUIRE(renewed);
    REQUIRE_FALSE(*renewed);
    CHECK(renewed->error().kind == trust::RenewFailure::Kind::refused);
}

TEST_CASE("only a grant's issuer may deliver or revoke it") {
    auto [owner, guest] = pair("owner", "guest");
    auto third = TestNode::make("third");
    third->meet(*guest);
    guest->meet(*third);
    auto scope = trust::Scope::make(trust::resource::Session{"s"}, {Action::view});
    REQUIRE(scope);
    auto issued = owner->grants().store->issue(owner->grants().identity, guest->key(),
                                               trust::GrantSpec{{*scope}, trust::DEFAULT_TTL_MS, false, std::nullopt},
                                               runtime::time::now_ms());
    REQUIRE(issued);
    // Forwarded by a third node, naming the owner as root.
    const auto& root = owner->key().bytes;
    auto forwarded = control::call_peer(*third, guest->key(), wire::GrantDelivery{issued->token, Bytes(root.begin(), root.end())});
    REQUIRE_FALSE(forwarded);
    CHECK(forwarded.error().to_string() == "the peer refused: the peer refused: only a grant's issuer may deliver it");

    auto id = owner->grant(*guest, trust::resource::Session{"s2"}, Action::view);
    const auto& text = id.as_str();
    auto revoked = control::call_peer(*third, guest->key(), wire::GrantRevocation{Bytes(text.begin(), text.end())});
    REQUIRE_FALSE(revoked);
    CHECK(revoked.error().to_string() == "the peer refused: the peer refused: only a grant's issuer may revoke it");
    CHECK(guest->grants().holds_from(owner->key()));

    control::Probe probe(guest);
    CHECK(probe.probe(owner->address()) == owner->key());
}
