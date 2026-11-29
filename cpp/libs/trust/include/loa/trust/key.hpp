#pragma once

// The node keypair, its public key and the holder proof.

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "loa/trust/error.hpp"

namespace loa::bus {
struct NodeKey;
}

namespace loa::trust {

class KeyStore;

struct PublicKey {
    std::array<std::uint8_t, 32> bytes{};

    [[nodiscard]] const std::array<std::uint8_t, 32>& as_bytes() const noexcept { return bytes; }

    // The key from 64 hex characters (either case), as stored; no curve check.
    [[nodiscard]] static Result<PublicKey> from_hex(std::string_view text);
    // 64 hex or 52 base32 characters, checked to be a curve point.
    [[nodiscard]] static Result<PublicKey> parse(std::string_view text);

    [[nodiscard]] bool verify(std::span<const std::uint8_t> message, std::span<const std::uint8_t, 64> signature) const;

    // 64 lowercase hex (Rust `Display`).
    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] std::string debug() const { return "PublicKey(" + to_string() + ")"; }

    friend bool operator==(const PublicKey&, const PublicKey&) = default;
    friend auto operator<=>(const PublicKey&, const PublicKey&) = default;
};

// The same 32 bytes as the session bus key.
[[nodiscard]] PublicKey from_bus(const bus::NodeKey& key);
[[nodiscard]] bus::NodeKey to_bus(const PublicKey& key);

using Signature = std::array<std::uint8_t, 64>;

class NodeIdentity {
  public:
    [[nodiscard]] static Result<NodeIdentity> load_or_create(const KeyStore& store);
    // A fresh key from the OS random source, stored nowhere.
    [[nodiscard]] static Result<NodeIdentity> generate();
    [[nodiscard]] static NodeIdentity from_secret_bytes(std::span<const std::uint8_t, SECRET_KEY_LENGTH> seed);

    NodeIdentity(const NodeIdentity&) = default;
    NodeIdentity& operator=(const NodeIdentity&) = default;
    ~NodeIdentity();

    [[nodiscard]] const std::array<std::uint8_t, SECRET_KEY_LENGTH>& secret_bytes() const noexcept { return seed_; }
    [[nodiscard]] const PublicKey& public_key() const noexcept { return public_; }
    // Signs `message` (pure Ed25519, RFC 8032).
    [[nodiscard]] Signature sign(std::span<const std::uint8_t> message) const;
    // Never shows the secret.
    [[nodiscard]] std::string debug() const { return "NodeIdentity(" + public_.to_string() + ")"; }

  private:
    NodeIdentity() = default;

    std::array<std::uint8_t, SECRET_KEY_LENGTH> seed_{};
    PublicKey public_;
};

// The seed in `secret`, or `wrong_length`.
[[nodiscard]] Result<std::array<std::uint8_t, SECRET_KEY_LENGTH>> seed_of(std::span<const std::uint8_t> secret);

// A fresh nonce per connection the holder signs, so proofs can't be replayed.
struct Challenge {
    std::array<std::uint8_t, 32> bytes{};

    [[nodiscard]] static Result<Challenge> random();

    friend bool operator==(const Challenge&, const Challenge&) = default;
};

// The holder's signature over a challenge and the token it presents.
struct Proof {
    Signature bytes{};

    friend bool operator==(const Proof&, const Proof&) = default;
};

[[nodiscard]] Proof prove(const NodeIdentity& holder, const Challenge& challenge, std::span<const std::uint8_t> token);
[[nodiscard]] bool proof_valid(const PublicKey& holder, const Challenge& challenge, std::span<const std::uint8_t> token,
                               const Proof& proof);

} // namespace loa::trust
