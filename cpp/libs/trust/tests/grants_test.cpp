#include <doctest/doctest.h>

#include <filesystem>
#include <random>

#include "loa/trust/store.hpp"

using namespace loa::trust;
using loa::Errc;

namespace {

constexpr std::int64_t NOW = 1'000'000, TTL = 60'000;

std::unique_ptr<Store> store(std::uint8_t seed, const std::filesystem::path& path = ":memory:") {
    return std::move(*Store::open(path, NodeIdentity::from_secret_bytes(std::array<std::uint8_t, 32>{seed})));
}

Scope scope(Resource r, std::initializer_list<Action> a) { return *Scope::make(std::move(r), a); }

// `holder` proves `token` to `owner`.
loa::Result<VerifiedGrant> present(const Store& owner, const Store& holder, const std::vector<std::uint8_t>& token,
                                   std::int64_t now = NOW) {
    const auto challenge = *Challenge::random();
    return owner.verify(token, prove(holder.identity(), challenge, token), holder.key(), challenge, now);
}

struct Fixture {
    std::unique_ptr<Store> owner = store(1), alice = store(2), bob = store(3);
    IssuedGrant grant = *owner->issue(alice->key(),
                                      {{scope(resource::Session{"s1"}, {Action::drive}),
                                        scope(resource::Folder{"/home/x"}, {Action::read}),
                                        scope(resource::Ssh{"h"}, {Action::exec})},
                                       TTL, true, std::nullopt},
                                      NOW);
    Fixture() { REQUIRE(alice->receive(owner->key(), grant.token)); }
};

} // namespace

TEST_CASE("scopes") {
    CHECK(scope(resource::Session{"s"}, {Action::drive}).actions == ActionSet{Action::view, Action::suggest, Action::drive});
    CHECK(scope(resource::Folder{"/a"}, {Action::write}).actions == ActionSet{Action::read, Action::write});
    CHECK_FALSE(Scope::make(resource::Sandbox{}, {Action::view}));
    CHECK_FALSE(Scope::make(resource::Folder{"/a/../b"}, {Action::read}));
    CHECK_FALSE(Scope::make(resource::Folder{"relative"}, {Action::read}));
    CHECK(folder_ancestors("/a//b/./c") == std::vector<std::string>{"/", "/a", "/a/b", "/a/b/c"});
}

TEST_CASE("issue, verify and authorize") {
    Fixture f;
    const auto verified = present(*f.owner, *f.alice, f.grant.token);
    REQUIRE(verified);
    CHECK(verified->chain().size() == 1);
    CHECK(verified->expires_ms() == NOW + TTL);
    const SessionFacts s1{"s1", 1, std::nullopt}, s2{"s2", 1, std::nullopt};
    struct Case {
        const char* name;
        Request request;
        std::int64_t now;
        bool allowed;
    };
    const Case cases[] = {
        {"implied view", Request::session(Action::view, s1), NOW, true},
        {"drive", Request::session(Action::drive, s1), NOW, true},
        {"prompt inside", Request::turn(Action::suggest, s1, loa::core::NodeId{4}), NOW, true},
        {"fork not granted", Request::session(Action::fork, s1), NOW, false},
        {"other session", Request::session(Action::view, s2), NOW, false},
        {"folder below", Request::folder(Action::read, "/home/x/y"), NOW, true},
        {"folder write", Request::folder(Action::write, "/home/x"), NOW, false},
        {"folder above", Request::folder(Action::read, "/home"), NOW, false},
        {"ssh exec", Request::ssh(Action::exec, "h"), NOW, true},
        {"sandbox", Request::sandbox(Action::exec), NOW, false},
        {"expired", Request::session(Action::view, s1), NOW + TTL, false},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) { CHECK(verified->authorize(c.request, c.now).has_value() == c.allowed); }
    }
    CHECK(f.alice->received(f.grant.id).value()->scopes()->size() == 3);
}

TEST_CASE("verification refusals") {
    Fixture f;
    const auto challenge = *Challenge::random();
    struct Case {
        const char* name;
        std::function<loa::Result<VerifiedGrant>()> run;
    };
    const Case cases[] = {
        {"not the holder", [&] { return present(*f.owner, *f.bob, f.grant.token); }},
        {"proof over another challenge",
         [&] {
             const auto proof = prove(f.alice->identity(), *Challenge::random(), f.grant.token);
             return f.owner->verify(f.grant.token, proof, f.alice->key(), challenge, NOW);
         }},
        {"signed by another root", [&] { return present(*f.bob, *f.alice, f.grant.token); }},
        {"expired", [&] { return present(*f.owner, *f.alice, f.grant.token, NOW + TTL); }},
        {"revoked",
         [&] {
             REQUIRE(f.owner->revoke(f.grant.id, NOW));
             return present(*f.owner, *f.alice, f.grant.token);
         }},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            const auto r = c.run();
            REQUIRE_FALSE(r);
            CHECK(r.error().code == Errc::permission_denied);
        }
    }
}

