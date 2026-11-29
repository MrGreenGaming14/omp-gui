#pragma once

// C++ wrapper over the biscuit-capi fork. Every failing call throws `Error`.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

struct LoaBscKeyPair;
struct LoaBscPublicKey;
struct LoaBscBiscuitBuilder;
struct LoaBscBlockBuilder;
struct LoaBscBiscuit;
struct LoaBscThirdPartyRequest;
struct LoaBscThirdPartyBlock;
struct LoaBscAuthorizerBuilder;
struct LoaBscAuthorizer;

namespace loa::biscuit_ffi {

// Mirrors `LoaBscStatus`.
enum class Status : int {
  ok,
  invalid_argument,
  internal,
  format,
  format_signature,
  format_unknown_public_key,
  append_on_sealed,
  already_sealed,
  no_matching_policy,
  unauthorized,
  invalid_block_rule,
  authorizer_not_empty,
  language,
  too_many_facts,
  too_many_iterations,
  timeout,
  unexpected_query_result,
  conversion,
  base64,
  execution,
};

struct FailedCheck {
  bool is_block = false;
  std::uint32_t block_id = 0;
  std::uint32_t check_id = 0;
  std::string rule;
};

struct Error {
  Status status = Status::internal;
  std::string message;
  // Set for `no_matching_policy` and `unauthorized`.
  std::vector<FailedCheck> checks;
};

// A Datalog term: string, integer or set (sets are kept in Biscuit order).
struct Term {
  std::variant<std::string, std::int64_t, std::vector<Term>> value;

  static Term string(std::string s) { return Term{std::move(s)}; }
  static Term integer(std::int64_t v) { return Term{v}; }
  static Term set(std::vector<Term> elements) { return Term{std::move(elements)}; }
  bool operator==(const Term&) const = default;
};

// `{name}` parameters for Datalog source.
using Params = std::map<std::string, Term>;

struct Fact {
  std::string name;
  std::vector<Term> terms;
  bool operator==(const Fact&) const = default;
};

namespace detail {
void destroy(LoaBscKeyPair*);
void destroy(LoaBscPublicKey*);
void destroy(LoaBscBiscuitBuilder*);
void destroy(LoaBscBlockBuilder*);
void destroy(LoaBscBiscuit*);
void destroy(LoaBscThirdPartyRequest*);
void destroy(LoaBscThirdPartyBlock*);
void destroy(LoaBscAuthorizerBuilder*);
void destroy(LoaBscAuthorizer*);
struct Free {
  template <class T>
  void operator()(T* p) const noexcept { destroy(p); }
};
// An owned FFI object; null raw pointers throw the FFI's last error.
template <class T>
struct Handle {
  std::unique_ptr<T, Free> handle;
  Handle() = default;
  explicit Handle(T* raw);
  const T* raw() const { return handle.get(); }
  T* raw() { return handle.get(); }
};
}  // namespace detail

class PublicKey : public detail::Handle<LoaBscPublicKey> {
 public:
  using Handle::Handle;
  static PublicKey from_bytes(std::span<const std::uint8_t> bytes);
  std::array<std::uint8_t, 32> bytes() const;
  bool operator==(const PublicKey& other) const { return bytes() == other.bytes(); }
};

// Ed25519 key pair, the same key Biscuit signs with.
class KeyPair : public detail::Handle<LoaBscKeyPair> {
 public:
  using Handle::Handle;
  // From the 32-byte secret seed.
  static KeyPair from_seed(std::span<const std::uint8_t> seed);
  PublicKey public_key() const;
  std::array<std::uint8_t, 64> sign(std::span<const std::uint8_t> data) const;
};

// Shared by the authority, attenuation and authorizer builders.
template <class Raw>
class Builder : public detail::Handle<Raw> {
 public:
  Builder();
  void fact(const Fact& fact);
  void code(std::string_view source, const Params& params = {});
};

class Biscuit;

// Attenuation block (signed by a third party via `ThirdPartyRequest`).
class BlockBuilder : public Builder<LoaBscBlockBuilder> {
 public:
  void context(std::string_view context);
};

// Authority block.
class BiscuitBuilder : public Builder<LoaBscBiscuitBuilder> {
 public:
  void context(std::string_view context);
  Biscuit build(const KeyPair& root) const;
};

using ThirdPartyBlock = detail::Handle<LoaBscThirdPartyBlock>;

class ThirdPartyRequest : public detail::Handle<LoaBscThirdPartyRequest> {
 public:
  using Handle::Handle;
  // Signs `block` with `signer`'s private key. Consumes the request.
  ThirdPartyBlock create_block(const KeyPair& signer, const BlockBuilder& block) &&;
};

class Biscuit : public detail::Handle<LoaBscBiscuit> {
 public:
  using Handle::Handle;
  // Parses and verifies every signature against `root`.
  static Biscuit from(std::span<const std::uint8_t> token, const PublicKey& root);
  std::vector<std::uint8_t> to_vec() const;
  std::size_t block_count() const;
  // Each block's context, authority first.
  std::vector<std::optional<std::string>> context() const;
  // Each block's third-party signer, authority first.
  std::vector<std::optional<PublicKey>> external_public_keys() const;
  ThirdPartyRequest third_party_request() const;
  Biscuit append_third_party(const PublicKey& signer, const ThirdPartyBlock& block) const;
};

// Authorizer run limits; defaults are biscuit-auth's.
struct Limits {
  std::uint64_t max_facts = 1000;
  std::uint64_t max_iterations = 100;
  std::chrono::microseconds max_time{1000};
};

class Authorizer : public detail::Handle<LoaBscAuthorizer> {
 public:
  using Handle::Handle;
  // Index of the matched allow policy.
  std::size_t authorize();
  // Facts produced by `rule`, e.g. `r($a) <- right($a)`.
  std::vector<Fact> query(std::string_view rule);
};

class AuthorizerBuilder : public Builder<LoaBscAuthorizerBuilder> {
 public:
  void set_limits(const Limits& limits);
  Authorizer build(const Biscuit& token) const;
};

}  // namespace loa::biscuit_ffi
