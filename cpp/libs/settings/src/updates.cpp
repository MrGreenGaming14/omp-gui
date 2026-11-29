#include "loa/settings/updates.hpp"

#include <algorithm>
#include <tuple>
#include <type_traits>

namespace loa::settings {

namespace json = loa::runtime::json;
using json::Array;
using json::Object;

std::string_view label(GateCheck check) noexcept {
    switch (check) {
    case GateCheck::ToolSchemas: return "Tool schemas";
    case GateCheck::SessionFormat: return "Session format version";
    case GateCheck::ConfigSchema: return "Config schema";
    case GateCheck::RpcProtocol: return "RPC protocol version";
    case GateCheck::ContractTests: return "Adapter contract tests";
    case GateCheck::Changelog: return "Changelog";
    }
    return "";
}

CheckResult CheckResult::pass(GateCheck check, std::vector<std::string> details) {
    return {check, Verdict::Pass, std::move(details)};
}

CheckResult CheckResult::harmful(GateCheck check, std::vector<std::string> details) {
    return {check, Verdict::Harmful, std::move(details)};
}

CheckResult CheckResult::flag(GateCheck check, std::vector<std::string> details) {
    return details.empty() ? pass(check, std::move(details)) : harmful(check, std::move(details));
}

CheckResult CheckResult::failed_to_run(GateCheck check, std::string_view error) {
    return harmful(check, {"check could not run: " + std::string(error)});
}

bool GateReport::is_clean() const noexcept {
    return std::ranges::all_of(checks, [](const CheckResult& c) { return c.verdict == Verdict::Pass; });
}

std::vector<const CheckResult*> GateReport::harmful() const {
    std::vector<const CheckResult*> out;
    for (const auto& c : checks)
        if (c.verdict == Verdict::Harmful) out.push_back(&c);
    return out;
}

std::string GateReport::to_string() const {
    std::string s = product + " " + from.to_string() + " -> " + to.to_string() + "\n";
    for (const auto& c : checks) {
        s += "  " + std::string(label(c.check)) + ": " + (c.verdict == Verdict::Pass ? "pass" : "HARMFUL") + "\n";
        for (const auto& line : c.details) s += "    " + line + "\n";
    }
    return s;
}

// ---- JSON ----

namespace {

struct JsonError {
    std::string message;
};

[[noreturn]] void fail(std::string message) { throw JsonError{std::move(message)}; }

const Object& object(const Json& v, std::string_view what) {
    if (auto* o = v.as_object()) return *o;
    fail("invalid type, expected " + std::string(what));
}

const Json* field(const Object& o, std::string_view key) {
    for (const auto& [k, v] : o)
        if (k == key) return &v;
    return nullptr;
}

const Json& required(const Object& o, std::string_view key) {
    const Json* v = field(o, key);
    if (!v) fail("missing field `" + std::string(key) + "`");
    return *v;
}

// A field that may be missing or null.
const Json* optional(const Object& o, std::string_view key) {
    const Json* v = field(o, key);
    return v && !v->is_null() ? v : nullptr;
}

std::string str(const Json& v) {
    if (auto* s = v.as_string()) return *s;
    fail("invalid type, expected a string");
}

std::uint64_t u64(const Json& v) {
    if (auto n = v.as_u64()) return *n;
    fail("invalid type, expected u64");
}

bool boolean(const Json& v) {
    if (auto* b = v.as_bool()) return *b;
    fail("invalid type, expected a boolean");
}

Version version(const Json& v) {
    auto parsed = Version::parse(str(v));
    if (!parsed) fail(parsed.error().message());
    return *parsed;
}

template <typename T>
T get(const Json& v) {
    auto r = from_json<T>(v);
    if (!r) fail(r.error().message());
    return std::move(*r);
}

template <typename T, typename F>
JsonResult<T> guarded(F f) {
    try {
        return f();
    } catch (JsonError& e) {
        return std::unexpected(loa::Error(loa::ErrorCode::parse, std::move(e.message)));
    }
}

template <typename T>
constexpr bool is_optional = false;
template <typename T>
constexpr bool is_optional<std::optional<T>> = true;
template <typename T>
constexpr bool is_vector = false;
template <typename T>
constexpr bool is_vector<std::vector<T>> = true;

// A struct field: required unless optional (missing or null) or `defaulted` (may be missing).
template <typename S, typename M>
struct Field {
    std::string_view key;
    M S::*member;
    bool defaulted = false;
};
template <typename S, typename M>
constexpr Field<S, M> f(std::string_view key, M S::*member, bool defaulted = false) {
    return {key, member, defaulted};
}

// Each struct's serde name and fields, in key order.
template <typename S>
struct Shape;
template <>
struct Shape<Artifact> {
    static constexpr std::string_view what = "struct Artifact";
    static constexpr auto fields = std::tuple{f("name", &Artifact::name), f("url", &Artifact::url), f("size", &Artifact::size),
                                              f("checksum", &Artifact::checksum), f("format", &Artifact::format),
                                              f("signature_url", &Artifact::signature_url)};
};
template <>
struct Shape<Release> {
    static constexpr std::string_view what = "struct Release";
    static constexpr auto fields = std::tuple{f("product", &Release::product), f("version", &Release::version), f("notes", &Release::notes, true),
                                              f("published_at", &Release::published_at), f("artifact", &Release::artifact)};
};
template <>
struct Shape<RateLimit> {
    static constexpr std::string_view what = "struct RateLimit";
    static constexpr auto fields = std::tuple{f("remaining", &RateLimit::remaining), f("reset_unix", &RateLimit::reset_unix)};
};
template <>
struct Shape<CheckResult> {
    static constexpr std::string_view what = "struct CheckResult";
    static constexpr auto fields =
        std::tuple{f("check", &CheckResult::check), f("verdict", &CheckResult::verdict), f("details", &CheckResult::details)};
};
template <>
struct Shape<GateReport> {
    static constexpr std::string_view what = "struct GateReport";
    static constexpr auto fields = std::tuple{f("product", &GateReport::product), f("from", &GateReport::from), f("to", &GateReport::to),
                                              f("checks", &GateReport::checks)};
};
template <>
struct Shape<HeldUpdate> {
    static constexpr std::string_view what = "struct HeldUpdate";
    static constexpr auto fields =
        std::tuple{f("version", &HeldUpdate::version), f("report", &HeldUpdate::report), f("held_at_unix", &HeldUpdate::held_at_unix)};
};
template <>
struct Shape<Active> {
    static constexpr std::string_view what = "struct Active";
    static constexpr auto fields = std::tuple{f("current", &Active::current), f("previous", &Active::previous)};
};
template <>
struct Shape<PeerInfo> {
    static constexpr std::string_view what = "struct PeerInfo";
    static constexpr auto fields = std::tuple{f("node", &PeerInfo::node), f("name", &PeerInfo::name), f("app_version", &PeerInfo::app_version),
                                              f("alpns", &PeerInfo::alpns)};
};
template <>
struct Shape<ProtocolStatus> {
    static constexpr std::string_view what = "struct ProtocolStatus";
    static constexpr auto fields = std::tuple{f("family", &ProtocolStatus::family), f("shared", &ProtocolStatus::shared),
                                              f("local", &ProtocolStatus::local), f("peer", &ProtocolStatus::peer)};
};
template <>
struct Shape<PeerStanding> {
    static constexpr std::string_view what = "struct PeerStanding";
    static constexpr auto fields =
        std::tuple{f("node", &PeerStanding::node), f("name", &PeerStanding::name), f("app_version", &PeerStanding::app_version),
                   f("standing", &PeerStanding::standing), f("protocols", &PeerStanding::protocols), f("can_talk", &PeerStanding::can_talk)};
};

template <typename T>
Json enc(const T& v) {
    if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, bool> || std::is_same_v<T, std::uint64_t>) return Json(v);
    else if constexpr (std::is_same_v<T, std::uint32_t>) return Json(std::uint64_t{v});
    else if constexpr (std::is_same_v<T, Version>) return Json(v.to_string());
    else if constexpr (is_optional<T>) return v ? enc(*v) : Json();
    else if constexpr (is_vector<T>) {
        Array a;
        for (const auto& e : v) a.push_back(enc(e));
        return a;
    } else return to_json(v);
}

template <typename T>
T dec(const Json& v) {
    if constexpr (std::is_same_v<T, std::string>) return str(v);
    else if constexpr (std::is_same_v<T, std::uint64_t>) return u64(v);
    else if constexpr (std::is_same_v<T, std::uint32_t>) {
        const std::uint64_t n = u64(v);
        if (n > UINT32_MAX) fail("invalid value, expected u32");
        return static_cast<std::uint32_t>(n);
    } else if constexpr (std::is_same_v<T, bool>) return boolean(v);
    else if constexpr (std::is_same_v<T, Version>) return version(v);
    else if constexpr (is_vector<T>) {
        auto* a = v.as_array();
        if (!a) fail("invalid type, expected a sequence");
        T out;
        for (const auto& e : *a) out.push_back(dec<typename T::value_type>(e));
        return out;
    } else return get<T>(v);
}

template <typename S, typename M>
void dec_field(const Object& o, const Field<S, M>& field_, M& out) {
    if constexpr (is_optional<M>) {
        if (auto* x = optional(o, field_.key)) out = dec<typename M::value_type>(*x);
    } else if (field_.defaulted) {
        if (auto* x = field(o, field_.key)) out = dec<M>(*x);
    } else {
        out = dec<M>(required(o, field_.key));
    }
}

template <typename S>
Json enc_struct(const S& v) {
    Object o;
    std::apply([&](const auto&... f) { (o.emplace_back(std::string(f.key), enc(v.*f.member)), ...); }, Shape<S>::fields);
    return o;
}

template <typename S>
JsonResult<S> dec_struct(const Json& v) {
    return guarded<S>([&] {
        const Object& o = object(v, Shape<S>::what);
        S out;
        std::apply([&](const auto&... f) { (dec_field(o, f, out.*f.member), ...); }, Shape<S>::fields);
        return out;
    });
}

constexpr std::string_view GATE_CHECKS[] = {"tool_schemas", "session_format", "config_schema",
                                            "rpc_protocol", "contract_tests", "changelog"};
constexpr std::string_view FORMATS[] = {"tar_gz", "zip", "npm_tarball", "raw"};

} // namespace

