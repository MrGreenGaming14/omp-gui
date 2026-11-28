// Checks against Rust goldens in `cpp/tests/golden/trust` (`cpp/tests/format_golden_gen`):
// - `keychain.txt`: the service and user the Rust `OsKeychain` stores its secret under.
// - `rust_root_token.bin` / `rust_reshared_token.bin`: a grant Rust issued (root seed 21 to seed 22) and the
//   re-share seed 22 cut from it for seed 23, with `rust_tokens.json` naming ids, keys, expiries and definitions.
//   Both verify here. Minting the same grants here with the same ids gives byte-identical serialized `Block`s.
//
// What can't be byte-compared, and why: every biscuit block carries `nextKey`, the public half of a fresh
// random ephemeral key pair, and the block `signature` covers it; the token's `proof` is the last ephemeral secret.
// So a token minted twice, in Rust or here, differs in those fields. The `block` bytes (the Datalog: symbols,
// facts, checks, context) are deterministic. A re-share appended here to the Rust root token also keeps the
// Rust authority block whole, and its third-party `externalSignature` (Ed25519 by the re-sharer over the block
// and the previous block's signature) matches byte for byte.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "loa/runtime/json.hpp"
#include "loa/runtime/proto.hpp"
#include "loa/trust/keystore.hpp"
#include "loa/trust/store.hpp"
#include "loa/trust/token.hpp"

using namespace loa::trust;
using loa::core::NodeId;
namespace fs = std::filesystem;
namespace json = loa::runtime::json;
namespace proto = loa::runtime::proto;

namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes golden_bytes(const char* name) {
    std::ifstream in(fs::path(LOA_GOLDEN_DIR) / "trust" / name, std::ios::binary);
    REQUIRE(in);
    return {std::istreambuf_iterator<char>(in), {}};
}

std::string golden_text(const char* name) {
    const auto bytes = golden_bytes(name);
    return {bytes.begin(), bytes.end()};
}

NodeIdentity key(std::uint8_t byte) {
    std::array<std::uint8_t, 32> seed{};
    seed.fill(byte);
    return NodeIdentity::from_secret_bytes(seed);
}

Scope scope(Resource resource, std::initializer_list<Action> actions) {
    auto s = Scope::make(std::move(resource), actions);
    REQUIRE(s.has_value());
    return *s;
}

// The fields of one biscuit `SignedBlock`.
struct SignedBlock {
    Bytes block, next_key, signature, external_signature;
    std::optional<std::uint64_t> version;
};

// The fields of a serialized biscuit `Biscuit`.
struct Biscuit {
    SignedBlock authority;
    std::vector<SignedBlock> blocks;
    Bytes proof;
};

SignedBlock signed_block(std::span<const std::uint8_t> bytes) {
    SignedBlock out;
    proto::Reader r(bytes);
    while (!r.done()) {
        auto tag = r.tag();
        REQUIRE(tag.has_value());
        if (tag->field == 5) {
            out.version = r.varint().value();
            continue;
        }
        REQUIRE(tag->type == proto::WireType::len);
        auto value = r.len().value();
        Bytes copy(value.begin(), value.end());
        switch (tag->field) {
        case 1: out.block = std::move(copy); break;
        case 2: out.next_key = std::move(copy); break;
        case 3: out.signature = std::move(copy); break;
        case 4: out.external_signature = std::move(copy); break;
        default: FAIL("unexpected SignedBlock field " << tag->field);
        }
    }
    return out;
}

Biscuit biscuit(std::span<const std::uint8_t> bytes) {
    Biscuit out;
    proto::Reader r(bytes);
    while (!r.done()) {
        auto tag = r.tag();
        REQUIRE(tag.has_value());
        REQUIRE(tag->type == proto::WireType::len);
        auto value = r.len().value();
        switch (tag->field) {
        case 2: out.authority = signed_block(value); break;
        case 3: out.blocks.push_back(signed_block(value)); break;
        case 4: out.proof.assign(value.begin(), value.end()); break;
        default: FAIL("unexpected Biscuit field " << tag->field);
        }
    }
    return out;
}

