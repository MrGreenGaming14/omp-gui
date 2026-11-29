// The Models screen: reads what it shows from config.yml/models.yml and applies the
// difference between what it loaded and what it saves, touching only changed keys.

#include <algorithm>
#include <map>

#include "loa/settings/models.hpp"

namespace loa::settings::omp {
namespace {

using Step = std::expected<bool, ValidationError>;

Step step(const std::string& where, const Result<bool>& r) {
    if (r) return *r;
    return std::unexpected(ValidationError{where, r.error().msg});
}
Step step(const std::string& where, const Result<>& r) { return step(where, r.transform([] { return true; })); }
Step error(const std::string& where, std::string msg) { return std::unexpected(ValidationError{where, std::move(msg)}); }

template <class T>
const T* by(const std::vector<T>& list, const std::string& key, std::string T::* member) {
    auto it = std::ranges::find(list, key, member);
    return it == list.end() ? nullptr : &*it;
}

std::vector<std::string> everywhere(const OmpConfig& config, ScopedList list) {
    std::vector<std::string> out;
    for (auto& e : config.scoped_list(list))
        if (e.everywhere()) out.push_back(std::move(e.value));
    return out;
}

Result<std::vector<Selector>> parse_all(std::span<const std::string> entries) {
    std::vector<Selector> out;
    for (const auto& entry : entries) {
        std::string_view rest = entry;
        for (auto comma = rest.find(','); true; comma = rest.find(',')) {
            if (auto part = rest.substr(0, comma); part.find_first_not_of(" \t") != part.npos) {
                auto s = Selector::parse(part);
                if (!s) return std::unexpected(std::move(s.error()));
                out.push_back(std::move(*s));
            }
            if (comma == rest.npos) break;
            rest.remove_prefix(comma + 1);
        }
    }
    return out;
}

void apply_roles(OmpConfig& config, const std::vector<RoleChain>& before, const std::vector<RoleChain>& after, std::vector<Step>& out) {
    for (const auto& old : before) {
        if (by(after, old.role, &RoleChain::role)) continue;
        out.push_back(step("Model roles › " + old.role, config.clear_model_role(old.role)));
        if (old.chain.size() > 1) out.push_back(step("Model roles › " + old.role, config.clear_fallback_chain({ChainKey::Kind::Role, old.role})));
    }
    for (const auto& next : after) {
        const RoleChain* old = by(before, next.role, &RoleChain::role);
        if (old && *old == next) continue;
        const std::string where = "Model roles › " + next.role;
        const ChainKey key{ChainKey::Kind::Role, next.role};
        const auto old_fallbacks = old && !old->chain.empty() ? std::span(old->chain).subspan(1) : std::span<const std::string>();
        if (next.chain.empty()) {
            out.push_back(step(where, config.clear_model_role(next.role)));
            if (!old_fallbacks.empty()) out.push_back(step(where, config.clear_fallback_chain(key)));
            continue;
        }
        if (!old || old->chain.empty() || old->chain.front() != next.chain.front()) {
            auto candidates = parse_all(std::span(next.chain).first(1));
            out.push_back(candidates ? step(where, config.set_model_role(next.role, *candidates)) : error(where, candidates.error().msg));
        }
        const auto fallbacks = std::span(next.chain).subspan(1);
        if (std::ranges::equal(fallbacks, old_fallbacks)) continue;
        if (fallbacks.empty()) {
            out.push_back(step(where, config.clear_fallback_chain(key)));
        } else {
            auto chain = parse_all(fallbacks);
            out.push_back(chain ? step(where, config.set_fallback_chain(key, *chain)) : error(where, chain.error().msg));
        }
    }
}

Step apply_enabled_models(OmpConfig& config, const std::vector<ModelToggle>& toggles) {
    const std::string where = "Enabled models";
    if (std::ranges::none_of(toggles, &ModelToggle::enabled)) return error(where, "at least one model must stay enabled");
    std::vector<ScopedEntry> next, scoped;
    for (auto& e : config.scoped_list(ScopedList::EnabledModels))
        if (!e.everywhere()) scoped.push_back(std::move(e));
    if (!std::ranges::all_of(toggles, &ModelToggle::enabled)) {
        auto matched = [](std::string_view pattern, const ModelToggle& t) {
            auto ref = ModelRef::parse(t.selector);
            return ref && pattern_matches(pattern, ref->provider, ref->id);
        };
        // Patterns that are not a listed selector stay while every model they select stays enabled.
        std::vector<std::string> kept;
        for (auto& p : everywhere(config, ScopedList::EnabledModels)) {
            const bool listed = std::ranges::any_of(toggles, [&](const auto& t) { return t.selector == p; });
            if (!listed && std::ranges::all_of(toggles, [&](const auto& t) { return !matched(p, t) || t.enabled; })) kept.push_back(p);
        }
        for (const auto& p : kept) next.push_back({p, {}, {}});
        for (const auto& t : toggles)
            if (t.enabled && std::ranges::none_of(kept, [&](const auto& p) { return matched(p, t); })) next.push_back({t.selector, {}, {}});
    }
    std::ranges::move(scoped, std::back_inserter(next));
    return step(where, config.set_scoped_list(ScopedList::EnabledModels, next));
}

Step apply_providers(OmpConfig& config, const std::vector<ProviderToggle>& before, const std::vector<ProviderToggle>& after) {
    const std::string where = "Providers";
    auto ids = [](const auto& list, bool only_disabled) {
        std::vector<std::string> out;
        for (const auto& p : list)
            if (!only_disabled || !p.enabled) out.push_back(p.id);
        if (only_disabled) std::ranges::sort(out);
        return out;
    };
    bool changed = false;
    if (ids(before, false) != ids(after, false)) {
        if (auto ok = config.set_provider_order(ids(after, false)); !ok) return error(where, ok.error().msg);
        changed = true;
    }
    if (ids(before, true) != ids(after, true)) {
        std::vector<ScopedEntry> list;
        for (auto& e : config.scoped_list(ScopedList::DisabledProviders))
            if (!e.everywhere() || !by(after, e.value, &ProviderToggle::id)) list.push_back(std::move(e));
        for (const auto& id : ids(after, true)) list.push_back({id, {}, {}});
        if (auto ok = config.set_scoped_list(ScopedList::DisabledProviders, list); !ok) return error(where, ok.error().msg);
        changed = true;
    }
    return changed;
}

Result<OverrideValue> override_value(const OverrideField& f, OverrideKey key) {
    const auto* text = std::get_if<std::string>(&f.value);
    const auto* n = std::get_if<std::int64_t>(&f.value);
    const auto* flag = std::get_if<bool>(&f.value);
    switch (key) {
    case OverrideKey::Name:
    case OverrideKey::ContextPromotionTarget:
    case OverrideKey::CompactionModel:
        if (text) return *text;
        return fail(Errc::invalid_argument, "`" + f.key + "` is text");
    case OverrideKey::Reasoning:
    case OverrideKey::PreferWebsockets:
        if (flag) return *flag;
        return fail(Errc::invalid_argument, "`" + f.key + "` is yes or no");
    default:
        if (n && *n > 0) return static_cast<std::uint64_t>(*n);
        return fail(Errc::invalid_argument, "`" + f.key + "` is a whole number above zero");
    }
}

void apply_overrides(ModelsYml& models, const std::vector<ModelOverride>& before, const std::vector<ModelOverride>& after, std::vector<Step>& out) {
    std::map<std::string, const std::vector<OverrideField>*> old, next;
    for (const auto& o : before) old[o.selector] = &o.fields;
    for (const auto& o : after) next[o.selector] = &o.fields;
    std::vector<std::string> selectors;
    for (const auto& [s, _] : old) selectors.push_back(s);
    for (const auto& [s, _] : next)
        if (!old.contains(s)) selectors.push_back(s);
    for (const auto& selector : selectors) {
        const auto* was = old.contains(selector) ? old[selector] : nullptr;
        const auto* now = next.contains(selector) ? next[selector] : nullptr;
        if (was && now && *was == *now) continue;
        const std::string where = "Model overrides › " + selector;
        auto ref = ModelRef::parse(selector);
        if (!ref) {
            out.push_back(error(where, "write the model as provider/model"));
            continue;
        }
        for (const auto& f : was ? *was : std::vector<OverrideField>{}) {
            auto key = parse_name<OverrideKey>(f.key);
            if (key && (!now || std::ranges::none_of(*now, [&](const auto& n) { return n.key == f.key; })))
                out.push_back(step(where, models.clear_override(ref->provider, ref->id, *key)));
        }
        for (const auto& f : now ? *now : std::vector<OverrideField>{}) {
            if (was && std::ranges::find(*was, f) != was->end()) continue;
            auto key = parse_name<OverrideKey>(f.key);
            if (!key || std::ranges::find(OVERRIDE_FIELDS, *key) == OVERRIDE_FIELDS.end()) {
                out.push_back(error(where, "`" + f.key + "` is not an override field this screen edits"));
                continue;
            }
            auto value = override_value(f, *key);
            out.push_back(value ? step(where, models.set_override(ref->provider, ref->id, *key, *value)) : error(where, value.error().msg));
        }
    }
}

Result<> write_provider(ModelsYml& models, const CustomProvider* old, const CustomProvider& next) {
    const auto existing = old ? models.provider(next.id) : std::nullopt;
    ProviderEdit p{.id = next.id};
    if (existing) p = {existing->id, existing->base_url, existing->api, std::nullopt, existing->auth, existing->auth_header, existing->discovery, existing->models};
    auto opt = [](const std::string& s) { return s.empty() ? std::nullopt : std::optional(s); };
    if (!old || old->base_url != next.base_url) p.base_url = opt(next.base_url);
    if (!old || old->api != next.api) p.api = opt(next.api);
    if (!old || old->api_key_env != next.api_key_env) p.api_key = next.api_key_env;
    if (!old || old->api_key_env != next.api_key_env)
        if (!next.api_key_env.empty() && !is_env_var_name(next.api_key_env))
            return fail(Errc::invalid_argument, "apiKey: an environment variable name is upper case letters, digits and `_`");
    // A new provider on the default (API key) auth leaves `auth` out, as omp does.
    if (!old || old->auth != next.auth) p.auth = (old || next.auth != AuthMode::ApiKey) ? std::optional(next.auth) : std::nullopt;
    if (!old || old->models != next.models) {
        const auto kept = existing ? existing->models : std::vector<CustomModel>{};
        p.models.clear();
        for (const auto& id : next.models) {
            auto it = std::ranges::find(kept, id, &CustomModel::id);
            p.models.push_back(it != kept.end() ? *it : CustomModel{.id = id});
        }
    }
    return models.set_custom_provider(p);
}

} // namespace

Result<ModelSettings> read_settings(const OmpConfig& config, const ModelsYml& models, std::span<const ModelInfo> available,
                                    const std::unordered_map<std::string, std::string>& provider_names) {
    ModelSettings s;
    auto chains = config.fallback_chains();
    auto roles = config.model_roles();
    if (!chains || !roles) return std::unexpected(chains ? roles.error() : chains.error());
    for (const auto& r : *roles) {
        std::vector<std::string> chain{std::string()};
        for (const auto& c : r.candidates) chain[0] += (chain[0].empty() ? "" : ",") + c.to_string();
        if (auto it = std::ranges::find(*chains, ChainKey{ChainKey::Kind::Role, r.role}, &FallbackChain::key); it != chains->end())
            for (const auto& f : it->fallbacks) chain.push_back(f.to_string());
        s.roles.push_back({r.role, std::move(chain)});
    }
    const auto patterns = everywhere(config, ScopedList::EnabledModels);
    for (const auto& m : available)
        s.models.push_back({m.selector(), patterns.empty() || std::ranges::any_of(patterns, [&](const auto& p) { return pattern_matches(p, m.provider, m.id); })});
    // Exact selectors omp does not list now stay visible so they can be turned off.
    for (const auto& p : patterns)
        if (p.find('/') != p.npos && p.find_first_of("*?") == p.npos && !by(s.models, p, &ModelToggle::selector)) s.models.push_back({p, true});
    const auto disabled = everywhere(config, ScopedList::DisabledProviders);
    std::vector<std::string> ids = config.provider_order();
    for (const auto& m : available)
        if (std::ranges::find(ids, m.provider) == ids.end()) ids.push_back(m.provider);
    for (const auto& d : disabled)
        if (std::ranges::find(ids, d) == ids.end()) ids.push_back(d);
    for (auto& id : ids) {
        auto name = provider_names.find(id);
        s.providers.push_back({id, name == provider_names.end() ? "" : name->second, std::ranges::find(disabled, id) == disabled.end()});
    }
    for (const auto& p : models.providers()) {
        for (const auto& [model, o] : p.overrides) {
            ModelOverride mo{p.id + "/" + model, {}};
            auto add = [&](OverrideKey k, const auto& v) {
                if (v) mo.fields.push_back({std::string(name_of(k)), FieldValue(*v)});
            };
            auto count = [](const std::optional<std::uint64_t>& v) {
                return v ? std::optional<std::int64_t>(static_cast<std::int64_t>(std::min<std::uint64_t>(*v, INT64_MAX))) : std::nullopt;
            };
            add(OverrideKey::Name, o.name);
            add(OverrideKey::ContextWindow, count(o.context_window));
            add(OverrideKey::MaxContextWindow, count(o.max_context_window));
            add(OverrideKey::MaxTokens, count(o.max_tokens));
            add(OverrideKey::Reasoning, o.reasoning);
            add(OverrideKey::ContextPromotionTarget, o.context_promotion_target);
            add(OverrideKey::CompactionModel, o.compaction_model);
            add(OverrideKey::PreferWebsockets, o.prefer_websockets);
            s.overrides.push_back(std::move(mo));
        }
        if (!p.base_url && !p.api && !p.discovery && p.models.empty()) continue;
        CustomProvider c{p.id, p.base_url.value_or(""), p.api.value_or(""), p.auth.value_or(AuthMode::ApiKey), p.api_key_env, {}};
        for (const auto& m : p.models) c.models.push_back(m.id);
        s.custom_providers.push_back(std::move(c));
    }
    return s;
}

std::expected<Edited, std::vector<ValidationError>> apply_settings(OmpConfig& config, ModelsYml& models, const ModelSettings& before,
                                                                  const ModelSettings& after) {
    std::vector<Step> config_steps, models_steps;
    apply_roles(config, before.roles, after.roles, config_steps);
    if (before.models != after.models) config_steps.push_back(apply_enabled_models(config, after.models));
    if (before.providers != after.providers) config_steps.push_back(apply_providers(config, before.providers, after.providers));
    for (const auto& old : before.custom_providers)
        if (!by(after.custom_providers, old.id, &CustomProvider::id))
            models_steps.push_back(step("Custom providers › " + old.id, models.remove_provider(old.id)));
    for (const auto& next : after.custom_providers) {
        const auto* old = by(before.custom_providers, next.id, &CustomProvider::id);
        if (!old || *old != next) models_steps.push_back(step("Custom providers › " + next.id, write_provider(models, old, next)));
    }
    apply_overrides(models, before.overrides, after.overrides, models_steps);
    Edited edited;
    std::vector<ValidationError> errors;
    for (auto [steps, file] : {std::pair{&config_steps, &edited.config}, std::pair{&models_steps, &edited.models}})
        for (auto& s : *steps) {
            if (s) *file |= *s;
            else errors.push_back(std::move(s.error()));
        }
    if (errors.empty()) return edited;
    return std::unexpected(std::move(errors));
}

} // namespace loa::settings::omp