Json to_json(const ProductKind& v) {
    switch (v.kind) {
    case ProductKind::Kind::App: return Object{{"type", "app"}};
    case ProductKind::Kind::Omp: return Object{{"type", "omp"}};
    case ProductKind::Kind::Harness: return Object{{"type", "harness"}, {"harness", v.harness}};
    }
    return {};
}

Json to_json(const Checksum& v) {
    return Object{{"algorithm", v.algorithm == Checksum::Algorithm::Sha256 ? "sha256" : "sha512"}, {"hex", v.hex}};
}

Json to_json(ArchiveFormat v) { return Json(FORMATS[static_cast<int>(v)]); }

Json to_json(GateCheck v) { return Json(GATE_CHECKS[static_cast<int>(v)]); }

Json to_json(Verdict v) { return Json(v == Verdict::Pass ? "pass" : "harmful"); }

Json to_json(const Standing& v) {
    switch (v.kind) {
    case Standing::Kind::Current: return Object{{"kind", "current"}};
    case Standing::Kind::Behind:
        return Object{{"kind", "behind"}, {"majors", v.majors}, {"minors", v.minors}, {"patches", v.patches}};
    case Standing::Kind::Ahead: return Object{{"kind", "ahead"}};
    case Standing::Kind::Unknown: return Object{{"kind", "unknown"}};
    }
    return {};
}

