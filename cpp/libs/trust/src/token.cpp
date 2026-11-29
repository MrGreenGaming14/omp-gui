#include <algorithm>
#include <cctype>
#include <format>
#include <limits>
#include <map>

#include "chain.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/schema.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/text.hpp"

namespace loa::trust {
namespace json = loa::runtime::json;

namespace {

// ---- a throwing wrapper over loa_biscuit.h, caught at this file's API ----

template <class T, void (*F)(T*)>
struct Del {
    void operator()(T* p) const noexcept { F(p); }
};
template <class T, void (*F)(T*)>
using Own = std::unique_ptr<T, Del<T, F>>;
using Biscuit = std::unique_ptr<LoaBscBiscuit, BiscuitFree>;
using Key = Own<LoaBscPublicKey, loa_bsc_public_key_free>;
using KeyPair = Own<LoaBscKeyPair, loa_bsc_key_pair_free>;
using TermH = Own<LoaBscTerm, loa_bsc_term_free>;
using AuthorizerB = Own<LoaBscAuthorizerBuilder, loa_bsc_authorizer_builder_free>;
using Authorizer = Own<LoaBscAuthorizer, loa_bsc_authorizer_free>;

struct BiscuitError {
    LoaBscStatus status;
    std::string message;
    std::vector<std::uint32_t> failed_blocks; // block ids of failed block checks
};

[[noreturn]] void raise() {
    BiscuitError e{loa_bsc_error_status(), loa_bsc_error_message(), {}};
    for (std::size_t i = 0, n = loa_bsc_error_failed_check_count(); i < n; ++i) {
        bool is_block = false;
        std::uint32_t block = 0, check = 0;
        const char* rule = nullptr;
        if (loa_bsc_error_failed_check(i, &is_block, &block, &check, &rule) && is_block) e.failed_blocks.push_back(block);
    }
    throw e;
}
template <class T>
T* need(T* p) {
    if (!p) raise();
    return p;
}
void check(LoaBscStatus s) {
    if (s != LOA_BSC_OK) raise();
}

struct Bytes {
    LoaBscBytes b{nullptr, 0};
    ~Bytes() { loa_bsc_bytes_free(b); }
    [[nodiscard]] std::vector<std::uint8_t> vec() const { return {b.data, b.data + b.len}; }
};

// A Datalog term: string, integer or a set of strings.
using Term = std::variant<std::string, std::int64_t, std::vector<std::string>>;
using Params = std::map<std::string, Term>;
struct Fact {
    std::string name;
    std::vector<Term> terms;
};

TermH to_ffi(const Term& t) {
    if (const auto* s = std::get_if<std::string>(&t)) return TermH(need(loa_bsc_term_string(s->c_str())));
    if (const auto* i = std::get_if<std::int64_t>(&t)) return TermH(need(loa_bsc_term_int(*i)));
    TermH set(need(loa_bsc_term_set()));
    for (const auto& s : std::get<std::vector<std::string>>(t)) check(loa_bsc_term_set_insert(set.get(), to_ffi(s).get()));
    return set;
}

template <class B, class F>
void add_fact(B* builder, F add, const Fact& fact) {
    std::vector<TermH> owned;
    std::vector<const LoaBscTerm*> terms;
    for (const auto& t : fact.terms) terms.push_back(owned.emplace_back(to_ffi(t)).get());
    check(add(builder, fact.name.c_str(), terms.data(), terms.size()));
}

template <class B, class F>
void add_code(B* builder, F code, std::string_view source, const Params& params = {}) {
    Own<LoaBscParams, loa_bsc_params_free> p(params.empty() ? nullptr : need(loa_bsc_params_new()));
    for (const auto& [name, term] : params) check(loa_bsc_params_insert(p.get(), name.c_str(), to_ffi(term).get()));
    check(code(builder, std::string(source).c_str(), p.get()));
}

Key ffi_key(const PublicKey& key) { return Key(need(loa_bsc_public_key_from_bytes(key.bytes.data(), key.bytes.size()))); }
KeyPair ffi_pair(const NodeIdentity& id) {
    return KeyPair(need(loa_bsc_key_pair_from_seed(id.secret_bytes().data(), id.secret_bytes().size())));
}

std::vector<std::uint8_t> to_vec(const LoaBscBiscuit* b) {
    Bytes out;
    check(loa_bsc_biscuit_to_vec(b, &out.b));
    return out.vec();
}

// The string and integer terms of every fact `rule` produces.
std::vector<std::vector<Term>> query(LoaBscAuthorizer* a, const std::string& rule) {
    Own<LoaBscFacts, loa_bsc_facts_free> facts(need(loa_bsc_authorizer_query(a, rule.c_str())));
    std::vector<std::vector<Term>> out(loa_bsc_facts_len(facts.get()));
    for (std::size_t f = 0; f < out.size(); ++f) {
        for (std::size_t i = 0, n = loa_bsc_facts_term_count(facts.get(), f); i < n; ++i) {
            const auto* t = loa_bsc_facts_term(facts.get(), f, i);
            const char* data = nullptr;
            std::size_t len = 0;
            std::int64_t v = 0;
            if (loa_bsc_term_as_string(t, &data, &len)) out[f].emplace_back(std::string(data, len));
            else if (loa_bsc_term_as_int(t, &v)) out[f].emplace_back(v);
            else out[f].emplace_back(std::vector<std::string>{});
        }
    }
    return out;
}

template <class F>
auto guarded(F&& f) -> Result<std::invoke_result_t<F>> {
    try {
        return f();
    } catch (const BiscuitError& e) {
        return fail(Errc::internal, "biscuit: " + e.message);
    } catch (const Error& e) {
        return std::unexpected(e);
    }
}

// ---- scopes ----

constexpr std::array<std::string_view, 7> ACTION_NAMES = {"view", "suggest", "drive", "fork", "read", "write", "exec"};
constexpr Action DRIVE_IMPLIES[] = {Action::suggest, Action::view};
constexpr Action VIEW_ONLY[] = {Action::view};
constexpr Action READ_ONLY[] = {Action::read};
constexpr Action SESSION_ACTIONS[] = {Action::view, Action::suggest, Action::drive, Action::fork};
constexpr Action SSH_ACTIONS[] = {Action::read, Action::write, Action::exec};
constexpr Action SURFACE_ACTIONS[] = {Action::view, Action::drive};
constexpr Action SANDBOX_ACTIONS[] = {Action::exec};
constexpr Action FOLDER_ACTIONS[] = {Action::read, Action::write};

// The one value sandbox facts carry: the issuing node's sandbox.
constexpr std::string_view SANDBOX = "node";

// One kind of `Resource`, in variant order: the actions it takes, the authority fact `right(values.., action)`,
// the request facts a right covers (`#i` is the right's i-th value) and the stored JSON field of each value.
struct Kind {
    std::string_view name;
    std::span<const Action> actions;
    std::string_view right;
    std::string_view covers;
    std::array<std::string_view, 2> fields;

