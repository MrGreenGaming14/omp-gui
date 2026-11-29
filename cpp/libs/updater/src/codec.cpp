// JSON forms of the updater's types, the persisted state, update decisions and peer standing.

#include <algorithm>
#include <cstdio>
#include <tuple>

#include "util.hpp"

namespace loa::updater {

using namespace detail;

std::string debug_str(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\0': out += "\\0"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
                    char buf[12];
                    std::snprintf(buf, sizeof buf, "\\u{%x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out + '"';
}

namespace {

Json strings(const auto& items) {
    Array out;
    for (const auto& s : items) out.emplace_back(s);
    return out;
}

template <typename V, typename F>
Json map_json(const std::map<std::string, V>& m, F&& f) {
    Object out;
    for (const auto& [k, v] : m) out.emplace_back(k, f(v));
    return out;
}

template <typename V, typename F>
void map_value(const Object& o, std::string_view key, std::map<std::string, V>& out, F&& f) {
    if (const auto* v = field(o, key))
        for (const auto& [k, item] : object(*v, "a map")) out.insert_or_assign(k, f(item));
}

// The variant names of a two-way serde enum: `a` for the first, `b` for the second.
std::string pick(const std::string& s, std::string_view a, std::string_view b, std::string_view expected) {
    if (s == a || s == b) return s;
    throw DecodeError{"unknown variant `" + s + "`, expected " + std::string(expected)};
}

OmpGates omp_gates_value(const Json& v) {
    const auto& o = object(v, "struct OmpGates");
    OmpGates g;
    for (const auto& [tool, fields] : object(required(o, "used_tools"), "a map")) {
        auto& set = g.used_tools[tool];
        for (const auto& f : array(fields)) set.insert(string(f));
    }
    for (const auto& k : array(required(o, "written_keys"))) g.written_keys.insert(string(k));
    for (const auto& m : array(required(o, "migrations"))) {
        const auto& pair = array(m);
        if (pair.size() != 2) throw DecodeError{"invalid length, expected a tuple of size 2"};
        g.migrations.emplace(u32(pair[0]), u32(pair[1]));
    }
    const auto& range = object(required(o, "rpc_supported"), "struct RangeInclusive");
    g.rpc_supported = {u32(required(range, "start")), u32(required(range, "end"))};
    return g;
}

Feed feed_value(const Json& v) {
    const auto& o = object(v, "internally tagged enum Feed");
    if (pick(string(required(o, "type")), "github", "npm", "`github` or `npm`") == "github")
        return Feed::github(string(required(o, "owner")), string(required(o, "repo")));
    return Feed::npm(string(required(o, "package")));
}

Product product_value(const Json& v) {
    const auto& o = object(v, "struct Product");
    Product p{string(required(o, "id")), settings_value<ProductKind>(required(o, "kind")), feed_value(required(o, "feed"))};
    if (const auto* pre = field(o, "prereleases"))
        p.prereleases = pick(string(*pre), "stable", "include", "`stable` or `include`") == "stable" ? PrereleasePolicy::Stable
                                                                                                    : PrereleasePolicy::Include;
    p.asset = opt_string(field(o, "asset"));
    return p;
}

Installed installed_value(const Json& v) {
    const auto& o = object(v, "enum Installed");
    if (o.size() != 1) throw DecodeError{"invalid type: expected enum Installed"};
    const auto& [tag, inner] = o.front();
    if (pick(tag, "running", "executable", "`running` or `executable`") == "running") return Installed::running(version(inner));
    return Installed::executable(string(inner));
}

Gates gates_value(const Json& v) {
    const auto type = string(required(object(v, "internally tagged enum Gates"), "type"));
    if (type == "none") return Gates::none();
    if (type == "changelog") return Gates::changelog();
    if (type == "omp") return Gates::omp_gates(omp_gates_value(v));
    throw DecodeError{"unknown variant `" + type + "`, expected one of `none`, `changelog`, `omp`"};
}

} // namespace

Json to_json(const ToolSchema& v) { return Object{{"name", v.name}, {"input_schema", v.input_schema}}; }
Json to_json(const ConfigSchema& v) {
    return Object{{"keys", strings(v.keys)}, {"open", strings(v.open)}, {"renamed", map_json(v.renamed, [](const std::string& s) { return Json(s); })}};
}
Json to_json(const ContractFailure& v) { return Object{{"test", v.test}, {"diff", v.diff}}; }
Json to_json(const ChangelogReview& v) { return Object{{"breaking", strings(v.breaking)}, {"removed", strings(v.removed)}}; }

Json to_json(const OmpGates& v) {
    Array migrations;
    for (const auto& [from, to] : v.migrations) migrations.emplace_back(Array{Json(std::uint64_t{from}), Json(std::uint64_t{to})});
    return Object{{"used_tools", map_json(v.used_tools, [](const auto& f) { return strings(f); })},
                  {"written_keys", strings(v.written_keys)},
                  {"migrations", std::move(migrations)},
                  {"rpc_supported", Object{{"start", std::uint64_t{v.rpc_supported.first}}, {"end", std::uint64_t{v.rpc_supported.second}}}}};
}

Json to_json(const Feed& v) {
    if (v.type == Feed::Type::GitHub) return Object{{"type", "github"}, {"owner", v.owner}, {"repo", v.repo}};
    return Object{{"type", "npm"}, {"package", v.package}};
}

Json to_json(const Product& v) {
    return Object{{"id", v.id},
                  {"kind", loa::settings::to_json(v.kind)},
                  {"feed", to_json(v.feed)},
                  {"prereleases", v.prereleases == PrereleasePolicy::Stable ? "stable" : "include"},
                  {"asset", opt(v.asset)}};
}

Json to_json(const CachedFeed& v) {
    Array releases;
    for (const auto& r : v.releases) releases.push_back(loa::settings::to_json(r));
    return Object{{"etag", opt(v.etag)}, {"releases", std::move(releases)}};
}

Json to_json(const Installed& v) {
    if (v.type == Installed::Type::Running) return Object{{"running", v.version.to_string()}};
    return Object{{"executable", v.path.string()}};
}

Json to_json(const Gates& v) {
    static constexpr const char* NAMES[] = {"none", "changelog", "omp"};
    Object out{{"type", NAMES[static_cast<int>(v.type)]}};
    if (v.type == Gates::Type::Omp) {
        const Json omp = to_json(v.omp);
        for (const auto& entry : *omp.as_object()) out.push_back(entry);
    }
    return out;
}

Json to_json(const ProductSpec& v) {
    return Object{{"product", to_json(v.product)},
                  {"label", v.label},
                  {"installed", to_json(v.installed)},
                  {"executable", opt(v.executable)},
                  {"gates", to_json(v.gates)}};
}

Json to_json(const StagedManifest& v) {
    return Object{{"product", v.product},       {"version", v.version.to_string()}, {"artifact_name", v.artifact_name},
                  {"sha256", v.sha256},         {"size", v.size},                   {"signature_name", opt(v.signature_name)}};
}

Json to_json(const UpdaterState& v) {
    const auto ver = [](const Version& x) { return Json(x.to_string()); };
    const auto settings = [](const auto& x) { return loa::settings::to_json(x); };
    return Object{
        {"pins", map_json(v.pins, ver)},
        {"held", map_json(v.held, settings)},
        {"waits", map_json(v.waits, ver)},
        {"last_check_unix", map_json(v.last_check_unix, [](std::uint64_t n) { return Json(n); })},
        {"pending_swap", map_json(v.pending_swap, ver)},
        {"reports", map_json(v.reports, settings)},
    };
}

Decoded<OmpGates> omp_gates_from_json(const Json& v) { return decoding([&] { return omp_gates_value(v); }); }
Decoded<Feed> feed_from_json(const Json& v) { return decoding([&] { return feed_value(v); }); }
Decoded<Product> product_from_json(const Json& v) { return decoding([&] { return product_value(v); }); }
Decoded<Installed> installed_from_json(const Json& v) { return decoding([&] { return installed_value(v); }); }
Decoded<Gates> gates_from_json(const Json& v) { return decoding([&] { return gates_value(v); }); }

Decoded<CachedFeed> cached_feed_from_json(const Json& v) {
    return decoding([&] {
        const auto& o = object(v, "struct CachedFeed");
        CachedFeed out{opt_string(field(o, "etag")), {}};
        for (const auto& r : array(required(o, "releases"))) out.releases.push_back(settings_value<Release>(r));
        return out;
    });
}

Decoded<ProductSpec> product_spec_from_json(const Json& v) {
    return decoding([&] {
        const auto& o = object(v, "struct ProductSpec");
        return ProductSpec{product_value(required(o, "product")), string(required(o, "label")), installed_value(required(o, "installed")),
                           opt_string(field(o, "executable")), gates_value(required(o, "gates"))};
    });
}

Decoded<StagedManifest> staged_manifest_from_json(const Json& v) {
    return decoding([&] {
        const auto& o = object(v, "struct StagedManifest");
        return StagedManifest{string(required(o, "product")), version(required(o, "version")), string(required(o, "artifact_name")),
                              string(required(o, "sha256")), u64(required(o, "size")), opt_string(field(o, "signature_name"))};
    });
}

Decoded<UpdaterState> updater_state_from_json(const Json& v) {
    return decoding([&] {
        const auto& o = object(v, "struct UpdaterState");
        UpdaterState s;
        map_value(o, "pins", s.pins, version);
        map_value(o, "held", s.held, settings_value<loa::settings::HeldUpdate>);
        map_value(o, "waits", s.waits, version);
        map_value(o, "last_check_unix", s.last_check_unix, u64);
        map_value(o, "pending_swap", s.pending_swap, version);
        map_value(o, "reports", s.reports, settings_value<loa::settings::GateReport>);
        return s;
    });
}

Result<UpdaterState> UpdaterState::load(const Path& root) {
    auto r = read_json<UpdaterState>(root / "state.json", updater_state_from_json);
    if (!r) return std::unexpected(r.error());
    return r->value_or(UpdaterState{});
}

Result<> UpdaterState::save(const Path& root) const { return write_json(root / "state.json", to_json(*this)); }

namespace decision {

using loa::settings::HoldChoice;

bool record(UpdaterState& state, const GateReport& report, std::uint64_t now_unix) {
    const auto& product = report.product;
    if (report.is_clean()) {
        state.held.erase(product);
        state.pending_swap.insert_or_assign(product, report.to);
        return true;
    }
    if (auto it = state.pending_swap.find(product); it != state.pending_swap.end() && it->second == report.to) state.pending_swap.erase(it);
    state.held.insert_or_assign(product, loa::settings::HeldUpdate{report.to, report, now_unix});
    return false;
}

std::optional<Version> apply_choice(UpdaterState& state, std::string_view product_view, const Version& current, HoldChoice choice) {
    const std::string product(product_view);
    if (choice == HoldChoice::PinCurrent) {
        state.held.erase(product);
        state.pending_swap.erase(product);
        state.pins.insert_or_assign(product, current);
        return std::nullopt;
    }
    auto it = state.held.find(product);
    if (it == state.held.end()) return std::nullopt;
    const auto held = std::move(it->second);
    state.held.erase(it);
    if (choice == HoldChoice::UpdateAnyway) {
        // An earlier pin would otherwise keep offering only the old version.
        state.pins.erase(product);
        state.pending_swap.insert_or_assign(product, held.version);
        return held.version;
    }
    if (auto p = state.pending_swap.find(product); p != state.pending_swap.end() && p->second == held.version) state.pending_swap.erase(p);
    if (auto w = state.waits.find(product); w == state.waits.end() || held.version > w->second) state.waits.insert_or_assign(product, held.version);
    return std::nullopt;
}

bool offer_allowed(const UpdaterState& state, std::string_view product, const Version& version) {
    const auto pin = state.pins.find(std::string(product));
    const auto wait = state.waits.find(std::string(product));
    return (pin == state.pins.end() || pin->second == version) && (wait == state.waits.end() || version > wait->second);
}

} // namespace decision

namespace peers {

using loa::settings::PeerStanding;
using loa::settings::ProtocolStatus;
using loa::settings::Standing;

namespace {

// Families a node must share with a peer to talk at all.
constexpr std::string_view REQUIRED_FAMILIES[] = {"control", "session"};

using Families = std::map<std::string, std::set<std::pair<std::uint32_t, std::string>>, std::less<>>;

Families families(const std::vector<std::string>& labels) {
    Families out;
    for (const auto& label : labels)
        if (auto parsed = parse_alpn(label)) out[std::string(parsed->first)].emplace(parsed->second, label);
    return out;
}

std::vector<ProtocolStatus> protocols(const Families& local, const Families& remote) {
    std::set<std::string> names;
    for (const auto* side : {&local, &remote})
        for (const auto& [f, _] : *side) names.insert(f);
    std::vector<ProtocolStatus> out;
    for (const auto& family : names) {
        const auto ours = local.find(family);
        const auto theirs = remote.find(family);
        ProtocolStatus status{family, std::nullopt, std::nullopt, std::nullopt};
        if (ours != local.end() && theirs != remote.end()) {
            const auto shared = std::find_if(ours->second.rbegin(), ours->second.rend(), [&](const auto& l) { return theirs->second.contains(l); });
            if (shared != ours->second.rend()) status.shared = shared->first;
        }
        if (ours != local.end() && !ours->second.empty()) status.local = ours->second.rbegin()->first;
        if (theirs != remote.end() && !theirs->second.empty()) status.peer = theirs->second.rbegin()->first;
        out.push_back(std::move(status));
    }
    return out;
}

Standing standing(const Version& local, const std::optional<Version>& peer) {
    if (!peer) return {Standing::Kind::Unknown};
    const auto order = peer->cmp_precedence(local);
    if (order == std::strong_ordering::equal) return {Standing::Kind::Current};
    if (order == std::strong_ordering::greater) return {Standing::Kind::Ahead};
    // The first differing component of the peer is the smaller one, so nothing wraps.
    if (peer->major != local.major) return {Standing::Kind::Behind, local.major - peer->major, 0, 0};
    if (peer->minor != local.minor) return {Standing::Kind::Behind, 0, local.minor - peer->minor, 0};
    return {Standing::Kind::Behind, 0, 0, local.patch - peer->patch};
}

// Lower sorts first: the most behind, then unknown, current, ahead.
std::tuple<int, std::uint64_t, std::uint64_t, std::uint64_t> rank(const Standing& s) {
    using K = Standing::Kind;
    switch (s.kind) {
        case K::Behind: return {0, ~s.majors, ~s.minors, ~s.patches};
        case K::Unknown: return {1, 0, 0, 0};
        case K::Current: return {2, 0, 0, 0};
        case K::Ahead: return {3, 0, 0, 0};
    }
    return {4, 0, 0, 0};
}

} // namespace

std::optional<std::pair<std::string_view, std::uint32_t>> parse_alpn(std::string_view label) {
    if (!label.starts_with("omp/")) return std::nullopt;
    label.remove_prefix(4);
    const auto slash = label.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    const auto family = label.substr(0, slash);
    const auto digits = label.substr(slash + 1);
    if (family.empty() || digits.empty()) return std::nullopt;
    std::uint64_t value = 0;
    for (const char c : digits) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
        if (value > 0xffffffffull) return std::nullopt;
    }
    return std::pair{family, static_cast<std::uint32_t>(value)};
}

std::vector<PeerStanding> classify(const Version& local_version, const std::vector<std::string>& local_alpns,
                                   const std::vector<loa::settings::PeerInfo>& peers) {
    const auto local = families(local_alpns);
    std::vector<PeerStanding> rows;
    for (const auto& peer : peers) {
        auto protos = protocols(local, families(peer.alpns));
        const auto shares = [&](std::string_view family) {
            return std::ranges::any_of(protos, [&](const ProtocolStatus& p) { return p.family == family && p.shared.has_value(); });
        };
        const bool can_talk = std::ranges::all_of(REQUIRED_FAMILIES, shares) &&
                              std::ranges::all_of(local, [&](const auto& entry) { return shares(entry.first); });
        rows.push_back(PeerStanding{peer.node, peer.name, peer.app_version, standing(local_version, peer.app_version), std::move(protos), can_talk});
    }
    std::ranges::stable_sort(rows, [](const PeerStanding& a, const PeerStanding& b) {
        const auto ra = rank(a.standing), rb = rank(b.standing);
        return std::tie(a.can_talk, ra, a.node) < std::tie(b.can_talk, rb, b.node);
    });
    return rows;
}

} // namespace peers
} // namespace loa::updater
