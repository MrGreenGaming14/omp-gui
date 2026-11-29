#include "loa/biscuit_ffi/biscuit.hpp"

#include "loa/biscuit_ffi/loa_biscuit.h"

#include <algorithm>

namespace loa::biscuit_ffi {

namespace detail {
void destroy(LoaBscKeyPair* p) { loa_bsc_key_pair_free(p); }
void destroy(LoaBscPublicKey* p) { loa_bsc_public_key_free(p); }
void destroy(LoaBscBiscuitBuilder* p) { loa_bsc_biscuit_builder_free(p); }
void destroy(LoaBscBlockBuilder* p) { loa_bsc_block_builder_free(p); }
void destroy(LoaBscBiscuit* p) { loa_bsc_biscuit_free(p); }
void destroy(LoaBscThirdPartyRequest* p) { loa_bsc_third_party_request_free(p); }
void destroy(LoaBscThirdPartyBlock* p) { loa_bsc_third_party_block_free(p); }
void destroy(LoaBscAuthorizerBuilder* p) { loa_bsc_authorizer_builder_free(p); }
void destroy(LoaBscAuthorizer* p) { loa_bsc_authorizer_free(p); }
}  // namespace detail

namespace {

struct CFree {
  void operator()(LoaBscTerm* p) const noexcept { loa_bsc_term_free(p); }
  void operator()(LoaBscParams* p) const noexcept { loa_bsc_params_free(p); }
  void operator()(LoaBscFacts* p) const noexcept { loa_bsc_facts_free(p); }
};
using TermHandle = std::unique_ptr<LoaBscTerm, CFree>;

Error last_error() {
  Error e{static_cast<Status>(loa_bsc_error_status()), loa_bsc_error_message(), {}};
  for (std::size_t i = 0, n = loa_bsc_error_failed_check_count(); i < n; ++i) {
    FailedCheck c;
    const char* rule = nullptr;
    if (!loa_bsc_error_failed_check(i, &c.is_block, &c.block_id, &c.check_id, &rule)) continue;
    c.rule = rule ? rule : "";
    e.checks.push_back(std::move(c));
  }
  return e;
}

void check(LoaBscStatus s) {
  if (s != LOA_BSC_OK) throw last_error();
}

template <class T>
T* require(T* p) {
  if (!p) throw last_error();
  return p;
}

struct Bytes {
  LoaBscBytes b{nullptr, 0};
  Bytes() = default;
  Bytes(const Bytes&) = delete;
  ~Bytes() { loa_bsc_bytes_free(b); }
  std::span<const std::uint8_t> view() const { return {b.data, b.len}; }
};

TermHandle to_ffi(const Term& t) {
  if (auto* s = std::get_if<std::string>(&t.value)) return TermHandle(require(loa_bsc_term_string(s->c_str())));
  if (auto* i = std::get_if<std::int64_t>(&t.value)) return TermHandle(require(loa_bsc_term_int(*i)));
  TermHandle set(require(loa_bsc_term_set()));
  for (const Term& element : std::get<std::vector<Term>>(t.value)) loa_bsc_term_set_insert(set.get(), to_ffi(element).get());
  return set;
}

std::optional<Term> from_ffi(const LoaBscTerm* t) {
  switch (loa_bsc_term_kind(t)) {
    case LOA_BSC_TERM_STRING: {
      const char* data = nullptr;
      std::size_t len = 0;
      loa_bsc_term_as_string(t, &data, &len);
      return Term::string(std::string(data, len));
    }
    case LOA_BSC_TERM_INTEGER: {
      std::int64_t v = 0;
      loa_bsc_term_as_int(t, &v);
      return Term::integer(v);
    }
    case LOA_BSC_TERM_SET: {
      std::vector<Term> elements;
      for (std::size_t i = 0, n = loa_bsc_term_set_len(t); i < n; ++i) {
        TermHandle e(loa_bsc_term_set_at(t, i));
        if (auto v = from_ffi(e.get())) elements.push_back(std::move(*v));
      }
      return Term::set(std::move(elements));
    }
    case LOA_BSC_TERM_OTHER: break;
  }
  return std::nullopt;
}

template <class B, class F>
void add_fact(B* builder, F add, const Fact& fact) {
  std::vector<TermHandle> owned;
  std::vector<const LoaBscTerm*> terms;
  for (const Term& t : fact.terms) terms.push_back(owned.emplace_back(to_ffi(t)).get());
  check(add(builder, fact.name.c_str(), terms.data(), terms.size()));
}

template <class B, class F>
void add_code(B* builder, F code, std::string_view source, const Params& params) {
  std::unique_ptr<LoaBscParams, CFree> p;
  if (!params.empty()) p.reset(require(loa_bsc_params_new()));
  for (const auto& [name, term] : params) loa_bsc_params_insert(p.get(), name.c_str(), to_ffi(term).get());
  check(code(builder, std::string(source).c_str(), p.get()));
}

template <class Raw>
struct Ops;
template <>
struct Ops<LoaBscBlockBuilder> {
  static constexpr auto make = loa_bsc_block_builder_new;
  static constexpr auto fact = loa_bsc_block_builder_fact;
  static constexpr auto code = loa_bsc_block_builder_code;
};
template <>
struct Ops<LoaBscBiscuitBuilder> {
  static constexpr auto make = loa_bsc_biscuit_builder_new;
  static constexpr auto fact = loa_bsc_biscuit_builder_fact;
  static constexpr auto code = loa_bsc_biscuit_builder_code;
};
template <>
struct Ops<LoaBscAuthorizerBuilder> {
  static constexpr auto make = loa_bsc_authorizer_builder_new;
  static constexpr auto fact = loa_bsc_authorizer_builder_fact;
  static constexpr auto code = loa_bsc_authorizer_builder_code;
};

}  // namespace

template <class T>
detail::Handle<T>::Handle(T* raw) : handle(require(raw)) {}

template struct detail::Handle<LoaBscKeyPair>;
template struct detail::Handle<LoaBscPublicKey>;
template struct detail::Handle<LoaBscBiscuitBuilder>;
template struct detail::Handle<LoaBscBlockBuilder>;
template struct detail::Handle<LoaBscBiscuit>;
template struct detail::Handle<LoaBscThirdPartyRequest>;
template struct detail::Handle<LoaBscThirdPartyBlock>;
template struct detail::Handle<LoaBscAuthorizerBuilder>;
template struct detail::Handle<LoaBscAuthorizer>;

template <class Raw>
Builder<Raw>::Builder() : detail::Handle<Raw>(Ops<Raw>::make()) {}
template <class Raw>
void Builder<Raw>::fact(const Fact& f) {
  add_fact(this->raw(), Ops<Raw>::fact, f);
}
template <class Raw>
void Builder<Raw>::code(std::string_view source, const Params& params) {
  add_code(this->raw(), Ops<Raw>::code, source, params);
}

template class Builder<LoaBscBlockBuilder>;
template class Builder<LoaBscBiscuitBuilder>;
template class Builder<LoaBscAuthorizerBuilder>;

PublicKey PublicKey::from_bytes(std::span<const std::uint8_t> bytes) {
  return PublicKey(loa_bsc_public_key_from_bytes(bytes.data(), bytes.size()));
}

std::array<std::uint8_t, 32> PublicKey::bytes() const {
  std::array<std::uint8_t, 32> out{};
  loa_bsc_public_key_bytes(raw(), out.data());
  return out;
}

KeyPair KeyPair::from_seed(std::span<const std::uint8_t> seed) {
  return KeyPair(loa_bsc_key_pair_from_seed(seed.data(), seed.size()));
}

PublicKey KeyPair::public_key() const { return PublicKey(loa_bsc_key_pair_public(raw())); }

std::array<std::uint8_t, 64> KeyPair::sign(std::span<const std::uint8_t> data) const {
  Bytes sig;
  check(loa_bsc_key_pair_sign(raw(), data.data(), data.size(), &sig.b));
  std::array<std::uint8_t, 64> out{};
  if (sig.view().size() != out.size()) throw Error{Status::internal, "unexpected signature size", {}};
  std::ranges::copy(sig.view(), out.begin());
  return out;
}

void BlockBuilder::context(std::string_view context) {
  check(loa_bsc_block_builder_context(raw(), std::string(context).c_str()));
}

void BiscuitBuilder::context(std::string_view context) {
  check(loa_bsc_biscuit_builder_context(raw(), std::string(context).c_str()));
}

Biscuit BiscuitBuilder::build(const KeyPair& root) const {
  return Biscuit(loa_bsc_biscuit_builder_build(raw(), root.raw()));
}

Biscuit Biscuit::from(std::span<const std::uint8_t> token, const PublicKey& root) {
  return Biscuit(loa_bsc_biscuit_from(token.data(), token.size(), root.raw()));
}

std::vector<std::uint8_t> Biscuit::to_vec() const {
  Bytes out;
  check(loa_bsc_biscuit_to_vec(raw(), &out.b));
  return {out.view().begin(), out.view().end()};
}

std::size_t Biscuit::block_count() const { return loa_bsc_biscuit_block_count(raw()); }

std::vector<std::optional<std::string>> Biscuit::context() const {
  std::vector<std::optional<std::string>> out(block_count());
  for (std::size_t i = 0; i < out.size(); ++i) {
    Bytes ctx;
    if (loa_bsc_biscuit_block_context(raw(), i, &ctx.b) == LOA_BSC_OK && ctx.b.data)
      out[i].emplace(ctx.view().begin(), ctx.view().end());
  }
  return out;
}

std::vector<std::optional<PublicKey>> Biscuit::external_public_keys() const {
  std::vector<std::optional<PublicKey>> out(block_count());
  for (std::size_t i = 0; i < out.size(); ++i)
    if (LoaBscPublicKey* k = loa_bsc_biscuit_block_external_key(raw(), i)) out[i].emplace(k);
  return out;
}

ThirdPartyRequest Biscuit::third_party_request() const {
  return ThirdPartyRequest(loa_bsc_biscuit_third_party_request(raw()));
}

Biscuit Biscuit::append_third_party(const PublicKey& signer, const ThirdPartyBlock& block) const {
  return Biscuit(loa_bsc_biscuit_append_third_party(raw(), signer.raw(), block.raw()));
}

ThirdPartyBlock ThirdPartyRequest::create_block(const KeyPair& signer, const BlockBuilder& block) && {
  return ThirdPartyBlock(loa_bsc_third_party_request_create_block(handle.release(), signer.raw(), block.raw()));
}

void AuthorizerBuilder::set_limits(const Limits& limits) {
  check(loa_bsc_authorizer_builder_set_limits(raw(), limits.max_facts, limits.max_iterations,
                                              static_cast<std::uint64_t>(limits.max_time.count())));
}

Authorizer AuthorizerBuilder::build(const Biscuit& token) const {
  return Authorizer(loa_bsc_authorizer_builder_build(raw(), token.raw()));
}

std::size_t Authorizer::authorize() {
  std::size_t policy = 0;
  check(loa_bsc_authorizer_authorize(raw(), &policy));
  return policy;
}

std::vector<Fact> Authorizer::query(std::string_view rule) {
  std::unique_ptr<LoaBscFacts, CFree> facts(require(loa_bsc_authorizer_query(raw(), std::string(rule).c_str())));
  std::vector<Fact> out(loa_bsc_facts_len(facts.get()));
  for (std::size_t i = 0; i < out.size(); ++i) {
    Fact& f = out[i];
    const char* name = nullptr;
    std::size_t len = 0;
    if (loa_bsc_facts_name(facts.get(), i, &name, &len)) f.name.assign(name, len);
    for (std::size_t j = 0, terms = loa_bsc_facts_term_count(facts.get(), i); j < terms; ++j) {
      auto t = from_ffi(loa_bsc_facts_term(facts.get(), i, j));
      if (!t) throw Error{Status::conversion, "unsupported term type in fact " + f.name, {}};
      f.terms.push_back(std::move(*t));
    }
  }
  return out;
}

}  // namespace loa::biscuit_ffi
