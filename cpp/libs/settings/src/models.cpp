// Selectors, omp's config.yml and models.yml editors, credential sources, RPC frames, agents.

#include "loa/settings/models.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ranges>
#include <set>

namespace loa::settings::omp {
namespace {

std::unexpected<Error> invalid(std::string_view field, std::string reason) {
    return fail(Errc::invalid_argument, std::string(field) + ": " + std::move(reason));
}
bool alnum(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}
bool has_control(std::string_view s) {
    return std::ranges::any_of(s, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
}
template <class List>
bool contains(const List& list, std::string_view s) {
    return std::ranges::find(list, s) != std::ranges::end(list);
}
json::Value strings(std::span<const std::string> items) { return json::Array(items.begin(), items.end()); }
std::vector<std::string> strings_of(const json::Value* v) {
    std::vector<std::string> out;
    if (v && v->as_string()) out.push_back(*v->as_string());
    if (v && v->as_array())
        for (const auto& e : *v->as_array())
            if (e.as_string()) out.push_back(*e.as_string());
    return out;
}
// The value at `p`, read as `T` when it has that shape.
template <class T>
std::optional<T> read(const json::Value* v) {
    if (!v) return std::nullopt;
    auto r = from_json<T>(*v);
    return r ? std::optional<T>(std::move(*r)) : std::nullopt;
}

// Splits a comma separated candidate list into selectors.
Result<std::vector<Selector>> selectors(std::string_view text) {
    std::vector<Selector> out;
    while (true) {
        auto comma = text.find(',');
        if (auto part = text.substr(0, comma); !trim(part).empty()) {
            auto s = Selector::parse(part);
            if (!s) return std::unexpected(std::move(s.error()));
            out.push_back(std::move(*s));
        }
        if (comma == text.npos) return out;
        text.remove_prefix(comma + 1);
    }
}
std::string join(std::span<const Selector> list, std::string_view sep) {
    std::string out;
    for (const auto& s : list) out += (out.empty() ? "" : std::string(sep)) + s.to_string();
    return out;
}

Result<std::pair<runtime::fs::Snapshot, YamlDoc>> load_yaml(const std::filesystem::path& path) {
    auto file = runtime::fs::Snapshot::load(path);
    if (!file) return fail(Errc::io, "reading " + path.string() + ": " + file.error().msg);
    auto doc = YamlDoc::parse(file->contents().value_or(""), path.string());
    if (!doc) return std::unexpected(std::move(doc.error()));
    return std::pair{std::move(*file), std::move(*doc)};
}
Result<> save_snapshot(runtime::fs::Snapshot& file, const std::string& text) {
    auto saved = file.save(text);
    if (!saved) return fail(Errc::io, "writing " + file.path().string() + ": " + saved.error().msg);
    if (!*saved) return fail(Errc::conflict, file.path().string() + " changed on disk since it was loaded");
    return {};
}

} // namespace

// ---- selectors ----

bool is_kind_role(std::string_view role) noexcept { return contains(KIND_ROLES, role); }

Result<> validate_role_name(std::string_view role) {
    if (role.empty() || !std::ranges::all_of(role, [](char c) { return alnum(c) || c == '_' || c == '-'; }))
        return invalid("role", "`" + std::string(role) + "` must be letters, digits, `_` or `-`");
    return {};
}

Result<Selector> Selector::parse(std::string_view text) {
    text = trim(text);
    if (text.empty()) return invalid("selector", "empty selector");
    Selector s;
    if (auto colon = text.rfind(':'); colon != text.npos && contains(THINKING_LEVELS, text.substr(colon + 1))) {
        s.thinking = std::string(text.substr(colon + 1));
        text = text.substr(0, colon);
    }
    s.role = text.starts_with('@');
    s.name = std::string(s.role ? text.substr(1) : text);
    if (auto ok = s.validate(); !ok) return std::unexpected(std::move(ok.error()));
    return s;
}

Result<> Selector::validate() const {
    if (role)
        if (auto ok = validate_role_name(name); !ok) return ok;
    if (name.empty() || has_control(name) || name.find_first_of(" \t\n,") != name.npos)
        return invalid("selector", "`" + name + "` must be non-empty without spaces or commas");
    if (thinking && !contains(THINKING_LEVELS, *thinking)) return invalid("selector", "unknown thinking level `" + *thinking + "`");
    return {};
}

std::string Selector::to_string() const { return (role ? "@" : "") + name + (thinking ? ":" + *thinking : ""); }

std::optional<ModelRef> ModelRef::parse(std::string_view selector) {
    auto slash = selector.find('/');
    if (slash == selector.npos || slash == 0 || slash + 1 == selector.size()) return std::nullopt;
    return ModelRef{std::string(selector.substr(0, slash)), std::string(selector.substr(slash + 1))};
}

bool glob_match(std::string_view p, std::string_view t) noexcept {
    if (p.empty()) return t.empty();
    if (p[0] == '*') return glob_match(p.substr(1), t) || (!t.empty() && glob_match(p, t.substr(1)));
    return !t.empty() && (p[0] == '?' || p[0] == t[0]) && glob_match(p.substr(1), t.substr(1));
}

bool pattern_matches(std::string_view pattern, std::string_view provider, std::string_view id) {
    const std::string selector = std::string(provider) + "/" + std::string(id);
    return pattern == selector || pattern == id || glob_match(pattern, selector) || (pattern.find('/') == pattern.npos && glob_match(pattern, id));
}

// ---- config.yml ----

namespace {
struct ScopedKey {
    std::string_view key, value_key;
};
constexpr std::array<ScopedKey, 3> SCOPED = {{{"enabledModels", "models"}, {"enabledProviders", "providers"}, {"disabledProviders", "providers"}}};
constexpr std::string_view PROVIDER_ORDER = "modelProviderOrder";

Result<> entry_value(std::string_view field, std::string_view v) {
    if (trim(v).empty() || has_control(v) || v != trim(v)) return invalid(field, "`" + std::string(v) + "` is not a valid entry");
    return {};
}
} // namespace

Result<ChainKey> ChainKey::parse(std::string_view text) {
    ChainKey key{Kind::Role, std::string(text)};
    if (text.ends_with("/*")) key = {Kind::Provider, std::string(text.substr(0, text.size() - 2))};
    else if (text.find('/') != text.npos) key.kind = Kind::Model;
    if (auto ok = key.validate(); !ok) return std::unexpected(std::move(ok.error()));
    return key;
}

Result<> ChainKey::validate() const {
    if (kind == Kind::Role) return validate_role_name(value);
    if (value.empty() || has_control(value) || value.find_first_of(" \t,") != value.npos)
        return invalid("fallback chain key", "`" + value + "` is not a selector");
    return {};
}

Result<OmpConfig> OmpConfig::load(const std::filesystem::path& path) {
    auto loaded = load_yaml(path);
    if (!loaded) return std::unexpected(std::move(loaded.error()));
    return OmpConfig(std::move(loaded->second), std::move(loaded->first));
}

Result<> OmpConfig::save() {
    if (auto ok = save_snapshot(file_, doc_.text()); !ok) return ok;
    touched_.clear();
    return {};
}

Result<> OmpConfig::validate(const Validator& validator) const {
    std::vector<std::pair<std::string, json::Value>> expected;
    for (const auto& path : touched_) {
        std::vector<std::string_view> refs(path.begin(), path.end());
        std::string dotted;
        for (const auto& k : path) dotted += (dotted.empty() ? "" : ".") + k;
        const json::Value* v = doc_.get(refs);
        expected.emplace_back(std::move(dotted), v ? *v : json::Value());
    }
    return validator.config(doc_.text(), std::move(expected));
}

Result<> OmpConfig::set(Path path, json::Value value) {
    if (auto ok = doc_.set(path, std::move(value)); !ok) return ok;
    // omp reads records (modelRoles, retry.fallbackChains) and arrays as one setting.
    std::vector<std::string> setting{std::string(path[0])};
    if (path.size() >= 2 && path[0] == "retry") setting.emplace_back(path[1]);
    if (std::ranges::find(touched_, setting) == touched_.end()) touched_.push_back(std::move(setting));
    return {};
}

Result<bool> OmpConfig::remove(Path path) {
    auto removed = doc_.remove(path);
    if (removed && *removed) {
        std::vector<std::string> setting{std::string(path[0])};
        if (path.size() >= 2 && path[0] == "retry") setting.emplace_back(path[1]);
        if (std::ranges::find(touched_, setting) == touched_.end()) touched_.push_back(std::move(setting));
    }
    return removed;
}

Result<std::vector<RoleAssignment>> OmpConfig::model_roles() const {
    std::vector<RoleAssignment> out;
    const json::Value* map = doc_.get({"modelRoles"});
    if (!map || !map->as_object()) return out;
    for (const auto& [role, v] : *map->as_object()) {
        if (!v.as_string()) continue;
        auto candidates = selectors(*v.as_string());
        if (!candidates) return std::unexpected(std::move(candidates.error()));
        out.push_back({role, std::move(*candidates)});
    }
    return out;
}

Result<std::optional<RoleAssignment>> OmpConfig::model_role(std::string_view role) const {
    auto roles = model_roles();
    if (!roles) return std::unexpected(std::move(roles.error()));
    for (auto& r : *roles)
        if (r.role == role) return std::optional(std::move(r));
    return std::optional<RoleAssignment>();
}

Result<> OmpConfig::set_model_role(std::string_view role, std::span<const Selector> candidates) {
    if (auto ok = validate_role_name(role); !ok) return ok;
    if (candidates.empty()) return invalid("modelRoles", "a role needs at least one model; clear it instead");
    for (const auto& c : candidates) {
        if (auto ok = c.validate(); !ok) return ok;
        if (is_kind_role(role) && c.thinking) return invalid("modelRoles", "`" + std::string(role) + "` selects a runner and takes no thinking suffix");
    }
    const std::array<std::string_view, 2> path = {"modelRoles", role};
    return set(path, join(candidates, ","));
}

Result<bool> OmpConfig::clear_model_role(std::string_view role) {
    const std::array<std::string_view, 2> path = {"modelRoles", role};
    return remove(path);
}

Result<std::vector<FallbackChain>> OmpConfig::fallback_chains() const {
    std::vector<FallbackChain> out;
    const json::Value* map = doc_.get({"retry", "fallbackChains"});
    if (!map || !map->as_object()) return out;
    for (const auto& [k, v] : *map->as_object()) {
        if (!v.as_string() && !v.as_array()) continue;
        FallbackChain chain;
        for (const auto& s : strings_of(&v)) {
            auto sel = Selector::parse(s);
            if (!sel) return std::unexpected(std::move(sel.error()));
            chain.fallbacks.push_back(std::move(*sel));
        }
        auto key = ChainKey::parse(k);
        if (!key) return std::unexpected(std::move(key.error()));
        chain.key = std::move(*key);
        out.push_back(std::move(chain));
    }
    return out;
}

Result<> OmpConfig::set_fallback_chain(const ChainKey& key, std::span<const Selector> fallbacks) {
    if (auto ok = key.validate(); !ok) return ok;
    json::Array values;
    for (const auto& f : fallbacks) {
        if (auto ok = f.validate(); !ok) return ok;
        values.emplace_back(f.to_string());
    }
    const std::string k = key.yaml_key();
    const std::array<std::string_view, 3> path = {"retry", "fallbackChains", k};
    return set(path, std::move(values));
}

Result<bool> OmpConfig::clear_fallback_chain(const ChainKey& key) {
    const std::string k = key.yaml_key();
    const std::array<std::string_view, 3> path = {"retry", "fallbackChains", k};
    return remove(path);
}

std::vector<ScopedEntry> OmpConfig::scoped_list(ScopedList list) const {
    std::vector<ScopedEntry> out;
    const json::Value* items = doc_.get({SCOPED[static_cast<std::size_t>(list)].key});
    if (!items || !items->as_array()) return out;
    for (const auto& item : *items->as_array()) {
        if (item.as_string()) {
            out.push_back({*item.as_string(), {}, {}});
            continue;
        }
        ScopedEntry e;
        for (auto k : {"path", "paths", "pathPrefix", "pathPrefixes"}) std::ranges::move(strings_of(item.find(k)), std::back_inserter(e.paths));
        for (auto k : {"models", "providers", "values", "items", "patterns"}) std::ranges::move(strings_of(item.find(k)), std::back_inserter(e.values));
        if (!e.paths.empty() && !e.values.empty()) out.push_back(std::move(e));
    }
    return out;
}

Result<> OmpConfig::set_scoped_list(ScopedList list, std::span<const ScopedEntry> entries) {
    const auto& meta = SCOPED[static_cast<std::size_t>(list)];
    const std::array<std::string_view, 1> path = {meta.key};
    if (entries.empty()) return remove(path).transform([](bool) {});
    json::Array items;
    for (const auto& e : entries) {
        if (e.everywhere()) {
            if (auto ok = entry_value(meta.key, e.value); !ok) return ok;
            items.emplace_back(e.value);
            continue;
        }
        if (e.values.empty()) return invalid(meta.key, "a path scoped entry needs at least one path and one value");
        for (const auto* l : {&e.paths, &e.values})
            for (const auto& v : *l)
                if (auto ok = entry_value(meta.key, v); !ok) return ok;
        json::Object o;
        if (e.paths.size() == 1) o.emplace_back("path", e.paths[0]);
        else o.emplace_back("paths", strings(e.paths));
        o.emplace_back(std::string(meta.value_key), strings(e.values));
        items.emplace_back(std::move(o));
    }
    return set(path, std::move(items));
}

std::vector<std::string> OmpConfig::provider_order() const { return strings_of(doc_.get({PROVIDER_ORDER})); }

Result<> OmpConfig::set_provider_order(std::span<const std::string> providers) {
    const std::array<std::string_view, 1> path = {PROVIDER_ORDER};
    if (providers.empty()) return remove(path).transform([](bool) {});
    std::set<std::string_view> seen;
    for (const auto& p : providers) {
        if (auto ok = entry_value(PROVIDER_ORDER, p); !ok) return ok;
        if (!seen.insert(p).second) return invalid(PROVIDER_ORDER, "`" + p + "` is listed twice");
    }
    return set(path, strings(providers));
}

// ---- models.yml ----

bool is_env_var_name(std::string_view n) noexcept {
    auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    return !n.empty() && (upper(n[0]) || n[0] == '_') && std::ranges::all_of(n, [&](char c) { return upper(c) || (c >= '0' && c <= '9') || c == '_'; });
}
bool is_provider_id(std::string_view id) noexcept {
    return !id.empty() && std::ranges::all_of(id, [](char c) { return alnum(c) || c == '-' || c == '_' || c == '.'; });
}

namespace {
Result<> single_line(std::string_view field, std::string_view s) {
    if (trim(s).empty() || has_control(s)) return invalid(field, "must be a non-empty single line");
    return {};
}
Result<json::Value> count(std::string_view field, std::uint64_t n) {
    if (n == 0 || n > (std::uint64_t{1} << 53)) return invalid(field, "must be a positive integer");
    return json::Value(static_cast<std::int64_t>(n));
}
Result<json::Value> cost_yaml(const ModelCost& c) {
    json::Object o;
    const json::Value all = settings::to_json(c);
    for (const auto& [k, v] : *all.as_object()) {
        double d = v.as_f64().value_or(0);
        if (!std::isfinite(d) || d < 0) return invalid("cost." + k, "must be a non-negative number");
        o.emplace_back(k, std::trunc(d) == d && d < 9e15 ? json::Value(static_cast<std::int64_t>(d)) : json::Value(d));
    }
    return json::Value(std::move(o));
}
Result<json::Value> modalities(const std::vector<Modality>& m) {
    if (!contains(m | std::views::transform([](Modality x) { return name_of(x); }), "text")) return invalid("input", "must include text");
    json::Array out;
    for (Modality x : m)
        if (!contains(out | std::views::transform([](const json::Value& v) { return *v.as_string(); }), name_of(x))) out.emplace_back(name_of(x));
    return json::Value(std::move(out));
}
Result<json::Value> model_yaml(const CustomModel& m) {
    if (auto ok = single_line("models[].id", m.id); !ok) return std::unexpected(ok.error());
    if (m.name)
        if (auto ok = single_line("models[].name", *m.name); !ok) return std::unexpected(ok.error());
    if (m.api && !contains(APIS, *m.api)) return invalid("api", "`" + *m.api + "` is not an api omp knows");
    json::Object o = *settings::to_json(m).as_object();
    for (auto& [k, v] : o) {
        Result<json::Value> checked = v;
        if (k == "input") checked = modalities(*m.input);
        else if (k == "contextWindow" || k == "maxTokens") checked = count(k, *v.as_u64());
        else if (k == "cost") checked = cost_yaml(*m.cost);
        if (!checked) return checked;
        v = std::move(*checked);
    }
    return json::Value(std::move(o));
}
YmlProvider read_provider(std::string_view id, const json::Value& v) {
    YmlProvider e{.id = std::string(id)};
    e.base_url = read<std::string>(v.find("baseUrl"));
    e.api = read<std::string>(v.find("api"));
    if (auto key = read<std::string>(v.find("apiKey"))) {
        e.api_key = key->starts_with('!') ? KeyKind::Command : is_env_var_name(*key) ? KeyKind::EnvVar : KeyKind::Literal;
        if (e.api_key == KeyKind::EnvVar) e.api_key_env = *key;
    }
    e.auth = read<AuthMode>(v.find("auth"));
    e.auth_header = read<bool>(v.find("authHeader"));
    if (const auto* d = v.find("discovery")) e.discovery = read<std::string>(d->find("type"));
    if (const auto* ms = v.find("models"); ms && ms->as_array())
        for (const auto& m : *ms->as_array())
            if (auto model = read<CustomModel>(&m)) e.models.push_back(std::move(*model));
    if (const auto* os = v.find("modelOverrides"); os && os->as_object()) {
        for (const auto& [model, o] : *os->as_object()) {
            ModelOverrides r{read<std::string>(o.find("name")), read<std::uint64_t>(o.find("contextWindow")),
                             read<std::uint64_t>(o.find("maxContextWindow")), read<std::uint64_t>(o.find("maxTokens")),
                             read<bool>(o.find("reasoning")), read<std::vector<Modality>>(o.find("input")),
                             read<std::string>(o.find("contextPromotionTarget")), read<std::string>(o.find("compactionModel")),
                             read<bool>(o.find("preferWebsockets")), read<ModelCost>(o.find("cost")), {}};
            if (o.as_object())
                for (const auto& [k, _] : *o.as_object())
                    if (!parse_name<OverrideKey>(k)) r.other.push_back(k);
            e.overrides.emplace_back(model, std::move(r));
        }
    }
    return e;
}
} // namespace

Result<ModelsYml> ModelsYml::load(const std::filesystem::path& path) {
    auto loaded = load_yaml(path);
    if (!loaded) return std::unexpected(std::move(loaded.error()));
    return ModelsYml(std::move(loaded->second), std::move(loaded->first));
}

Result<> ModelsYml::save() { return save_snapshot(file_, doc_.text()); }

std::vector<YmlProvider> ModelsYml::providers() const {
    std::vector<YmlProvider> out;
    if (const auto* map = doc_.get({"providers"}); map && map->as_object())
        for (const auto& [id, v] : *map->as_object()) out.push_back(read_provider(id, v));
    return out;
}

std::optional<YmlProvider> ModelsYml::provider(std::string_view id) const {
    const auto* v = doc_.get({"providers", id});
    return v ? std::optional(read_provider(id, *v)) : std::nullopt;
}

Result<> ModelsYml::set_custom_provider(const ProviderEdit& p) {
    if (!is_provider_id(p.id)) return invalid("provider id", "`" + p.id + "` must be letters, digits, `-`, `_` or `.`");
    if (p.base_url && (!single_line("baseUrl", *p.base_url) || !(p.base_url->starts_with("http://") || p.base_url->starts_with("https://"))))
        return invalid("baseUrl", "must be an http or https URL");
    if (p.api && !contains(APIS, *p.api)) return invalid("api", "`" + *p.api + "` is not an api omp knows");
    if (p.discovery && !contains(DISCOVERY_TYPES, *p.discovery)) return invalid("discovery", "`" + *p.discovery + "` is not a discovery type omp knows");
    std::optional<json::Value> key;
    if (p.api_key && !p.api_key->empty()) {
        std::string_view k = trim(*p.api_key);
        if (k.starts_with('!')) {
            if (trim(k.substr(1)).empty() || has_control(k)) return invalid("apiKey", "a key command is one non-empty line");
            key = "!" + std::string(trim(k.substr(1)));
        } else if (!is_env_var_name(k)) {
            return invalid("apiKey", "an environment variable name is upper case letters, digits and `_`");
        } else {
            key = std::string(k);
        }
    }
    json::Array models;
    for (const auto& m : p.models) {
        auto y = model_yaml(m);
        if (!y) return std::unexpected(std::move(y.error()));
        models.push_back(std::move(*y));
    }
    auto str = [](const std::optional<std::string>& s) { return s ? std::optional<json::Value>(*s) : std::nullopt; };
    const std::vector<std::pair<std::string_view, std::optional<json::Value>>> fields = {
        {"baseUrl", str(p.base_url)},
        {"api", str(p.api)},
        {"auth", p.auth ? std::optional<json::Value>(name_of(*p.auth)) : std::nullopt},
        {"authHeader", p.auth_header ? std::optional<json::Value>(*p.auth_header) : std::nullopt},
        {"discovery", p.discovery ? std::optional<json::Value>(json::Object{{"type", *p.discovery}}) : std::nullopt},
        {"models", models.empty() ? std::nullopt : std::optional<json::Value>(std::move(models))},
    };
    YamlDoc next = doc_;
    auto put = [&](std::string_view k, std::optional<json::Value> v) -> Result<> {
        const std::array<std::string_view, 3> path = {"providers", p.id, k};
        return v ? next.set(path, std::move(*v)) : next.remove(path).transform([](bool) {});
    };
    for (const auto& [k, v] : fields)
        if (auto ok = put(k, v); !ok) return ok;
    if (p.api_key)
        if (auto ok = put("apiKey", key); !ok) return ok;
    doc_ = std::move(next);
    return {};
}

Result<bool> ModelsYml::remove_provider(std::string_view id) { return doc_.remove({"providers", id}); }

Result<> ModelsYml::set_override(std::string_view provider, std::string_view model, OverrideKey key, const OverrideValue& value) {
    if (!is_provider_id(provider)) return invalid("provider id", "`" + std::string(provider) + "` must be letters, digits, `-`, `_` or `.`");
    if (auto ok = single_line("model id", model); !ok) return ok;
    const std::string_view field = name_of(key);
    auto yaml = std::visit(
        [&](const auto& v) -> Result<json::Value> {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::same_as<T, std::string>) return single_line(field, v).transform([&] { return json::Value(v); });
            else if constexpr (std::same_as<T, std::uint64_t>) return count(field, v);
            else if constexpr (std::same_as<T, bool>) return json::Value(v);
            else if constexpr (std::same_as<T, ModelCost>) return cost_yaml(v);
            else return modalities(v);
        },
        value);
    if (!yaml) return std::unexpected(std::move(yaml.error()));
    YamlDoc next = doc_;
    if (auto ok = next.set({"providers", provider, "modelOverrides", model, field}, std::move(*yaml)); !ok) return ok;
    doc_ = std::move(next);
    return {};
}

Result<bool> ModelsYml::clear_override(std::string_view provider, std::string_view model, OverrideKey key) {
    return doc_.remove({"providers", provider, "modelOverrides", model, name_of(key)});
}

// ---- credential sources ----

bool env_present(std::string_view name) {
    const char* v = std::getenv(std::string(name).c_str());
    return v && *v;
}

KeySource credential_source(const ModelsYml& models, std::string_view provider, std::span<const std::string_view> env_names, const EnvPresence& env) {
    if (auto p = models.provider(provider); p && p->api_key) {
        switch (*p->api_key) {
        case KeyKind::EnvVar: return {KeySource::Kind::ConfigEnvironment, p->api_key_env};
        case KeyKind::Command: return {KeySource::Kind::SecretCommand, {}};
        case KeyKind::Literal: return {KeySource::Kind::ConfigEntry, {}};
        }
    }
    for (auto name : env_names)
        if (env(name)) return {KeySource::Kind::Environment, std::string(name)};
    return {};
}

std::string key_instructions(std::string_view provider, const KeySource& source, std::span<const std::string_view> env_names) {
    using K = KeySource::Kind;
    switch (source.kind) {
    case K::SecretCommand:
        return "Configured through an omp models.yml secret command. Manage the credential with the command's own secret manager; omp runs it when making a request.";
    case K::ConfigEnvironment: return "Configured through models.yml: set " + source.name + " in your shell or an omp .env file before starting omp.";
    case K::ConfigEntry:
        return "Configured in omp models.yml. For safer storage, replace the inline value with an environment variable name or a !secret command.";
    case K::Environment: return "Configured through " + source.name + ". Manage it in your shell or an omp .env file; restart omp to pick up changes.";
    case K::NotConfigured: break;
    }
    std::string names;
    for (auto n : env_names) names += (names.empty() ? "" : " or ") + std::string(n);
    const std::string tail = "configure providers." + std::string(provider) +
                             ".apiKey in omp models.yml as an environment variable name or !secret command. Never paste a key into this app.";
    return names.empty() ? "Use omp's own login or " + tail : "Set " + names + " in your shell or an omp .env file, or " + tail;
}

std::span<const std::string_view> builtin_environment_names(std::string_view provider) noexcept {
    struct Row {
        std::string_view provider;
        std::array<std::string_view, 2> names;
        std::size_t n;
    };
    static constexpr Row TABLE[] = {
        {"anthropic", {"ANTHROPIC_OAUTH_TOKEN", "ANTHROPIC_API_KEY"}, 2}, {"openai", {"OPENAI_API_KEY"}, 1},
        {"openai-codex", {"OPENAI_CODEX_OAUTH_TOKEN"}, 1}, {"google", {"GEMINI_API_KEY"}, 1}, {"groq", {"GROQ_API_KEY"}, 1},
        {"openrouter", {"OPENROUTER_API_KEY"}, 1}, {"mistral", {"MISTRAL_API_KEY"}, 1}, {"xai", {"XAI_API_KEY"}, 1},
        {"deepseek", {"DEEPSEEK_API_KEY"}, 1}, {"together", {"TOGETHER_API_KEY"}, 1}, {"fireworks", {"FIREWORKS_API_KEY"}, 1},
        {"cerebras", {"CEREBRAS_API_KEY"}, 1}, {"ollama", {"OLLAMA_API_KEY"}, 1}, {"lm-studio", {"LM_STUDIO_API_KEY"}, 1},
        {"llama.cpp", {"LLAMA_CPP_API_KEY"}, 1}, {"litellm", {"LITELLM_API_KEY"}, 1}, {"bifrost", {"BIFROST_API_KEY"}, 1},
        {"typesafe", {"TYPESAFE_API_KEY"}, 1}, {"azure", {"AZURE_OPENAI_API_KEY"}, 1}, {"github-copilot", {"COPILOT_GITHUB_TOKEN"}, 1},
        {"cursor", {"CURSOR_ACCESS_TOKEN"}, 1}, {"zai", {"ZAI_API_KEY"}, 1}, {"moonshot", {"MOONSHOT_API_KEY", "KIMI_API_KEY"}, 2},
        {"minimax", {"MINIMAX_API_KEY"}, 1}, {"huggingface", {"HUGGINGFACE_HUB_TOKEN", "HF_TOKEN"}, 2},
        {"amazon-bedrock", {"AWS_BEARER_TOKEN_BEDROCK"}, 1}, {"google-vertex", {"GOOGLE_CLOUD_API_KEY"}, 1},
    };
    for (const Row& r : TABLE)
        if (r.provider == provider) return {r.names.data(), r.n};
    return {};
}

// ---- RPC frames ----

namespace {
constexpr std::array<std::string_view, 4> METHODS = {"open_url", "notify", "input", "cancel"};
}

Result<LoginUiRequest> login_ui_request(const json::Value& frame) {
    const auto* method = frame.find("method");
    auto as = [&]<class T>() -> Result<LoginUiRequest> { return from_json<T>(frame).transform([](T v) { return LoginUiRequest(std::move(v)); }); };
    const std::string m = method && method->as_string() ? *method->as_string() : "";
    if (m == METHODS[0]) return as.template operator()<OpenUrl>();
    if (m == METHODS[1]) return as.template operator()<Notify>();
    if (m == METHODS[2]) return as.template operator()<Input>();
    if (m == METHODS[3]) return as.template operator()<Cancel>();
    return fail(Errc::parse, "login UI request: unknown method `" + m + "`");
}

json::Value to_json(const LoginUiRequest& request) {
    json::Value out = std::visit([](const auto& r) { return settings::to_json(r); }, request);
    out.as_object()->insert(out.as_object()->begin(), {"method", std::string(METHODS[request.index()])});
    return out;
}

json::Value to_json(const UiResponse& r) {
    if (r.value) return json::Object{{"id", r.id}, {"value", *r.value}};
    return json::Object{{"id", r.id}, {"cancelled", true}};
}

Result<UiResponse> ui_response(const json::Value& v) {
    const auto* id = v.find("id");
    if (!id || !id->as_string()) return fail(Errc::parse, "UI response: missing `id`");
    if (const auto* value = v.find("value"); value && value->as_string()) return UiResponse{*id->as_string(), *value->as_string()};
    if (const auto* c = v.find("cancelled"); c && c->as_bool()) return UiResponse{*id->as_string(), std::nullopt};
    return fail(Errc::parse, "UI response: neither `value` nor `cancelled`");
}

// ---- agents ----

std::optional<std::string> Agent::str(std::string_view key) const {
    const auto* v = front_.get({key});
    return v && v->as_string() ? std::optional(*v->as_string()) : std::nullopt;
}

std::optional<std::vector<std::string>> Agent::list(std::string_view key) const {
    const auto* v = front_.get({key});
    if (!v || !(v->as_string() || v->as_array())) return std::nullopt;
    return strings_of(v);
}

Result<> Agent::set(std::string_view key, std::optional<std::vector<std::string>> value) {
    if (!value) return front_.remove({key}).transform([](bool) {});
    if (key == "model" && value->size() == 1) return front_.set({key}, (*value)[0]);
    return front_.set({key}, strings(*value));
}

Result<Agent> Agent::create(std::string_view name, std::string_view description) {
    auto front = YamlDoc::parse("", "agent");
    Agent a("---\n", "---\n", false, std::move(*front), {});
    if (auto ok = a.set("name", std::string(name)); !ok) return std::unexpected(ok.error());
    if (auto ok = a.set("description", std::string(description)); !ok) return std::unexpected(ok.error());
    return a;
}

namespace {
std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    for (std::size_t at = 0; (at = s.find(from, at)) != s.npos; at += to.size()) s.replace(at, from.size(), to);
    return s;
}
} // namespace