struct Facts {
    json::Value doc;
    const json::Value& at(std::string_view a, std::string_view b = {}) const {
        const auto* v = doc.find(a);
        REQUIRE(v);
        if (!b.empty()) v = v->find(b);
        REQUIRE(v);
        return *v;
    }
    std::string str(std::string_view a, std::string_view b = {}) const { return *at(a, b).as_string(); }
    std::int64_t num(std::string_view a, std::string_view b = {}) const { return *at(a, b).as_i64(); }
};

Facts facts() { return {json::parse(golden_text("rust_tokens.json")).value()}; }

GrantStore store() { return GrantStore::open_in_memory().value(); }

std::expected<VerifiedGrant, Denied> present(const NodeIdentity& root, const GrantStore& revocations, const NodeIdentity& holder,
                                             std::span<const std::uint8_t> token, std::int64_t now) {
    Challenge challenge;
    challenge.bytes.fill(7);
    const auto proof = prove(holder, challenge, token);
    return Verifier(root.public_key(), revocations).verify(Presented{token, &proof}, holder.public_key(), challenge, now);
}

// The definitions the generator issued with.
GrantSpec root_spec() {
    return GrantSpec{{scope(resource::Session{"x"}, {Action::view, Action::drive}), scope(resource::Folder{"/srv/share"}, {Action::read}),
                      scope(resource::Prompt{"two", NodeId{3}}, {Action::view})},
                     1'000'000'000'000,
                     true,
                     std::nullopt};
}

