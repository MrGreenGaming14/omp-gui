#include "loa/models/service.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "loa/harness/harness.hpp"

namespace loa::models {

namespace {

using contracts::HarnessAccount;
using Names = std::unordered_map<std::string, std::string>;

std::string lowercase(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string method_name(const contracts::SignInMethod& method) {
    using K = contracts::SignInMethod::Kind;
    switch (method.kind) {
    case K::Subscription: return "a subscription";
    case K::ApiKey: return "an API key";
    case K::ApiKeyHelper: return "an API key helper";
    case K::OAuthToken: return "an OAuth token";
    case K::ThirdParty: return "a third-party provider";
    case K::Other: break;
    }
    return method.other;
}

omp::Auth login_auth(bool signed_in) { return omp::auth::Login{signed_in, std::nullopt}; }

std::vector<omp::ValidationError> invalid(std::string_view location, std::string message) {
    return {omp::ValidationError{std::string(location), std::move(message)}};
}

// omp's model list as `ModelInfo`s (`HarnessModel::id` is `provider/id`).
Result<std::vector<omp::ModelInfo>> available(const HarnessAccount* account) {
    if (!account || !account->ops.models) return fail(Errc::unsupported, "omp lists no models");
    auto listed = account->ops.models();
    if (!listed) return std::unexpected(listed.error());
    std::vector<omp::ModelInfo> out;
    for (auto& m : *listed) {
        omp::ModelInfo info;
        info.provider = m.provider;
        info.id = m.id.starts_with(m.provider + "/") ? m.id.substr(m.provider.size() + 1) : m.id;
        info.name = std::move(m.name);
        out.push_back(std::move(info));
    }
    return out;
}

using Roles = std::unordered_map<std::string_view, const std::vector<omp::Selector>*>;

std::optional<omp::ModelRef> resolve_role(std::string_view role, const Roles& roles, std::span<const omp::ModelInfo> models,
                                          std::size_t depth) {
    const auto it = roles.find(role);
    if (it == roles.end()) return std::nullopt;
    for (const auto& candidate : *it->second) {
        if (candidate.role) {
            if (depth >= 4) continue;
            if (auto found = resolve_role(candidate.name, roles, models, depth + 1)) return found;
            continue;
        }
        auto m = std::ranges::find(models, candidate.name, &omp::ModelInfo::selector);
        if (m == models.end()) m = std::ranges::find(models, candidate.name, &omp::ModelInfo::id);
        if (m != models.end()) return omp::ModelRef{m->provider, m->id};
    }
    return std::nullopt;
}

// Not empty-checked: an empty model clears it. Spaces and control characters are refused.
std::optional<std::string> check_model(const HarnessAccount& account, const omp::HarnessModel& after) {
    if (std::ranges::any_of(after.model, [](char c) { return static_cast<unsigned char>(c) <= 0x20 || c == 0x7f; }))
        return "model `" + after.model + "` must have no spaces";
    const auto efforts = account.ops.efforts;
    if (after.effort.empty() || std::ranges::find(efforts, std::string_view(after.effort)) != efforts.end()) return std::nullopt;
    std::string listed;
    for (auto e : efforts) listed += (listed.empty() ? "" : ", ") + std::string(e);
    return "effort `" + after.effort + "` is not one of " + listed;
}

} // namespace

Parts default_parts() {
    Parts parts{.accounts = harness::accounts(), .open_url = harness::open_url};
    parts.validator.config = [](std::string text, std::vector<std::pair<std::string, settings::json::Value>> expected) {
        return harness::validate_omp_config("omp", text, expected);
    };
    parts.validator.models = [](std::string text) { return harness::validate_omp_models("omp", text); };
    return parts;
}

struct Service::State {
    // The settings the screen showed and the files they came from, so a save edits exactly what was shown.
    struct Loaded {
        omp::OmpConfig config;
        omp::ModelsYml models;
        omp::ModelSettings settings;
        std::vector<omp::ModelInfo> available;
    };
    struct Login {
        std::uint64_t generation = 0;
        std::shared_ptr<contracts::LoginChannel> channel;
    };

    Parts parts;
    std::mutex mutex; // everything below
    std::optional<omp::OmpFiles> files;
    std::vector<contracts::Provider> login_providers; // from the last listing
    std::optional<Loaded> loaded;
    std::map<omp::ProviderKey, Login> logins;
    std::uint64_t next_login = 0;
    std::vector<std::jthread> threads; // last: joined before the rest goes