std::string Agent::to_text() const { return open_ + (crlf_ ? replace_all(front_.text(), "\n", "\r\n") : front_.text()) + close_ + body_; }

Result<Agent> Agent::parse(std::string_view text) {
    std::size_t pos = 0;
    auto next = [&]() -> std::optional<std::string_view> {
        if (pos >= text.size()) return std::nullopt;
        auto nl = text.find('\n', pos);
        auto end = nl == text.npos ? text.size() : nl + 1;
        auto line = text.substr(pos, end - pos);
        pos = end;
        return line;
    };
    auto is_fence = [](std::string_view l) { return trim(l) == "---"; };
    auto open = next();
    if (!open || !is_fence(*open)) return fail(Errc::parse, "agent file: the first line must be `---`");
    std::string front;
    std::optional<std::string_view> close;
    while (auto line = next()) {
        if (is_fence(*line)) {
            close = line;
            break;
        }
        front += *line;
    }
    if (!close) return fail(Errc::parse, "agent file: the frontmatter is not closed by a `---` line");
    const bool crlf = open->ends_with("\r\n");
    auto doc = YamlDoc::parse(crlf ? replace_all(front, "\r\n", "\n") : front, "agent frontmatter");
    if (!doc) return std::unexpected(std::move(doc.error()));
    return Agent(std::string(*open), std::string(*close), crlf, std::move(*doc), std::string(text.substr(pos)));
}

