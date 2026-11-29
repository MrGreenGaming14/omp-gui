#include "loa/trust/token.hpp"

#include <algorithm>
#include <format>
#include <limits>

#include "chain.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/text.hpp"

namespace loa::trust {

namespace bsc = loa::biscuit_ffi;
namespace json = loa::runtime::json;

namespace {

// The authority and re-share blocks' expiry check; `{expires}` is a parameter.
constexpr std::string_view EXPIRY_CHECK = "check if time_ms($t), $t < {expires};";

bsc::Term str(std::string_view s) { return bsc::Term::string(std::string(s)); }

std::vector<bsc::Term> right_values(const Resource& resource) {
    struct Visit {
        std::vector<bsc::Term> operator()(const resource::Session& r) const { return {str(r.id)}; }
        std::vector<bsc::Term> operator()(const resource::Prompt& r) const {
            return {str(r.session), bsc::Term::integer(static_cast<std::int64_t>(r.turn.value))};
        }
        std::vector<bsc::Term> operator()(const resource::Project& r) const { return {str(r.id)}; }
        std::vector<bsc::Term> operator()(const resource::FutureSessions& r) const { return {bsc::Term::integer(r.after_ms)}; }
        std::vector<bsc::Term> operator()(const resource::Ssh& r) const { return {str(r.host)}; }
        std::vector<bsc::Term> operator()(const resource::Surface& r) const { return {str(r.uri)}; }
        std::vector<bsc::Term> operator()(const resource::Sandbox&) const { return {str(SANDBOX)}; }
        std::vector<bsc::Term> operator()(const resource::Folder& r) const { return {str(r.path)}; }
    };
    return std::visit(Visit{}, resource);
}

// The resource of kind `index` from a right's values.
std::optional<Resource> build_resource(std::size_t index, std::span<const bsc::Term> v) {
    const auto* s = v.size() > 0 ? std::get_if<std::string>(&v[0].value) : nullptr;
    const auto* n = v.size() > 0 ? std::get_if<std::int64_t>(&v[0].value) : nullptr;
    const auto* turn = v.size() > 1 ? std::get_if<std::int64_t>(&v[1].value) : nullptr;
    switch (index) {
        case 0: if (s) return resource::Session{*s}; break;
        case 1: if (s && turn && *turn >= 0) return resource::Prompt{*s, core::NodeId{static_cast<std::uint64_t>(*turn)}}; break;
        case 2: if (s) return resource::Project{*s}; break;
        case 3: if (n) return resource::FutureSessions{*n}; break;
        case 4: if (s) return resource::Ssh{*s}; break;
        case 5: if (s) return resource::Surface{*s}; break;
        case 6: return resource::Sandbox{};
        case 7: if (s) return resource::Folder{*s}; break;
        default: break;
    }
    return std::nullopt;
}

std::string term_text(const bsc::Term& term) {
    struct Visit {
        std::string operator()(const std::string& s) const { return "\"" + s + "\""; }
        std::string operator()(std::int64_t n) const { return std::to_string(n); }
        std::string operator()(const std::vector<bsc::Term>& set) const {
            std::string out = "{";
            for (std::size_t i = 0; i < set.size(); ++i) out += (i ? ", " : "") + term_text(set[i]);
            return out + "}";
        }
    };
    return std::visit(Visit{}, term.value);
}

std::string fact_text(const bsc::Fact& fact) {
    std::string out = fact.name + "(";
    for (std::size_t i = 0; i < fact.terms.size(); ++i) out += (i ? ", " : "") + term_text(fact.terms[i]);
    return out + ")";
}

bsc::Params expiry_param(std::int64_t expires_ms) { return {{"expires", bsc::Term::integer(expires_ms)}}; }

std::string context_json(const GrantId& grant, const PublicKey& holder, std::int64_t expires_ms, bool reshare) {
    return json::dump(json::Object{{"g", grant.value}, {"h", holder.to_string()}, {"e", expires_ms}, {"r", reshare}});
}

// A block's context: the link it adds, minus its issuer.
std::optional<Link> parse_context(const std::optional<std::string>& text) {
    if (!text) return std::nullopt;
    auto value = json::parse(*text);
    if (!value || !value->is_object()) return std::nullopt;
    const auto* g = value->find("g");
    const auto* h = value->find("h");
    const auto* e = value->find("e");
    const auto* r = value->find("r");
    if (!g || !g->as_string() || !h || !h->as_string() || !e || !e->as_i64() || !r || !r->as_bool()) return std::nullopt;
    auto holder = PublicKey::from_hex(*h->as_string());
    if (!holder) return std::nullopt;
    return Link{GrantId{*g->as_string()}, *holder, {}, *e->as_i64(), *r->as_bool()};
}

std::pair<std::string, bsc::Params> narrowing_check(std::span<const Scope> scopes) {
    bsc::Params params;
    std::string any;
    for (std::size_t i = 0; i < scopes.size(); ++i) {
        const auto& scope = scopes[i];
        std::vector<bsc::Term> actions;
        for (const auto action : scope.actions) actions.push_back(str(as_str(action)));
        params.insert_or_assign(std::format("a{}", i), bsc::Term::set(std::move(actions)));
        auto values = right_values(scope.resource);
        for (std::size_t j = 0; j < values.size(); ++j) params.insert_or_assign(std::format("v{}x{}", i, j), std::move(values[j]));
        const auto body = kind_of(scope.resource).covers_with([i](std::size_t j) { return std::format("{{v{}x{}}}", i, j); });
        any += std::format("{}action($a), {}, {{a{}}}.contains($a)", i ? " or " : "", body, i);
    }
    return {std::format("check if {};", scopes.empty() ? "false" : any), std::move(params)};
}

} // namespace

GrantId GrantId::random() { return GrantId{loa::runtime::text::random_hex(16)}; }

std::string Denied::to_string() const {
    switch (kind) {
        case Kind::bad_token: return "the token doesn't parse or isn't signed by this node: " + message;
        case Kind::broken_chain: return std::format("block {} isn't signed by the holder before it", block);
        case Kind::reshare_forbidden: return std::format("block {} re-shares a grant that may not be re-shared", block);
        case Kind::not_holder:
            return std::format("the token was issued to {}, not to {}", holder.to_string(), requester.to_string());
        case Kind::bad_proof: return "the holder's proof doesn't match the challenge";
        case Kind::revoked: return std::format("grant {} is revoked", grant.value);
        case Kind::expired: return std::format("the token expired at {}", expired_ms);
        case Kind::not_granted: return std::format("the grant has no `{}` right on this {}", as_str(action), resource);
        case Kind::narrowed: return std::format("re-share {} narrowed `{}` on this {} away", block, as_str(action), resource);
        case Kind::engine: return "authorization failed: " + message;
    }
    return message;
}

namespace detail {

std::int64_t Chain::expires_ms() const {
    if (links.empty()) return std::numeric_limits<std::int64_t>::min();
    return std::ranges::min(links, {}, &Link::expires_ms).expires_ms;
}

std::expected<Chain, Denied> Chain::parse(std::span<const std::uint8_t> token, const PublicKey& root) {
    std::optional<bsc::Biscuit> biscuit;
    try {
        biscuit.emplace(bsc::Biscuit::from(token, bsc::PublicKey::from_bytes(root.as_bytes())));
    } catch (const bsc::Error& e) {
        return std::unexpected(Denied{.kind = Denied::Kind::bad_token, .message = e.message});
    }
    const auto contexts = biscuit->context();
    const auto signers = biscuit->external_public_keys();
    std::vector<Link> links;
    for (std::size_t block = 0; block < std::min(contexts.size(), signers.size()); ++block) {
        const Denied broken{.kind = Denied::Kind::broken_chain, .block = block};
        auto link = parse_context(contexts[block]);
        if (!link) return std::unexpected(broken);
        link->issuer = root;
        if (!links.empty()) {
            if (!signers[block] || PublicKey{signers[block]->bytes()} != links.back().holder) return std::unexpected(broken);
            if (!links.back().reshare) return std::unexpected(Denied{.kind = Denied::Kind::reshare_forbidden, .block = block});
            link->issuer = links.back().holder;
        }
        links.push_back(std::move(*link));
    }
    if (links.empty()) return std::unexpected(Denied{.kind = Denied::Kind::broken_chain});
    return Chain{std::move(*biscuit), std::move(links)};
}

std::vector<std::uint8_t> mint(const NodeIdentity& issuer, const GrantId& grant, const PublicKey& holder,
                               std::span<const Scope> scopes, std::int64_t expires_ms, bool reshare) {
    bsc::BiscuitBuilder builder;
    for (const auto& scope : scopes) {
        for (const auto action : scope.actions) {
            bsc::Fact fact{std::string(kind_of(scope.resource).right), right_values(scope.resource)};
            fact.terms.push_back(str(as_str(action)));
            builder.fact(fact);
        }
    }
    builder.code(EXPIRY_CHECK, expiry_param(expires_ms));
    builder.context(context_json(grant, holder, expires_ms, reshare));
    return builder.build(bsc::KeyPair::from_seed(issuer.secret_bytes())).to_vec();
}

std::vector<std::uint8_t> attenuate(const Chain& parent, const NodeIdentity& holder, const GrantId& grant,
                                    const PublicKey& new_holder, std::optional<std::span<const Scope>> scopes,
                                    std::int64_t expires_ms, bool reshare) {
    bsc::BlockBuilder block;
    block.code(EXPIRY_CHECK, expiry_param(expires_ms));
    if (scopes) {
        auto [source, params] = narrowing_check(*scopes);
        block.code(source, params);
    }
    block.context(context_json(grant, new_holder, expires_ms, reshare));
    const auto pair = bsc::KeyPair::from_seed(holder.secret_bytes());
    auto signed_block = parent.biscuit.third_party_request().create_block(pair, block);
    return parent.biscuit.append_third_party(pair.public_key(), signed_block).to_vec();
}

} // namespace detail

Result<std::vector<Scope>> token_scopes(std::span<const std::uint8_t> token, const PublicKey& root) {
    return detail::guard([&] {
        auto biscuit = bsc::Biscuit::from(token, bsc::PublicKey::from_bytes(root.as_bytes()));
        auto authorizer = bsc::AuthorizerBuilder().build(biscuit);
        std::vector<Scope> scopes;
        for (std::size_t index = 0; index < KINDS.size(); ++index) {
            const auto& kind = KINDS[index];
            const auto vars = kind.vars();
            for (const auto& right : authorizer.query(std::format("r({}$a) <- {}({}$a)", vars, kind.right, vars))) {
                const auto* action_text = right.terms.empty() ? nullptr : std::get_if<std::string>(&right.terms.back().value);
                const auto action = action_text ? parse_action(*action_text) : std::nullopt;
                auto resource = action ? build_resource(index, std::span(right.terms).first(right.terms.size() - 1))
                                       : std::nullopt;
                if (!resource) detail::fail(detail::K::malformed, std::format("bad {} right {}", kind.name, fact_text(right)));
                const auto found = std::ranges::find(scopes, *resource, &Scope::resource);
                if (found != scopes.end()) found->actions.insert(*action);
                else scopes.push_back(Scope{std::move(*resource), ActionSet{*action}});
            }
        }
        return scopes;
    });
}

const std::string& rules() {
    static const std::string text = [] {
        std::string out;
        for (const auto& kind : KINDS) {
            const auto covers = kind.covers_with([](std::size_t i) { return std::format("$v{}", i); });
            out += std::format("granted($a) <- {}({}$a), {};\n", kind.right, kind.vars(), covers);
        }
        return out + "allow if action($a), granted($a);";
    }();
    return text;
}

std::expected<VerifiedGrant, Denied> Verifier::verify(Presented presented, const PublicKey& requester,
                                                      const Challenge& challenge, std::int64_t now_ms) const {
    auto chain = detail::Chain::parse(presented.token, root_);
    if (!chain) return std::unexpected(std::move(chain.error()));
    const auto holder = chain->last().holder;
    if (holder != requester) return std::unexpected(Denied{.kind = Denied::Kind::not_holder, .holder = holder, .requester = requester});
    if (presented.proof == nullptr || !proof_valid(requester, challenge, presented.token, *presented.proof))
        return std::unexpected(Denied{.kind = Denied::Kind::bad_proof});
    for (const auto& link : chain->links)
        if (revocations_->is_revoked(link.grant)) return std::unexpected(Denied{.kind = Denied::Kind::revoked, .grant = link.grant});
    VerifiedGrant grant(std::make_shared<const detail::Chain>(std::move(*chain)));
    if (now_ms >= grant.expires_ms()) return std::unexpected(Denied{.kind = Denied::Kind::expired, .expired_ms = grant.expires_ms()});
    return grant;
}

const std::vector<Link>& VerifiedGrant::chain() const noexcept { return chain_->links; }

std::int64_t VerifiedGrant::expires_ms() const noexcept { return chain_->expires_ms(); }

namespace {

std::string_view resource_name(const Target& target) {
    if (const auto* s = std::get_if<target::Session>(&target)) return s->turn ? "prompt" : "session";
    constexpr std::string_view names[] = {"", "ssh host", "surface", "sandbox", "folder"};
    return names[target.index()];
}

// The request's facts; none when no right can cover it.
std::optional<std::vector<bsc::Fact>> request_facts(const Request& request, std::int64_t now_ms) {
    std::vector<bsc::Fact> facts{{"action", {str(as_str(request.action))}}, {"time_ms", {bsc::Term::integer(now_ms)}}};
    if (const auto* s = std::get_if<target::Session>(&request.target)) {
        facts.push_back({"session", {str(s->session->id)}});
        facts.push_back({"created", {bsc::Term::integer(s->session->created_ms)}});
        if (s->session->project) facts.push_back({"project", {str(*s->session->project)}});
        if (s->turn) {
            if (s->turn->value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
            facts.push_back({"turn", {bsc::Term::integer(static_cast<std::int64_t>(s->turn->value))}});
        }
    } else if (const auto* h = std::get_if<target::Ssh>(&request.target)) {
        facts.push_back({"ssh_host", {str(h->host)}});
    } else if (const auto* u = std::get_if<target::Surface>(&request.target)) {
        facts.push_back({"surface", {str(u->uri)}});
    } else if (std::holds_alternative<target::Sandbox>(request.target)) {
        facts.push_back({"sandbox", {str(SANDBOX)}});
    } else {
        const auto ancestors = folder_ancestors(std::get<target::Folder>(request.target).path);
        if (!ancestors) return std::nullopt;
        for (const auto& folder : *ancestors) facts.push_back({"folder", {str(folder)}});
    }
    return facts;
}

} // namespace

std::expected<void, Denied> VerifiedGrant::authorize(const Request& request, std::int64_t now_ms) const {
    const Denied expired{.kind = Denied::Kind::expired, .expired_ms = expires_ms()};
    if (now_ms >= expires_ms()) return std::unexpected(expired);
    const auto resource = resource_name(request.target);
    const Denied not_granted{.kind = Denied::Kind::not_granted, .action = request.action, .resource = resource};
    const auto facts = request_facts(request, now_ms);
    if (!facts) return std::unexpected(not_granted);
    bsc::AuthorizerBuilder builder;
    try {
        builder.code(rules());
        builder.set_limits({1000, 100, std::chrono::milliseconds(250)});
        for (const auto& f : *facts) builder.fact(f);
        builder.build(chain_->biscuit).authorize();
        return {};
    } catch (const bsc::Error& error) {
        if (error.status == bsc::Status::no_matching_policy) return std::unexpected(not_granted);
        if (error.status != bsc::Status::unauthorized)
            return std::unexpected(Denied{.kind = Denied::Kind::engine, .message = error.message});
        for (const auto& check : error.checks)
            if (check.is_block && check.block_id > 0)
                return std::unexpected(Denied{.kind = Denied::Kind::narrowed, .block = check.block_id,
                                              .action = request.action, .resource = resource});
        return std::unexpected(expired);
    }
}

} // namespace loa::trust