    const HarnessAccount* account(std::string_view id) const {
        auto it = std::ranges::find_if(parts.accounts, [&](const HarnessAccount& a) { return a.meta.id == id; });
        return it == parts.accounts.end() ? nullptr : &*it;
    }
    const HarnessAccount* omp() const { return account(OMP); }

    Result<std::vector<contracts::Provider>> refresh_providers() {
        const auto* a = omp();
        if (!a || !a->ops.providers) return fail(Errc::unsupported, "omp has no login providers");
        auto listed = a->ops.providers();
        if (listed) {
            std::scoped_lock lock(mutex);
            login_providers = *listed;
        }
        return listed;
    }
    Names provider_names() {
        bool empty;
        {
            std::scoped_lock lock(mutex);
            empty = login_providers.empty();
        }
        if (empty) (void)refresh_providers();
        std::scoped_lock lock(mutex);
        Names names;
        for (const auto& p : login_providers) names.insert_or_assign(p.id, p.name);
        return names;
    }

    // Other harnesses' own model settings; one whose config can't be read is left out.
    std::vector<omp::HarnessModel> harness_models() const {
        std::vector<omp::HarnessModel> out;
        for (const auto& a : parts.accounts) {
            if (a.meta.id == OMP || !a.ops.read_model) continue;
            auto m = a.ops.read_model();
            if (!m) continue;
            omp::HarnessModel row{std::string(a.meta.id), std::string(a.meta.label), "", m->model.value_or(""), m->effort.value_or(""), {}};
            if (a.ops.config_path)
                if (auto p = a.ops.config_path()) row.config_path = p->string();
            for (auto e : a.ops.efforts) row.efforts.emplace_back(e);
            out.push_back(std::move(row));
        }
        return out;
    }
};

Service::Service(Parts parts) : s_(std::make_unique<State>()) { s_->parts = std::move(parts); }

Service::~Service() {
    std::vector<std::jthread> threads;
    {
        std::scoped_lock lock(s_->mutex);
        for (auto& [_, login] : s_->logins) login.channel->push(contracts::CancelLogin{});
        threads = std::move(s_->threads);
    }
}

Result<omp::OmpFiles> Service::files() {
    {
        std::scoped_lock lock(s_->mutex);
        if (s_->parts.files) return *s_->parts.files;
        if (s_->files) return *s_->files;
    }
    const auto* a = s_->omp();
    auto path = a && a->ops.config_path ? a->ops.config_path() : std::nullopt;
    if (!path) return fail(Errc::not_found, "omp reports no config directory");
    std::scoped_lock lock(s_->mutex);
    s_->files = omp::OmpFiles{path->parent_path()};
    return *s_->files;
}

Result<Workflows> Service::load_workflows() {
    auto f = files();
    if (!f) return std::unexpected(f.error());
    return omp::load_workflows(*f);
}

Result<> Service::save_workflow(const omp::Workflow& workflow, std::optional<std::string_view> previous_role,
                                const omp::WorkflowSnapshot& snapshot) {
    auto f = files();
    if (!f) return std::unexpected(f.error());
    return omp::save_workflow(*f, workflow, previous_role, snapshot, s_->parts.validator);
}

Result<> Service::remove_workflow(std::string_view role, const omp::WorkflowSnapshot& snapshot) {
    auto f = files();
    if (!f) return std::unexpected(f.error());
    return omp::remove_workflow(*f, role, snapshot, s_->parts.validator);
}

std::vector<omp::ProviderEntry> Service::providers() {
    std::vector<omp::ProviderEntry> entries;
    const std::string o(OMP);
    auto listed = s_->refresh_providers();
    if (listed) {
        auto providers = std::move(*listed);
        const auto rank = [](const contracts::Provider& p) { return p.authenticated ? 0 : p.available ? 1 : 2; };
        std::ranges::stable_sort(providers, [&](const auto& a, const auto& b) {
            return rank(a) != rank(b) ? rank(a) < rank(b) : lowercase(a.name) < lowercase(b.name);
        });
        for (auto& p : providers)
            entries.push_back({{o, p.id}, std::move(p.name), o,
                               p.authenticated || p.available ? login_auth(p.authenticated)
                                                              : omp::Auth(omp::auth::Unavailable{"omp offers no sign in for this provider now"})});
    } else {
        entries.push_back({{o, o}, "omp", o, omp::auth::Unavailable{listed.error().msg}});
    }
    // API key providers: models.yml's custom ones and built-in ones whose variable is set, except
    // omp's login providers. Names only, never key values.
    if (auto f = files())
        if (auto models = omp::ModelsYml::load(f->models())) {
            std::vector<contracts::Provider> logins;
            {
                std::scoped_lock lock(s_->mutex);
                logins = s_->login_providers;
            }
            const auto source = [&](std::string_view p) {
                return omp::credential_source(*models, p, omp::builtin_environment_names(p), s_->parts.env);
            };
            const auto add = [&](std::string_view provider, const omp::KeySource& src) {
                using K = omp::KeySource::Kind;
                std::optional<std::string> via;
                switch (src.kind) {
                case K::ConfigEnvironment: via = src.name + " (models.yml)"; break;
                case K::SecretCommand: via = "a secret command (models.yml)"; break;
                case K::ConfigEntry: via = "models.yml"; break;
                case K::Environment: via = src.name; break;
                case K::NotConfigured: break;
                }
                entries.push_back({{o, std::string(provider)}, std::string(provider), "omp API keys",
                                   omp::auth::ApiKey{std::move(via), omp::key_instructions(provider, src, omp::builtin_environment_names(provider))}});
            };
            for (const auto& entry : models->providers())
                if ((entry.api_key || entry.base_url) && std::ranges::find(logins, entry.id, &contracts::Provider::id) == logins.end())
                    add(entry.id, source(entry.id));
            static constexpr std::string_view BUILTIN[] = {"anthropic", "openai",   "google",    "groq",     "openrouter",
                                                           "mistral",   "xai",      "deepseek",  "together", "fireworks",
                                                           "cerebras",  "azure",    "amazon-bedrock", "google-vertex"};
            for (const auto p : BUILTIN)
                if (!models->provider(p))
                    if (auto src = source(p); src.kind == omp::KeySource::Kind::Environment) add(p, src);
        }
    for (const auto& a : s_->parts.accounts) {
        if (a.meta.id == OMP || !a.ops.status) continue;
        const auto state = a.ops.status();
        const auto* unknown = std::get_if<contracts::SignInUnknown>(&state);
        const std::string id(a.meta.id), label(a.meta.label);
        entries.push_back({{id, id}, label, label,
                           unknown ? omp::Auth(omp::auth::Unavailable{unknown->reason})
                                   : login_auth(std::holds_alternative<contracts::SignedIn>(state))});
    }
    return entries;
}

void Service::login(const omp::ProviderKey& key, std::function<void(contracts::LoginUpdate)> on_update) {
    const HarnessAccount* account = s_->account(key.harness);
    const bool is_omp = key.harness == OMP;
    // Another harness must report a sign-in before its login counts as succeeded.
    auto report = [account, is_omp, on_update = std::move(on_update)](contracts::LoginUpdate u) {
        if (!is_omp && std::holds_alternative<contracts::login::Succeeded>(u) &&
            !std::holds_alternative<contracts::SignedIn>(account->ops.status ? account->ops.status() : contracts::SignedOut{}))
            u = contracts::login::Failed{std::string(account->meta.label) + " still reports no sign in"};
        on_update(std::move(u));
    };
    auto channel = std::make_shared<contracts::LoginChannel>(report);
    const bool can = account && (is_omp ? bool(account->ops.login_provider) : bool(account->ops.login));
    if (!can) {
        channel->update(contracts::login::Failed{account ? key.harness + " has no sign in" : "unknown harness " + key.harness});
        return;
    }
    std::scoped_lock lock(s_->mutex);
    auto& slot = s_->logins[key];
    if (slot.channel) slot.channel->push(contracts::CancelLogin{});
    slot = {++s_->next_login, channel};
    s_->threads.emplace_back([state = s_.get(), account, is_omp, key, channel, generation = slot.generation] {
        if (is_omp) (void)account->ops.login_provider(key.provider, *channel);
        else (void)account->ops.login(contracts::LoginKind::Browser, *channel);
        std::scoped_lock lock(state->mutex);
        if (auto it = state->logins.find(key); it != state->logins.end() && it->second.generation == generation) state->logins.erase(it);
    });
}

void Service::submit_input(const omp::ProviderKey& key, std::string text) {
    std::scoped_lock lock(s_->mutex);
    if (auto it = s_->logins.find(key); it != s_->logins.end()) it->second.channel->push(contracts::SubmitInput{std::move(text)});
}

void Service::cancel(const omp::ProviderKey& key) {
    std::scoped_lock lock(s_->mutex);
    if (auto it = s_->logins.find(key); it != s_->logins.end()) it->second.channel->push(contracts::CancelLogin{});
}

Result<> Service::open_url(std::string_view url) const {
    if (!s_->parts.open_url) return fail(Errc::unsupported, "no URL opener");
    return s_->parts.open_url(url);
}

Result<std::vector<omp::Credential>> Service::credentials(const omp::ProviderKey& key) {
    const auto* a = s_->account(key.harness);
    if (!a) return fail(Errc::not_found, "unknown harness " + key.harness);
    std::vector<omp::Credential> out;
    if (key.harness == OMP) {
        if (!a->ops.credentials) return fail(Errc::unsupported, "omp lists no credentials");
        auto stored = a->ops.credentials(key.provider);
        if (!stored) return std::unexpected(stored.error());
        for (auto& c : *stored) out.push_back({c.id, std::move(c.label), std::move(c.detail), c.active});
        std::ranges::stable_partition(out, &omp::Credential::active);
        return out;
    }
    if (!a->ops.logout) return fail(Errc::unsupported, std::string(a->meta.label) + " has no sign out");
    out.push_back({std::nullopt, std::string(a->meta.label), "Signs " + std::string(a->meta.label) + " out", true});
    return out;
}

Result<std::optional<std::string>> Service::sign_out(const omp::ProviderKey& key, std::optional<std::int64_t> credential) {
    const auto* a = s_->account(key.harness);
    if (!a) return fail(Errc::not_found, "unknown harness " + key.harness);
    const bool is_omp = key.harness == OMP;
    if (is_omp != credential.has_value()) return fail(Errc::not_found, key.provider + " has no such stored sign in");
    if (is_omp) {
        if (!a->ops.logout_credential) return fail(Errc::unsupported, "omp has no sign out");
        return a->ops.logout_credential(key.provider, *credential);
    }
    if (!a->ops.logout) return fail(Errc::unsupported, std::string(a->meta.label) + " has no sign out");
    if (auto out = a->ops.logout(); !out) return std::unexpected(out.error());
    if (!a->ops.status) return std::nullopt;
    const auto state = a->ops.status();
    if (const auto* in = std::get_if<contracts::SignedIn>(&state)) return method_name(in->method);
    return std::nullopt;
}

Result<omp::Catalog> Service::catalog() {
    auto f = files();
    if (!f) return std::unexpected(f.error());
    auto config = omp::OmpConfig::load(f->config());
    if (!config) return std::unexpected(config.error());
    auto models = available(s_->omp());
    if (!models) return std::unexpected(models.error());
    auto assignments = config->model_roles();
    if (!assignments) return std::unexpected(assignments.error());
    const Names names = s_->provider_names();
    Roles roles;
    for (const auto& a : *assignments) roles.insert_or_assign(std::string_view(a.role), &a.candidates);
    omp::Catalog catalog;
    for (const auto& m : *models) {
        const auto name = names.find(m.provider);
        catalog.models.push_back({omp::ModelRef{m.provider, m.id}, m.name, name == names.end() ? std::string() : name->second});
    }
    for (const auto& a : *assignments)
        if (auto model = resolve_role(a.role, roles, *models, 0)) catalog.roles.push_back({a.role, std::move(*model)});
    return catalog;
}

Result<> Service::assign_role(std::string_view role, const omp::ModelRef& model) {
    auto f = files();
    if (!f) return std::unexpected(f.error());
    auto config = omp::OmpConfig::load(f->config());
    if (!config) return std::unexpected(config.error());
    auto current = config->model_role(role);
    if (!current) return std::unexpected(current.error());
    std::optional<std::string> thinking;
    if (*current && !(*current)->candidates.empty()) thinking = (*current)->candidates.front().thinking;
    const omp::Selector selector{false, model.selector(), std::move(thinking)};
    if (auto r = config->set_model_role(role, std::span(&selector, 1)); !r) return r;
    if (auto r = config->validate(s_->parts.validator); !r) return r;
    if (auto r = config->save(); !r) return r;
    std::scoped_lock lock(s_->mutex);
    // The screen's config is now stale; a save edits the new one.
    if (s_->loaded) {
        auto reloaded = omp::OmpConfig::load(f->config());
        if (!reloaded) return std::unexpected(reloaded.error());
        s_->loaded->config = std::move(*reloaded);
    }
    return {};
}

Result<SettingsLoad> Service::load_settings() {
    auto f = files();
    if (!f) return std::unexpected(f.error());
    auto config = omp::OmpConfig::load(f->config());
    if (!config) return std::unexpected(config.error());
    auto models = omp::ModelsYml::load(f->models());
    if (!models) return std::unexpected(models.error());
    auto listed = available(s_->omp());
    std::vector<omp::ModelInfo> models_now = listed ? std::move(*listed) : std::vector<omp::ModelInfo>{};
    auto settings = omp::read_settings(*config, *models, models_now, s_->provider_names());
    if (!settings) return std::unexpected(settings.error());
    settings->harnesses = s_->harness_models();
    SettingsLoad out{*settings, {}};
    for (const auto& m : models_now) out.known_models.push_back(m.selector());
    std::scoped_lock lock(s_->mutex);
    s_->loaded = State::Loaded{std::move(*config), std::move(*models), std::move(*settings), std::move(models_now)};
    return out;
}

std::expected<omp::ModelSettings, std::vector<omp::ValidationError>> Service::save_settings(const omp::ModelSettings& settings) {
    const Names names = s_->provider_names();
    std::scoped_lock lock(s_->mutex);
    if (!s_->loaded) return std::unexpected(invalid("Model settings", "the settings were not loaded"));
    auto& loaded = *s_->loaded;
    auto config = loaded.config;
    auto models = loaded.models;
    auto edited = omp::apply_settings(config, models, loaded.settings, settings);
    if (!edited) return std::unexpected(std::move(edited.error()));

    struct Edit {
        const HarnessAccount* account;
        const omp::HarnessModel *before, *after;
    };
    std::vector<Edit> edits;
    std::vector<omp::ValidationError> errors;
    for (const auto& after : settings.harnesses) {
        const auto before = std::ranges::find(loaded.settings.harnesses, after.harness, &omp::HarnessModel::harness);
        const auto* account = before == loaded.settings.harnesses.end() ? nullptr : s_->account(after.harness);
        if (!account || *before == after) continue;
        if (auto bad = check_model(*account, after)) errors.push_back({std::string(account->meta.label), std::move(*bad)});
        edits.push_back({account, &*before, &after});
    }
    if (!errors.empty()) return std::unexpected(std::move(errors));

    const auto& validator = s_->parts.validator;
    if (edited->config)
        if (auto ok = config.validate(validator); !ok) return std::unexpected(invalid("config.yml", ok.error().msg));
    if (edited->models)
        if (auto ok = models.validate(validator); !ok) return std::unexpected(invalid("models.yml", ok.error().msg));
    if (edited->config)
        if (auto ok = config.save(); !ok) return std::unexpected(invalid("config.yml", ok.error().msg));
    if (edited->models)
        if (auto ok = models.save(); !ok) return std::unexpected(invalid("models.yml", ok.error().msg));
    for (const auto& e : edits) {
        const auto& ops = e.account->ops;
        const std::string label(e.account->meta.label);
        if (!ops.read_model || !ops.write_model) return std::unexpected(invalid(label, "its model can't be edited"));
        auto current = ops.read_model();
        if (!current) return std::unexpected(invalid(label, current.error().msg));
        const auto unless_empty = [](const std::string& s) { return s.empty() ? std::nullopt : std::optional(s); };
        if (e.before->model != e.after->model) current->model = unless_empty(e.after->model);
        if (e.before->effort != e.after->effort) current->effort = unless_empty(e.after->effort);
        if (auto ok = ops.write_model(*current); !ok) return std::unexpected(invalid(label, ok.error().msg));
    }
    auto saved = omp::read_settings(config, models, loaded.available, names);
    if (!saved) return std::unexpected(invalid("Model settings", saved.error().msg));
    saved->harnesses = s_->harness_models();
    loaded = State::Loaded{std::move(config), std::move(models), *saved, std::move(loaded.available)};
    return std::move(*saved);
}

} // namespace loa::models