namespace {
std::optional<std::string> name_problem(std::string_view name) {
    if (name.empty()) return "is required";
    if (name.size() > 64) return "must be at most 64 characters";
    if (name.front() == '.') return "must not start with '.'";
    if (!std::ranges::all_of(name, [](char c) { return alnum(c) || c == '-' || c == '_' || c == '.'; }))
        return "may only contain ASCII letters, digits, '-', '_' and '.'";
    return std::nullopt;
}
bool present(const std::filesystem::path& p) {
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::symlink_status(p, ec));
}
std::unexpected<Error> io(const std::filesystem::path& p, std::error_code ec) {
    return fail(ec == std::errc::no_such_file_or_directory ? Errc::not_found : Errc::io, p.string() + ": " + ec.message());
}
void scan(const std::filesystem::path& dir, bool project, AgentList& out) {
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec);
    if (ec) {
        if (ec != std::errc::no_such_file_or_directory) out.broken.emplace_back(dir, io(dir, ec).error());
        return;
    }
    for (const auto& entry : it) {
        const std::string file = entry.path().filename().string();
        const bool enabled = file.ends_with(".md");
        if ((!enabled && !file.ends_with(".md.disabled")) || !entry.is_regular_file(ec)) continue;
        auto text = runtime::fs::read_optional(entry.path());
        auto agent = text && *text ? Agent::parse(**text) : fail(Errc::io, "cannot read " + entry.path().string());
        if (agent) out.files.push_back({std::move(*agent), entry.path(), project, enabled});
        else out.broken.emplace_back(entry.path(), std::move(agent.error()));
    }
}
std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
} // namespace

