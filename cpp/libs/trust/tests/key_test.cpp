#include <doctest/doctest.h>

#include <filesystem>
#include <random>

#include "loa/trust/key.hpp"

using namespace loa::trust;
namespace fs = std::filesystem;

namespace {

NodeIdentity seeded(std::uint8_t b) { return NodeIdentity::from_secret_bytes(std::array<std::uint8_t, 32>{b}); }

struct Dir {
    fs::path path = fs::temp_directory_path() / ("loa-trust-" + std::to_string(std::random_device{}()));
    ~Dir() { fs::remove_all(path); }
};

std::string base32(const PublicKey& key) {
    std::string out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (const auto b : key.bytes) {
        acc = (acc << 8) | b;
        for (bits += 8; bits >= 5; bits -= 5) out += "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567"[(acc >> (bits - 5)) & 31];
    }
    return out + "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567"[(acc << (5 - bits)) & 31];
}

} // namespace

TEST_CASE("public key parsing") {
    const auto key = seeded(1).public_key();
    struct Case {
        const char* name;
        std::string text;
        bool ok;
    };
    std::string upper_hex = key.to_string();
    for (auto& c : upper_hex) c = static_cast<char>(std::toupper(c));
    const Case cases[] = {
        {"lower hex", key.to_string(), true},
        {"upper hex", upper_hex, true},
        {"base32", base32(key), true},
        {"short", "abcd", false},
        {"bad hex digit", std::string(63, '0') + "g", false},
        {"base32 bad char", std::string(52, '1'), false},
        {"not on the curve", "02" + std::string(62, '0'), false},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) { CHECK(PublicKey::parse(c.text).has_value() == c.ok); }
    }
    CHECK(PublicKey::from_hex(key.to_string()) == key);
}

TEST_CASE("signatures and proofs") {
    const auto alice = seeded(1), bob = seeded(2);
    const std::vector<std::uint8_t> msg{1, 2, 3}, token{9, 9};
    const auto sig = alice.sign(msg);
    CHECK(alice.public_key().verify(msg, sig));
    CHECK_FALSE(bob.public_key().verify(msg, sig));
    CHECK_FALSE(PublicKey{}.verify(msg, sig)); // small-order key refused

    const auto challenge = *Challenge::random();
    const auto proof = prove(alice, challenge, token);
    CHECK(proof_valid(alice.public_key(), challenge, token, proof));
    CHECK_FALSE(proof_valid(bob.public_key(), challenge, token, proof));
    CHECK_FALSE(proof_valid(alice.public_key(), *Challenge::random(), token, proof));
}

TEST_CASE("key persistence") {
    Dir dir;
    const auto primary = KeyStore::file(dir.path / "keychain");
    const auto fallback = KeyStore::file(dir.path / "node.key");

    SUBCASE("created once, then loaded") {
        const auto first = primary.load_or_create();
        REQUIRE(first);
        CHECK(primary.load_or_create()->public_key() == first->public_key());
        CHECK(primary.remove());
        CHECK(primary.remove()); // removing nothing succeeds
        CHECK(primary.load_or_create()->public_key() != first->public_key());
    }
    SUBCASE("a key left in the fallback moves to the primary") {
        const auto old = seeded(7);
        REQUIRE(fallback.store(old.secret_bytes()));
        const auto loaded = load_identity(primary, fallback);
        REQUIRE(loaded);
        CHECK(loaded->first.public_key() == old.public_key());
        CHECK(std::holds_alternative<key_source::Keychain>(loaded->second));
        CHECK_FALSE(fs::exists(dir.path / "node.key"));
        CHECK(primary.load_or_create()->public_key() == old.public_key());
    }
    SUBCASE("a wrong-length secret is corrupt") {
        REQUIRE(primary.store(std::vector<std::uint8_t>(5, 1)));
        const auto loaded = primary.load_or_create();
        REQUIRE_FALSE(loaded);
        CHECK(loaded.error().code == loa::Errc::corrupt);
    }
}
