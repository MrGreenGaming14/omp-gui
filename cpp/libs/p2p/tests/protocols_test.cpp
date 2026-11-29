// One request/response table per protocol, between two loopback nodes.

#include <algorithm>
#include <fstream>

#include "fixture.hpp"

using namespace fixture;
namespace res = trust::resource;
using trust::Action;

namespace {

std::optional<GrantInfo> held(const Node& node) {
    for (auto& g : node.grant_infos())
        if (g.direction == GrantDirection::received) return g;
    return std::nullopt;
}

} // namespace

TEST_CASE("control: grant delivery, renewal and revocation") {
    Pair pair;
    const auto id = pair.owner.grant(pair.guest, res::Session{"s1"}, Action::view);
    REQUIRE(eventually([&] { return held(*pair.guest.node).has_value(); }));
    const auto first = *held(*pair.guest.node);
    CHECK(first.id == id);
    CHECK(first.peer == pair.owner.node->key());
    CHECK(first.scopes == std::vector{*trust::Scope::make(res::Session{"s1"}, {Action::view})});
    std::this_thread::sleep_for(5ms);
    const auto renewed = pair.guest.node->renew_due();
    REQUIRE(renewed.size() == 1);
    CHECK(renewed[0].kind == trust::RenewOutcome::Kind::renewed);
    CHECK(held(*pair.guest.node)->expires_ms > first.expires_ms);
    REQUIRE(pair.owner.node->revoke_grant(id));
    REQUIRE(eventually([&] { return held(*pair.guest.node)->ended; }));
    CHECK(pair.guest.node->renew_due().empty()); // refused grants are not asked again
    CHECK(pair.owner.node->revoke_grant(trust::GrantId{"nope"}).error().code == Errc::not_found);
}

TEST_CASE("session: list, open, prompt and drive") {
    Pair pair;
    const auto turn = pair.owner.session("s1");
    pair.owner.session("hidden");
    auto events = pair.owner.node->events();
    const auto guest = [&] { return pair.guest.node.get(); };
    const auto owner = pair.owner.key();
    CHECK(guest()->list_remote(owner)->empty());
    CHECK(guest()->open_remote(owner, "s1").error().code == Errc::rejected);
    pair.owner.grant(pair.guest, res::Session{"s1"}, Action::drive);
    REQUIRE(eventually([&] { return held(*guest()).has_value(); }));

    const auto list = guest()->list_remote(owner);
    REQUIRE(list->size() == 1);
    CHECK((*list)[0].id == "s1");
    CHECK((*list)[0].title == "Fix it");
    CHECK((*list)[0].actions == std::vector{Action::view, Action::suggest, Action::drive});
    CHECK(guest()->remote_sessions() == *list);

    auto view = guest()->open_remote(owner, "s1");
    REQUIRE_MESSAGE(view, view.error().to_string());
    CHECK((*view)->can(Action::drive));
    CHECK_FALSE((*view)->can(Action::fork));
    CHECK((*view)->writer()->with_dom([](const core::Dom& dom) { return dom.size(); }) == 3);
    struct Case {
        const char* name;
        std::string session, text;
        bool ok;
    };
    for (const auto& c : {Case{"granted", "s1", "go on", true}, Case{"not granted", "hidden", "x", false},
                          Case{"empty", "s1", "  ", false}}) {
        INFO(c.name);
        CHECK(guest()->prompt_remote(owner, c.session, c.text).has_value() == c.ok);
    }
    REQUIRE(guest()->prompt_remote(owner, "s1", "again"));
    bool prompted = false;
    while (auto event = events.recv(1s))
        if (const auto* p = event->has_value() ? std::get_if<PromptRequested>(&**event) : nullptr) prompted = p->text == "again";
    CHECK(prompted);

    const auto visible_turn = (*view)->writer()->with_dom([](const core::Dom& dom) { return dom.root()->children.front(); });
    auto driven = (*view)->drive(core::Draft::insert(visible_turn, core::ElementKind::Message,
                                                     {{std::string(attr::ROLE), core::Value("user")}}, "from the guest"));
    REQUIRE_MESSAGE(driven, driven.error().to_string());
    CHECK_FALSE(driven->conflict);
    CHECK(pair.owner.writers[0]->with_dom([&](const core::Dom& dom) { return dom.get(turn)->children.size(); }) == 2);
    CHECK(eventually([&] { return (*view)->source_seq() == driven->seq; }));
    CHECK((*view)->drive(core::Draft::remove(visible_turn), 1)->conflict);
    CHECK(guest()->fork_remote(owner, "s1").error().code == Errc::rejected); // drive does not imply fork
}