AgentList list_agents(const std::filesystem::path& agent_dir, const std::optional<std::filesystem::path>& project) {
    AgentList out;
    scan(agent_dir / "agents", false, out);
    if (project) scan(*project / ".omp" / "agents", true, out);
    std::ranges::stable_sort(out.files, [](const AgentFile& a, const AgentFile& b) {
        return std::pair(lower(a.agent.name()), a.path) < std::pair(lower(b.agent.name()), b.path);
    });
    std::ranges::stable_sort(out.broken, {}, [](const auto& b) { return b.first; });
    return out;
}

std::vector<FieldError> validate_agent(const Agent& a, std::span<const std::string> known_tools, std::span<const std::string> known_agents) {
    std::vector<FieldError> errors;
    const std::string name = a.name();
    if (auto p = name_problem(name)) errors.push_back({"name", "name " + *p});
    if (trim(a.description()).empty()) errors.push_back({"description", "description is required"});
    if (auto tools = a.tools(); tools && !known_tools.empty())
        for (const auto& t : *tools)
            if (!contains(known_tools, t)) errors.push_back({"tools", "unknown tool '" + t + "'"});
    for (const auto& s : a.spawns().value_or(std::vector<std::string>{})) {
        if (s == name) errors.push_back({"spawns", "an agent cannot spawn itself"});
        else if (!known_agents.empty() && !contains(known_agents, s)) errors.push_back({"spawns", "unknown agent '" + s + "'"});
    }
    if (auto level = a.thinking_level(); level && !contains(THINKING_LEVELS, *level))
        errors.push_back({"thinkingLevel", "unknown thinking level '" + *level + "'"});
    if (auto model = a.model(); model && (model->empty() || std::ranges::any_of(*model, [](const auto& m) { return trim(m).empty(); })))
        errors.push_back({"model", "model entries must not be empty"});
    return errors;
}