template <>
JsonResult<ProductKind> from_json<ProductKind>(const Json& v) {
    return guarded<ProductKind>([&] {
        const Object& o = object(v, "enum ProductKind");
        std::string type = str(required(o, "type"));
        if (type == "app") return ProductKind{ProductKind::Kind::App, {}};
        if (type == "omp") return ProductKind{ProductKind::Kind::Omp, {}};
        if (type == "harness") return ProductKind{ProductKind::Kind::Harness, str(required(o, "harness"))};
        fail("unknown variant `" + type + "`, expected one of `app`, `omp`, `harness`");
    });
}

template <>
JsonResult<Checksum> from_json<Checksum>(const Json& v) {
    return guarded<Checksum>([&] {
        const Object& o = object(v, "enum Checksum");
        std::string algorithm = str(required(o, "algorithm"));
        Checksum out;
        if (algorithm == "sha256") out.algorithm = Checksum::Algorithm::Sha256;
        else if (algorithm == "sha512") out.algorithm = Checksum::Algorithm::Sha512;
        else fail("unknown variant `" + algorithm + "`, expected `sha256` or `sha512`");
        out.hex = str(required(o, "hex"));
        return out;
    });
}

template <>
JsonResult<ArchiveFormat> from_json<ArchiveFormat>(const Json& v) {
    return guarded<ArchiveFormat>([&] {
        std::string s = str(v);
        for (int i = 0; i < 4; ++i)
            if (s == FORMATS[i]) return static_cast<ArchiveFormat>(i);
        fail("unknown variant `" + s + "`");
    });
}