    [[nodiscard]] std::size_t arity() const { return static_cast<std::size_t>(std::ranges::count(covers, '#')); }
    [[nodiscard]] std::string vars() const {
        std::string out;
        for (std::size_t i = 0; i < arity(); ++i) out += std::format("$v{}, ", i);
        return out;
    }
    template <class F>
    [[nodiscard]] std::string covers_with(F&& value) const {
        std::string body(covers);
        for (std::size_t i = 0; i < arity(); ++i) {
            const std::string from = "#" + std::to_string(i), to = value(i);
            for (auto pos = body.find(from); pos != std::string::npos; pos = body.find(from, pos + to.size()))
                body.replace(pos, from.size(), to);
        }
        return body;
    }
};

constexpr std::array<Kind, 8> KINDS = {{
    {"session", SESSION_ACTIONS, "session_right", "session(#0)", {"id"}},
    {"prompt", SESSION_ACTIONS, "prompt_right", "session(#0), turn(#1)", {"session", "turn"}},
    {"project", SESSION_ACTIONS, "project_right", "project(#0)", {"id"}},
    {"future_sessions", SESSION_ACTIONS, "future_right", "created($c), $c >= #0", {"after_ms"}},
    {"ssh", SSH_ACTIONS, "ssh_right", "ssh_host(#0)", {"host"}},
    {"surface", SURFACE_ACTIONS, "surface_right", "surface(#0)", {"uri"}},
    {"sandbox", SANDBOX_ACTIONS, "sandbox_right", "sandbox(#0)", {}},
    {"folder", FOLDER_ACTIONS, "folder_right", "folder(#0)", {"path"}},
}};

const Kind& kind_of(const Resource& r) { return KINDS[r.index()]; }

std::vector<Term> right_values(const Resource& resource) {
    struct Visit {
        std::vector<Term> operator()(const resource::Session& r) const { return {r.id}; }
        std::vector<Term> operator()(const resource::Prompt& r) const {
            return {r.session, static_cast<std::int64_t>(r.turn.value)};
        }
        std::vector<Term> operator()(const resource::Project& r) const { return {r.id}; }
        std::vector<Term> operator()(const resource::FutureSessions& r) const { return {r.after_ms}; }
        std::vector<Term> operator()(const resource::Ssh& r) const { return {r.host}; }
        std::vector<Term> operator()(const resource::Surface& r) const { return {r.uri}; }
        std::vector<Term> operator()(const resource::Sandbox&) const { return {std::string(SANDBOX)}; }
        std::vector<Term> operator()(const resource::Folder& r) const { return {r.path}; }
    };
    return std::visit(Visit{}, resource);
}

// The resource of kind `index` from a right's values.
std::optional<Resource> build_resource(std::size_t index, std::span<const Term> v) {
    const auto* s = v.size() > 0 ? std::get_if<std::string>(&v[0]) : nullptr;
    const auto* n = v.size() > 0 ? std::get_if<std::int64_t>(&v[0]) : nullptr;
    const auto* turn = v.size() > 1 ? std::get_if<std::int64_t>(&v[1]) : nullptr;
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

// ---- tokens ----

// The authority and re-share blocks' expiry check; `{expires}` is a parameter.
constexpr std::string_view EXPIRY_CHECK = "check if time_ms($t), $t < {expires};";

std::string context_json(const GrantId& grant, const PublicKey& holder, std::int64_t expires_ms, bool reshare) {
    return json::dump(json::Object{{"g", grant.value}, {"h", holder.to_string()}, {"e", expires_ms}, {"r", reshare}});
}

std::optional<Link> parse_context(const std::optional<std::string>& text) {
    if (!text) return std::nullopt;
    auto value = json::parse(*text);
    if (!value || !value->is_object()) return std::nullopt;
    const auto *g = value->find("g"), *h = value->find("h"), *e = value->find("e"), *r = value->find("r");
    if (!g || !g->as_string() || !h || !h->as_string() || !e || !e->as_i64() || !r || !r->as_bool()) return std::nullopt;
    auto holder = PublicKey::from_hex(*h->as_string());
    if (!holder) return std::nullopt;
    return Link{GrantId{*g->as_string()}, *holder, {}, *e->as_i64(), *r->as_bool()};
}

std::optional<std::string> block_context(const LoaBscBiscuit* b, std::size_t i) {
    Bytes ctx;
    if (loa_bsc_biscuit_block_context(b, i, &ctx.b) != LOA_BSC_OK || !ctx.b.data) return std::nullopt;
    return std::string(ctx.b.data, ctx.b.data + ctx.b.len);
}

std::optional<PublicKey> block_signer(const LoaBscBiscuit* b, std::size_t i) {
    Key key(loa_bsc_biscuit_block_external_key(b, i));
    if (!key) return std::nullopt;
    PublicKey out;
    loa_bsc_public_key_bytes(key.get(), out.bytes.data());
    return out;
}

// `check if` the request is inside one of `scopes`, with the scopes' values as parameters.
std::pair<std::string, Params> narrowing_check(std::span<const Scope> scopes) {
    Params params;
    std::string any;
    for (std::size_t i = 0; i < scopes.size(); ++i) {
        std::vector<std::string> actions;
        for (const auto action : scopes[i].actions) actions.emplace_back(as_str(action));
        params.insert_or_assign(std::format("a{}", i), std::move(actions));
        auto values = right_values(scopes[i].resource);
        for (std::size_t j = 0; j < values.size(); ++j) params.insert_or_assign(std::format("v{}x{}", i, j), std::move(values[j]));
        const auto body = kind_of(scopes[i].resource).covers_with([i](std::size_t j) { return std::format("{{v{}x{}}}", i, j); });
        any += std::format("{}action($a), {}, {{a{}}}.contains($a)", i ? " or " : "", body, i);
    }
    return {std::format("check if {};", scopes.empty() ? "false" : any), std::move(params)};
}

// The verifier's rules: which request facts each kind of right covers.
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

// The request's facts; none when no right can cover it.
std::optional<std::vector<Fact>> request_facts(const Request& request, std::int64_t now_ms) {
    std::vector<Fact> facts{{"action", {std::string(as_str(request.action))}}, {"time_ms", {now_ms}}};
    if (const auto* s = std::get_if<target::Session>(&request.target)) {
        facts.push_back({"session", {s->session->id}});
        facts.push_back({"created", {s->session->created_ms}});
        if (s->session->project) facts.push_back({"project", {*s->session->project}});
        if (s->turn) {
            if (s->turn->value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
            facts.push_back({"turn", {static_cast<std::int64_t>(s->turn->value)}});
        }
    } else if (const auto* h = std::get_if<target::Ssh>(&request.target)) {
        facts.push_back({"ssh_host", {std::string(h->host)}});
    } else if (const auto* u = std::get_if<target::Surface>(&request.target)) {
        facts.push_back({"surface", {std::string(u->uri)}});
    } else if (std::holds_alternative<target::Sandbox>(request.target)) {
        facts.push_back({"sandbox", {std::string(SANDBOX)}});
    } else {
        const auto ancestors = folder_ancestors(std::get<target::Folder>(request.target).path);
        if (!ancestors) return std::nullopt;
        for (const auto& folder : *ancestors) facts.push_back({"folder", {folder}});
    }
    return facts;
}

std::string_view target_name(const Target& target) {
    if (const auto* s = std::get_if<target::Session>(&target)) return s->turn ? "prompt" : "session";
    constexpr std::string_view names[] = {"", "ssh host", "surface", "sandbox", "folder"};
    return names[target.index()];
}

std::unexpected<Error> denied(std::string why) { return fail(Errc::permission_denied, std::move(why)); }

} // namespace

std::string_view as_str(Action action) noexcept { return ACTION_NAMES[static_cast<std::size_t>(action)]; }

std::optional<Action> parse_action(std::string_view text) noexcept {
    const auto it = std::ranges::find(ACTION_NAMES, text);
    if (it == ACTION_NAMES.end()) return std::nullopt;
    return static_cast<Action>(it - ACTION_NAMES.begin());
}

std::span<const Action> implied(Action action) noexcept {
    switch (action) {
        case Action::drive: return DRIVE_IMPLIES;
        case Action::suggest:
        case Action::fork: return VIEW_ONLY;
        case Action::write: return READ_ONLY;
        default: return {};
    }
}

bool takes(const Resource& resource, Action action) noexcept {
    return std::ranges::find(kind_of(resource).actions, action) != kind_of(resource).actions.end();
}

Result<Scope> Scope::make(Resource resource, std::span<const Action> actions) {
    ActionSet set;
    for (const auto action : actions) {
        set.insert(action);
        for (const auto more : implied(action))
            if (takes(resource, more)) set.insert(more);
    }
    Scope scope{std::move(resource), std::move(set)};
    if (auto valid = scope.validate(); !valid) return std::unexpected(std::move(valid.error()));
    return scope;
}

Result<> Scope::validate() const {
    if (actions.empty()) return fail(Errc::invalid_argument, "a scope needs at least one action");
    for (const auto action : actions)
        if (!takes(resource, action))
            return fail(Errc::invalid_argument, std::format("{} grants don't support action {}", kind_of(resource).name, as_str(action)));
    if (const auto* prompt = std::get_if<resource::Prompt>(&resource);
        prompt && prompt->turn.value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        return fail(Errc::invalid_argument, std::format("node id {} doesn't fit a grant", prompt->turn.value));
    if (const auto* folder = std::get_if<resource::Folder>(&resource)) {
        const auto ancestors = folder_ancestors(folder->path);
        if (!ancestors || ancestors->empty() || ancestors->back() != folder->path)
            return fail(Errc::invalid_argument, "folder path " + folder->path + " isn't normalized and absolute");
    }
    return {};
}

std::optional<std::vector<std::string>> folder_ancestors(std::string_view path) {
#ifdef _WIN32
    const auto is_sep = [](char c) { return c == '\\' || c == '/'; };
    constexpr char SEP = '\\';
    const bool prefixed = path.size() >= 2 && path[1] == ':' && std::isalpha(static_cast<unsigned char>(path[0]));
    if (!prefixed) return std::nullopt;
#else
    const auto is_sep = [](char c) { return c == '/'; };
    constexpr char SEP = '/';
    constexpr bool prefixed = false;
#endif
    std::string current(prefixed ? path.substr(0, 2) : std::string_view());
    std::size_t pos = current.size();
    if (pos >= path.size() || !is_sep(path[pos])) return std::nullopt;
    current += SEP;
    std::vector<std::string> out{current};
    while (pos < path.size()) {
        while (pos < path.size() && is_sep(path[pos])) ++pos;
        if (pos >= path.size()) break;
        auto end = pos;
        while (end < path.size() && !is_sep(path[end])) ++end;
        const auto part = path.substr(pos, end - pos);
        pos = end;
        if (part == "..") return std::nullopt;
        if (part == ".") continue;
        if (!is_sep(current.back())) current += SEP;
        current += part;
        out.push_back(current);
    }
    return out;
}

std::optional<SessionFacts> SessionFacts::from_dom(const core::Dom& dom) {
    const auto* root = dom.root();
    if (root == nullptr) return std::nullopt;
    const auto id = root->str_attr(core::attr::ID);
    const auto created = root->int_attr(core::attr::CREATED);
    if (!id || !created) return std::nullopt;
    std::optional<std::string> project;
    if (const auto p = root->str_attr(core::attr::PROJECT)) project.emplace(*p);
    return SessionFacts{std::string(*id), *created, std::move(project)};
}

std::optional<core::NodeId> turn_of(const core::Dom& dom, core::NodeId node) {
    const auto* found = dom.get(node);
    if (found == nullptr) return std::nullopt;
    if (found->kind == core::ElementKind::Turn) return node;
    for (const auto* ancestor : dom.ancestors(node))
        if (ancestor->kind == core::ElementKind::Turn) return ancestor->id;
    return std::nullopt;
}

bool is_point(const PublicKey& key) { return Key(loa_bsc_public_key_from_bytes(key.bytes.data(), key.bytes.size())) != nullptr; }

json::Value scopes_json(std::span<const Scope> scopes) {
    json::Array out;
    for (const auto& scope : scopes) {
        const auto& kind = kind_of(scope.resource);
        const auto values = right_values(scope.resource);
        json::Object resource{{"kind", kind.name}};
        for (std::size_t i = 0; i < kind.fields.size() && !kind.fields[i].empty(); ++i)
            resource.emplace_back(kind.fields[i], std::holds_alternative<std::string>(values[i])
                                                    ? json::Value(std::get<std::string>(values[i]))
                                                    : json::Value(std::get<std::int64_t>(values[i])));
        json::Array actions;
        for (const auto action : scope.actions) actions.emplace_back(as_str(action));
        out.emplace_back(json::Object{{"resource", std::move(resource)}, {"actions", std::move(actions)}});
    }
    return out;
}

Result<std::vector<Scope>> scopes_of(const json::Value& value) {
    const auto bad = [](std::string_view what) { return fail(Errc::corrupt, "stored scope: " + std::string(what)); };
    if (!value.as_array()) return bad("not an array");
    std::vector<Scope> out;
    for (const auto& item : *value.as_array()) {
        const auto* r = item.find("resource");
        const auto* name = r ? r->find("kind") : nullptr;
        const auto kind = std::ranges::find_if(KINDS, [&](const Kind& k) { return name && name->as_string() && k.name == *name->as_string(); });
        if (kind == KINDS.end()) return bad("unknown resource");
        std::vector<Term> terms;
        for (const auto field : kind->fields) {
            const auto* v = field.empty() ? nullptr : r->find(field);
            if (v && v->as_string()) terms.emplace_back(*v->as_string());
            else if (v && v->as_i64()) terms.emplace_back(*v->as_i64());
        }
        auto resource = build_resource(static_cast<std::size_t>(kind - KINDS.begin()), terms);
        const auto* actions = item.find("actions");
        if (!resource || !actions || !actions->as_array()) return bad("malformed");
        Scope scope{std::move(*resource), {}};
        for (const auto& a : *actions->as_array()) {
            const auto action = a.as_string() ? parse_action(*a.as_string()) : std::nullopt;
            if (!action) return bad("unknown action");
            scope.actions.insert(*action);
        }
        out.push_back(std::move(scope));
    }
    return out;
}

GrantId GrantId::random() { return GrantId{loa::runtime::text::random_hex(16)}; }

std::int64_t Chain::expires_ms() const { return std::ranges::min(links, {}, &Link::expires_ms).expires_ms; }

Result<Chain> Chain::parse(std::span<const std::uint8_t> token, const PublicKey& root) {
    Biscuit biscuit;
    try {
        biscuit.reset(need(loa_bsc_biscuit_from(token.data(), token.size(), ffi_key(root).get())));
    } catch (const BiscuitError& e) {
        return denied("the token doesn't parse or isn't signed by this node: " + e.message);
    }
    std::vector<Link> links;
    for (std::size_t block = 0, n = loa_bsc_biscuit_block_count(biscuit.get()); block < n; ++block) {
        auto link = parse_context(block_context(biscuit.get(), block));
        const auto signer = block_signer(biscuit.get(), block);
        if (!link || (!links.empty() && signer != links.back().holder))
            return denied(std::format("block {} isn't signed by the holder before it", block));
        if (!links.empty() && !links.back().reshare)
            return denied(std::format("block {} re-shares a grant that may not be re-shared", block));
        link->issuer = links.empty() ? root : links.back().holder;
        links.push_back(std::move(*link));
    }
    if (links.empty()) return denied("block 0 isn't signed by the holder before it");
    return Chain{std::move(biscuit), std::move(links)};
}

Result<std::vector<std::uint8_t>> mint(const NodeIdentity& issuer, const GrantId& grant, const PublicKey& holder,
                                       std::span<const Scope> scopes, std::int64_t expires_ms, bool reshare) {
    return guarded([&] {
        Own<LoaBscBiscuitBuilder, loa_bsc_biscuit_builder_free> b(need(loa_bsc_biscuit_builder_new()));
        for (const auto& scope : scopes) {
            for (const auto action : scope.actions) {
                Fact fact{std::string(kind_of(scope.resource).right), right_values(scope.resource)};
                fact.terms.emplace_back(std::string(as_str(action)));
                add_fact(b.get(), loa_bsc_biscuit_builder_fact, fact);
            }
        }
        add_code(b.get(), loa_bsc_biscuit_builder_code, EXPIRY_CHECK, {{"expires", expires_ms}});
        check(loa_bsc_biscuit_builder_context(b.get(), context_json(grant, holder, expires_ms, reshare).c_str()));
        Biscuit token(need(loa_bsc_biscuit_builder_build(b.get(), ffi_pair(issuer).get())));
        return to_vec(token.get());
    });
}

Result<std::vector<std::uint8_t>> attenuate(const Chain& parent, const NodeIdentity& holder, const GrantId& grant,
                                            const PublicKey& new_holder, std::optional<std::span<const Scope>> scopes,
                                            std::int64_t expires_ms, bool reshare) {
    return guarded([&] {
        Own<LoaBscBlockBuilder, loa_bsc_block_builder_free> block(need(loa_bsc_block_builder_new()));
        add_code(block.get(), loa_bsc_block_builder_code, EXPIRY_CHECK, {{"expires", expires_ms}});
        if (scopes) {
            auto [source, params] = narrowing_check(*scopes);
            add_code(block.get(), loa_bsc_block_builder_code, source, params);
        }
        check(loa_bsc_block_builder_context(block.get(), context_json(grant, new_holder, expires_ms, reshare).c_str()));
        const auto pair = ffi_pair(holder);
        Own<LoaBscThirdPartyRequest, loa_bsc_third_party_request_free> request(
            need(loa_bsc_biscuit_third_party_request(parent.biscuit.get())));
        Own<LoaBscThirdPartyBlock, loa_bsc_third_party_block_free> signed_block(
            need(loa_bsc_third_party_request_create_block(request.release(), pair.get(), block.get())));
        Key signer(need(loa_bsc_key_pair_public(pair.get())));
        Biscuit out(need(loa_bsc_biscuit_append_third_party(parent.biscuit.get(), signer.get(), signed_block.get())));
        return to_vec(out.get());
    });
}

Result<std::vector<Scope>> token_scopes(std::span<const std::uint8_t> token, const PublicKey& root) {
    return guarded([&] {
        Biscuit biscuit(need(loa_bsc_biscuit_from(token.data(), token.size(), ffi_key(root).get())));
        AuthorizerB builder(need(loa_bsc_authorizer_builder_new()));
        Authorizer authorizer(need(loa_bsc_authorizer_builder_build(builder.get(), biscuit.get())));
        std::vector<Scope> scopes;
        for (std::size_t index = 0; index < KINDS.size(); ++index) {
            const auto& kind = KINDS[index];
            const auto vars = kind.vars();
            for (const auto& terms : query(authorizer.get(), std::format("r({}$a) <- {}({}$a)", vars, kind.right, vars))) {
                const auto* text = terms.empty() ? nullptr : std::get_if<std::string>(&terms.back());
                const auto action = text ? parse_action(*text) : std::nullopt;
                auto resource = action ? build_resource(index, std::span(terms).first(terms.size() - 1)) : std::nullopt;
                if (!resource) throw Error(Errc::parse, std::format("malformed {} right in grant token", kind.name));
                const auto found = std::ranges::find(scopes, *resource, &Scope::resource);
                if (found != scopes.end()) found->actions.insert(*action);
                else scopes.push_back(Scope{std::move(*resource), ActionSet{*action}});
            }
        }
        return scopes;
    });
}

const std::vector<Link>& VerifiedGrant::chain() const noexcept { return chain_->links; }

std::int64_t VerifiedGrant::expires_ms() const noexcept { return chain_->expires_ms(); }

Result<> VerifiedGrant::authorize(const Request& request, std::int64_t now_ms) const {
    const auto expired = std::format("the token expired at {}", expires_ms());
    if (now_ms >= expires_ms()) return denied(expired);
    const auto resource = target_name(request.target);
    const auto not_granted = std::format("the grant has no `{}` right on this {}", as_str(request.action), resource);
    const auto facts = request_facts(request, now_ms);
    if (!facts) return denied(not_granted);
    try {
        AuthorizerB builder(need(loa_bsc_authorizer_builder_new()));
        add_code(builder.get(), loa_bsc_authorizer_builder_code, rules());
        check(loa_bsc_authorizer_builder_set_limits(builder.get(), 1000, 100, 250'000));
        for (const auto& f : *facts) add_fact(builder.get(), loa_bsc_authorizer_builder_fact, f);
        Authorizer authorizer(need(loa_bsc_authorizer_builder_build(builder.get(), chain_->biscuit.get())));
        std::size_t policy = 0;
        check(loa_bsc_authorizer_authorize(authorizer.get(), &policy));
        return {};
    } catch (const BiscuitError& e) {
        if (e.status == LOA_BSC_NO_MATCHING_POLICY) return denied(not_granted);
        if (e.status != LOA_BSC_UNAUTHORIZED) return denied("authorization failed: " + e.message);
        for (const auto block : e.failed_blocks)
            if (block > 0)
                return denied(std::format("re-share {} narrowed `{}` on this {} away", block, as_str(request.action), resource));
        return denied(expired);
    }
}

} // namespace loa::trust