Result<std::filesystem::path> write_agent(const std::filesystem::path& dir, const Agent& agent, bool overwrite) {
    const std::string name = agent.name();
    if (auto p = name_problem(name)) return invalid("name", *p);
    const auto path = dir / (name + ".md");
    if (!overwrite)
        for (const auto& c : {path, std::filesystem::path(path.string() + ".disabled")})
            if (present(c)) return fail(Errc::already_exists, c.string() + " already exists");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return io(dir, ec);
    if (auto ok = runtime::fs::write_atomic(path, agent.to_text()); !ok) return fail(Errc::io, path.string() + ": " + ok.error().msg);
    return path;
}

Result<std::filesystem::path> set_agent_enabled(const std::filesystem::path& path, bool enabled) {
    const std::string p = path.string();
    std::filesystem::path target;
    if (enabled && p.ends_with(".md.disabled")) target = p.substr(0, p.size() - 9);
    else if (!enabled && p.ends_with(".md")) target = p + ".disabled";
    else return path;
    if (present(target)) return fail(Errc::already_exists, target.string() + " already exists");
    std::error_code ec;
    std::filesystem::rename(path, target, ec);
    if (ec) return io(path, ec);
    return target;
}

Result<> remove_agent(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::remove(path, ec)) return io(path, ec ? ec : std::make_error_code(std::errc::no_such_file_or_directory));
    return {};
}

} // namespace loa::settings::omp