Narrowing narrowing() { return Narrowing{std::vector<Scope>{scope(resource::Session{"x"}, {Action::view})}, 60'000, false}; }

} // namespace

TEST_CASE("format: the OS keychain entry uses the Rust service and user names") {
    CHECK(golden_text("keychain.txt") == std::string("service ") + OsKeychain::SERVICE + "\nuser " + OsKeychain::USER + "\n");
}

TEST_CASE("format: the Rust definitions' scope JSON matches ours byte for byte") {
    const auto f = facts();
    const auto check_scopes = [](const json::Value& want, const std::vector<Scope>& ours) {
        const auto* list = want.find("scopes");
        REQUIRE(list);
        REQUIRE(list->as_array());
        REQUIRE(list->as_array()->size() == ours.size());
        for (std::size_t i = 0; i < ours.size(); ++i) CHECK(json::dump((*list->as_array())[i]) == json::dump(scope_to_json(ours[i])));
    };
    check_scopes(f.at("root_grant", "definition"), root_spec().scopes);
    check_scopes(f.at("reshare_grant", "definition"), *narrowing().scopes);
}

TEST_CASE("format: tokens Rust minted verify and authorize here") {
    const auto f = facts();
    const std::int64_t now = f.num("now_ms");
    const auto root = key(21), holder = key(22), next = key(23);
    REQUIRE(f.str("root") == root.public_key().to_string());
    REQUIRE(f.str("holder") == holder.public_key().to_string());
    REQUIRE(f.str("reshare_holder") == next.public_key().to_string());
    const auto s = store();

    const auto root_token = golden_bytes("rust_root_token.bin");
    auto grant = present(root, s, holder, root_token, now);
    REQUIRE(grant.has_value());
    REQUIRE(grant->chain().size() == 1);
    CHECK(grant->chain()[0].grant.value == f.str("root_grant", "id"));
    CHECK(grant->chain()[0].reshare);
    CHECK(grant->expires_ms() == f.num("root_grant", "expires_ms"));
    const SessionFacts x{"x", 0, std::nullopt};
    CHECK(grant->authorize(Request::session(Action::drive, x), now).has_value());
    CHECK_FALSE(grant->authorize(Request::session(Action::fork, x), now).has_value());
    auto scopes = token_scopes(root_token, root.public_key());
    REQUIRE(scopes.has_value());
    REQUIRE(scopes->size() == 3);
    for (const auto& s : root_spec().scopes) CHECK(std::ranges::find(*scopes, s) != scopes->end());
    // Only its holder may present it.
    CHECK_FALSE(present(root, s, next, root_token, now).has_value());

    const auto reshared_token = golden_bytes("rust_reshared_token.bin");
    auto reshared = present(root, s, next, reshared_token, now);
    REQUIRE(reshared.has_value());
    REQUIRE(reshared->chain().size() == 2);
    CHECK(reshared->chain()[1].grant.value == f.str("reshare_grant", "id"));
    CHECK_FALSE(reshared->chain()[1].reshare);
    CHECK(reshared->expires_ms() == f.num("reshare_grant", "expires_ms"));
    CHECK(reshared->authorize(Request::session(Action::view, x), now).has_value());
    CHECK_FALSE(reshared->authorize(Request::session(Action::drive, x), now).has_value());
#ifndef _WIN32
    CHECK_FALSE(reshared->authorize(Request::folder(Action::read, "/srv/share/a"), now).has_value());
#endif
}

TEST_CASE("format: tokens minted here with the Rust grant ids serialize the same blocks") {
    const auto f = facts();
    const std::int64_t now = f.num("now_ms");
    const auto root = key(21), holder = key(22), next = key(23);
    const GrantId root_id{f.str("root_grant", "id")}, reshare_id{f.str("reshare_grant", "id")};
    const auto rust_root = golden_bytes("rust_root_token.bin");
    const auto rust_reshared = golden_bytes("rust_reshared_token.bin");

    // The root grant, renewed here under its Rust id.
    const auto issuer = store();
    REQUIRE(issuer.insert_issued(IssuedGrant{root_id, holder.public_key(), {}, f.num("root_grant", "expires_ms")}, Definition{root_spec()},
                                 nullptr, now));
    auto ours = issuer.renew(root, root_id, holder.public_key(), now);
    REQUIRE(ours.has_value());
    CHECK(ours->expires_ms == f.num("root_grant", "expires_ms"));
    const auto theirs = biscuit(rust_root), mine = biscuit(ours->token);
    CHECK(mine.blocks.empty());
    CHECK(mine.authority.block == theirs.authority.block);
    CHECK(mine.authority.version == theirs.authority.version);
    CHECK(mine.authority.external_signature == theirs.authority.external_signature); // none on a root block
    CHECK(mine.authority.next_key != theirs.authority.next_key);                     // fresh ephemeral key
    REQUIRE(present(root, issuer, holder, ours->token, now).has_value());

    // The re-share, appended here to the Rust root token under the Rust re-share id.
    const auto held = store();
    REQUIRE(held.receive(holder.public_key(), root.public_key(), rust_root));
    REQUIRE(held.insert_issued(IssuedGrant{reshare_id, next.public_key(), {}, f.num("reshare_grant", "expires_ms")},
                               Definition{narrowing()}, &root_id, now));
    auto cut = held.renew(holder, reshare_id, next.public_key(), now);
    REQUIRE(cut.has_value());
    CHECK(cut->expires_ms == f.num("reshare_grant", "expires_ms"));
    const auto rust_cut = biscuit(rust_reshared), my_cut = biscuit(cut->token);
    REQUIRE(rust_cut.blocks.size() == 1);
    REQUIRE(my_cut.blocks.size() == 1);
    CHECK(my_cut.authority.block == rust_cut.authority.block);
    CHECK(my_cut.authority.next_key == rust_cut.authority.next_key);
    CHECK(my_cut.authority.signature == rust_cut.authority.signature);
    CHECK(rust_cut.authority.block == theirs.authority.block);
    CHECK(my_cut.blocks[0].block == rust_cut.blocks[0].block);
    CHECK(my_cut.blocks[0].version == rust_cut.blocks[0].version);
    CHECK_FALSE(rust_cut.blocks[0].external_signature.empty());
    CHECK(my_cut.blocks[0].external_signature == rust_cut.blocks[0].external_signature);
    CHECK(my_cut.blocks[0].next_key != rust_cut.blocks[0].next_key);
    CHECK(my_cut.proof != rust_cut.proof);
    REQUIRE(present(root, held, next, cut->token, now).has_value());
}
