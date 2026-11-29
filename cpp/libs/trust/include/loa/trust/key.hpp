#pragma once

// The node's ed25519 identity, its public key, the holder proof, and where the secret seed is kept.

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/runtime/error.hpp"

namespace loa::bus {
struct NodeKey;
}

namespace loa::trust {

using loa::Result;

// Length of the secret seed, which is all that is stored.
inline constexpr std::size_t SECRET_KEY_LENGTH = 32;

struct PublicKey {
    std::array<std::uint8_t, 32> bytes{};

    [[nodiscard]] const std::array<std::uint8_t, 32>& as_bytes() const noexcept { return bytes; }
    // 64 hex characters (either case), as stored; no curve check.
    [[nodiscard]] static Result<PublicKey> from_hex(std::string_view text);
    // 64 hex or 52 base32 characters, checked to be a curve point.
    [[nodiscard]] static Result<PublicKey> parse(std::string_view text);
    // Strict verification: small-order keys and signature points are refused.
    [[nodiscard]] bool verify(std::span<const std::uint8_t> message, std::span<const std::uint8_t, 64> signature) const;
    // 64 lowercase hex.
    [[nodiscard]] std::string to_string() const;

    friend bool operator==(const PublicKey&, const PublicKey&) = default;
    friend auto operator<=>(const PublicKey&, const PublicKey&) = default;
};

// The same 32 bytes as the session bus key.
[[nodiscard]] PublicKey from_bus(const bus::NodeKey& key);
[[nodiscard]] bus::NodeKey to_bus(const PublicKey& key);

using Signature = std::array<std::uint8_t, 64>;

class NodeIdentity {
  public:
    // A fresh key from the OS random source, stored nowhere.
    [[nodiscard]] static Result<NodeIdentity> generate();
    [[nodiscard]] static NodeIdentity from_secret_bytes(std::span<const std::uint8_t, SECRET_KEY_LENGTH> seed);

    NodeIdentity(const NodeIdentity&) = default;
    NodeIdentity& operator=(const NodeIdentity&) = default;
    ~NodeIdentity();

    [[nodiscard]] const std::array<std::uint8_t, SECRET_KEY_LENGTH>& secret_bytes() const noexcept { return seed_; }
    [[nodiscard]] const PublicKey& public_key() const noexcept { return public_; }
    // Pure Ed25519 (RFC 8032).
    [[nodiscard]] Signature sign(std::span<const std::uint8_t> message) const;

  private:
    NodeIdentity() = default;
    std::array<std::uint8_t, SECRET_KEY_LENGTH> seed_{};
    PublicKey public_;
};

// Where the loaded node key lives.
namespace key_source {
struct Keychain { friend bool operator==(const Keychain&, const Keychain&) = default; };
// The key file, because the keychain could not be used.
struct File { std::filesystem::path path; std::string keychain_error; friend bool operator==(const File&, const File&) = default; };
// Memory only: neither store works, or the key was handed in.
struct Memory { std::string reason; friend bool operator==(const Memory&, const Memory&) = default; };
} // namespace key_source
using KeySource = std::variant<key_source::Keychain, key_source::File, key_source::Memory>;

// Storage for the node's seed: the OS credential store (macOS Keychain, Windows Credential Manager,
// Linux Secret Service) or an owner-only file. Never logs the secret.
class KeyStore {
  public:
    [[nodiscard]] static KeyStore os_keychain() { return KeyStore({}); }
    [[nodiscard]] static KeyStore file(std::filesystem::path path) { return KeyStore(std::move(path)); }

    // The stored secret, none before the first store. `Errc::unsupported` when the OS store can't be used at all.
    [[nodiscard]] Result<std::optional<std::vector<std::uint8_t>>> load() const;
    [[nodiscard]] Result<> store(std::span<const std::uint8_t> secret) const;
    // Removing nothing succeeds.
    [[nodiscard]] Result<> remove() const;
    // The stored identity, or a fresh one that is stored first. A wrong-length secret is `Errc::corrupt`.
    [[nodiscard]] Result<NodeIdentity> load_or_create() const;
    // Empty for the OS keychain.
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    explicit KeyStore(std::filesystem::path path) : path_(std::move(path)) {}
    std::filesystem::path path_;
};

// `primary`, else `fallback` once `primary` is unsupported; a key left in `fallback` moves into `primary`.
[[nodiscard]] Result<std::pair<NodeIdentity, KeySource>> load_identity(const KeyStore& primary, const KeyStore& fallback);
// The app's node key: the OS keychain, else `<data_dir>/node.key`.
[[nodiscard]] Result<std::pair<NodeIdentity, KeySource>> load_app_identity(const std::filesystem::path& data_dir);

// A fresh nonce per connection the holder signs, so proofs can't be replayed.
struct Challenge { std::array<std::uint8_t, 32> bytes{}; [[nodiscard]] static Result<Challenge> random(); friend bool operator==(const Challenge&, const Challenge&) = default; };

// The holder's signature over a challenge and the token it presents.
struct Proof { Signature bytes{}; friend bool operator==(const Proof&, const Proof&) = default; };

[[nodiscard]] Proof prove(const NodeIdentity& holder, const Challenge& challenge, std::span<const std::uint8_t> token);
[[nodiscard]] bool proof_valid(const PublicKey& holder, const Challenge& challenge, std::span<const std::uint8_t> token,
                               const Proof& proof);

} // namespace loa::trust