template <>
JsonResult<GateCheck> from_json<GateCheck>(const Json& v) {
    return guarded<GateCheck>([&] {
        std::string s = str(v);
        for (int i = 0; i < 6; ++i)
            if (s == GATE_CHECKS[i]) return static_cast<GateCheck>(i);
        fail("unknown variant `" + s + "`");
    });
}

template <>
JsonResult<Verdict> from_json<Verdict>(const Json& v) {
    return guarded<Verdict>([&] {
        std::string s = str(v);
        if (s == "pass") return Verdict::Pass;
        if (s == "harmful") return Verdict::Harmful;
        fail("unknown variant `" + s + "`, expected `pass` or `harmful`");
    });
}

template <>
JsonResult<Standing> from_json<Standing>(const Json& v) {
    return guarded<Standing>([&] {
        const Object& o = object(v, "enum Standing");
        std::string kind = str(required(o, "kind"));
        Standing out;
        if (kind == "current") out.kind = Standing::Kind::Current;
        else if (kind == "ahead") out.kind = Standing::Kind::Ahead;
        else if (kind == "unknown") out.kind = Standing::Kind::Unknown;
        else if (kind == "behind") {
            out.kind = Standing::Kind::Behind;
            out.majors = u64(required(o, "majors"));
            out.minors = u64(required(o, "minors"));
            out.patches = u64(required(o, "patches"));
        } else fail("unknown variant `" + kind + "`, expected one of `current`, `behind`, `ahead`, `unknown`");
        return out;
    });
}

#define LOA_JSON_STRUCT(T)                                                                                             \
    Json to_json(const T& v) { return enc_struct(v); }                                                                \
    template <>                                                                                                        \
    JsonResult<T> from_json<T>(const Json& v) {                                                                        \
        return dec_struct<T>(v);                                                                                       \
    }
LOA_JSON_STRUCT(Artifact)
LOA_JSON_STRUCT(Release)
LOA_JSON_STRUCT(RateLimit)
LOA_JSON_STRUCT(CheckResult)
LOA_JSON_STRUCT(GateReport)
LOA_JSON_STRUCT(HeldUpdate)
LOA_JSON_STRUCT(Active)
LOA_JSON_STRUCT(PeerInfo)
LOA_JSON_STRUCT(ProtocolStatus)
LOA_JSON_STRUCT(PeerStanding)
#undef LOA_JSON_STRUCT

} // namespace loa::settings