TEST_CASE("folder: list, read and write within grants") {
    Pair pair;
    const auto shared = pair.owner.dir.path() / "shared";
    std::filesystem::create_directories(shared / "sub");
    std::ofstream(shared / "a.txt") << "hello";
    const auto folder = std::filesystem::canonical(shared).string();
    pair.owner.grant(pair.guest, res::Folder{folder}, Action::read);
    REQUIRE(eventually([&] { return !pair.guest.node->shared_folders().empty(); }));
    CHECK(pair.guest.node->shared_folders() == std::vector{SharedFolder{pair.owner.node->key(), folder, false}});
    const auto owner = pair.owner.key();
    auto& guest = *pair.guest.node;
    CHECK(guest.list_folder(owner, folder, "") == std::vector<FolderEntry>{{"sub", true, 0}, {"a.txt", false, 5}});
    CHECK(guest.read_folder_file(owner, folder, "a.txt") == Bytes{'h', 'e', 'l', 'l', 'o'});
    const Bytes data{'x', 'y'};
    struct Case {
        const char* name;
        std::string folder, path;
        bool write, ok;
    };
    for (const auto& c : {Case{"read outside the grant", "/", "etc/hostname", false, false},
                          Case{"escape with ..", folder, "../../x", false, false},
                          Case{"missing file", folder, "nope.txt", false, false},
                          Case{"write without the grant", folder, "b.txt", true, false}}) {
        SUBCASE(c.name) {
            const auto r = c.write ? guest.write_folder_file(owner, c.folder, c.path, data)
                                   : guest.read_folder_file(owner, c.folder, c.path).transform([](auto&&) {});
            CHECK(r.has_value() == c.ok);
        }
    }
    pair.owner.grant(pair.guest, res::Folder{folder}, Action::write);
    REQUIRE(eventually([&] { return guest.shared_folders().front().can_write; }));
    REQUIRE(guest.write_folder_file(owner, folder, "sub/b.txt", data));
    std::string written;
    std::getline(std::ifstream(shared / "sub/b.txt"), written);
    CHECK(written == "xy");
}

TEST_CASE("added protocol: grant-gated streams") {
    const AddedProtocol echo{"echo", 1, {res::Sandbox{}, Action::exec}, [](const NodeId&, Stream stream) {
                                 std::array<std::uint8_t, 4> buf{};
                                 if (stream.recv->read_exact(buf)) (void)stream.send->write_all(buf);
                             }};
    Pair pair(false, {echo});
    const auto& owner = pair.owner.node->key();
    CHECK(pair.guest.node->open_stream(owner, "echo", 1).error().code == Errc::rejected);
    CHECK_FALSE(pair.guest.node->open_stream(owner, "echo", 2));
    CHECK(pair.guest.node->granting_peers({res::Sandbox{}, Action::exec}).empty());
    pair.owner.grant(pair.guest, res::Sandbox{}, Action::exec);
    REQUIRE(eventually([&] { return !pair.guest.node->granting_peers({res::Sandbox{}, Action::exec}).empty(); }));
    auto stream = pair.guest.node->open_stream(owner, "echo", 1);
    REQUIRE_MESSAGE(stream, stream.error().to_string());
    const std::array<std::uint8_t, 4> ping{1, 2, 3, 4};
    REQUIRE(stream->send->write_all(ping));
    std::array<std::uint8_t, 4> pong{};
    REQUIRE(stream->recv->read_exact(pong));
    CHECK(pong == ping);
    CHECK(std::ranges::count(pair.owner.node->resources(), std::string(SANDBOX_LABEL), &std::pair<trust::Resource, std::string>::second) == 1);
}