TEST_CASE("re-share narrows and chains") {
    Fixture f;
    const auto shared = f.alice->reshare(f.grant.id, f.bob->key(),
                                         {std::vector{scope(resource::Session{"s1"}, {Action::view})}, TTL / 2, false}, NOW);
    REQUIRE(shared);
    REQUIRE(f.bob->receive(f.owner->key(), shared->token));
    const auto verified = present(*f.owner, *f.bob, shared->token);
    REQUIRE(verified);
    CHECK(verified->chain().size() == 2);
    CHECK(verified->chain()[1].issuer == f.alice->key());
    const SessionFacts s1{"s1", 1, std::nullopt};
    CHECK(verified->authorize(Request::session(Action::view, s1), NOW));
    CHECK_FALSE(verified->authorize(Request::session(Action::drive, s1), NOW));
    CHECK_FALSE(f.bob->reshare(shared->id, f.alice->key(), {std::nullopt, TTL, false}, NOW)); // may not re-share
    REQUIRE(f.owner->record_revocation(f.grant.id, f.owner->key(), NOW));
    CHECK_FALSE(present(*f.owner, *f.bob, shared->token)); // the parent's revocation ends the re-share
    CHECK(f.alice->renew(shared->id, f.bob->key(), NOW + 1)); // re-shares renew from the held parent
}

TEST_CASE("renew, extend and renewal rounds") {
    Fixture f;
    const auto later = f.owner->renew(f.grant.id, f.alice->key(), NOW + 1000);
    REQUIRE(later);
    CHECK(later->expires_ms == NOW + 1000 + TTL);
    CHECK(f.owner->renew(f.grant.id, f.bob->key(), NOW).error().code == Errc::permission_denied);
    CHECK(f.alice->receive(f.owner->key(), later->token, &f.grant.id));
    CHECK(f.alice->receive(f.owner->key(), f.grant.token, &f.grant.id).error().code == Errc::rejected); // not fresher

    const auto ended = f.owner->extend(f.grant.id, NOW + 5000, NOW + 2000);
    REQUIRE(ended);
    CHECK(ended->expires_ms == NOW + 5000);
    CHECK(f.owner->issued()->front().until_ms == NOW + 5000);

    const auto fetch = [&](const PublicKey&, const GrantId& id) -> loa::Result<std::vector<std::uint8_t>> {
        auto fresh = f.owner->renew(id, f.alice->key(), NOW + TTL);
        if (!fresh) return loa::fail(Errc::rejected, fresh.error().msg);
        return fresh->token;
    };
    REQUIRE(f.alice->next_renewal(10'000) == NOW + 1000 + TTL - 10'000);
    CHECK(f.alice->renew_due(fetch, NOW, 10'000)->empty()); // not due yet
    f.owner = store(1); // unknown to a fresh issuer store: refused for good
    const auto round = f.alice->renew_due(fetch, NOW + TTL, 10'000);
    REQUIRE(round->size() == 1);
    CHECK(round->front().kind == RenewOutcome::Kind::refused);
    CHECK(f.alice->next_renewal(10'000) == std::nullopt);
}

TEST_CASE("grants persist") {
    const auto path = std::filesystem::temp_directory_path() / ("loa-grants-" + std::to_string(std::random_device{}()));
    GrantId id;
    {
        auto owner = store(1, path);
        id = owner->issue(store(2)->key(), {{scope(resource::Sandbox{}, {Action::exec})}, TTL, false, NOW + TTL}, NOW)->id;
    }
    const auto records = store(1, path)->issued();
    REQUIRE(records->size() == 1);
    CHECK(records->front().id == id);
    CHECK(records->front().scopes->front().resource == Resource{resource::Sandbox{}});
    CHECK(records->front().until_ms == NOW + TTL);
    CHECK(store(1, path)->revoke(GrantId{"nope"}, NOW).error().code == Errc::not_found);
    std::filesystem::remove(path);
}
