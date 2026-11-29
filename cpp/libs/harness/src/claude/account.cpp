#include "loa/harness/claude/account.hpp"

#include <asio/awaitable.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <utility>

#include "loa/harness/account_support/account_support.hpp"
#include "loa/harness/account_support/cli.hpp"
#include "loa/harness/account_support/configdoc.hpp"
#include "loa/harness/claude/driver.hpp"
#include "loa/runtime/json.hpp"
#include "../kit/json_util.hpp"
#include "../kit/try.hpp"

namespace loa::harness::claude {
namespace {
namespace json = loa::runtime::json;
using account_support::account_error;
using account_support::Error;
using account_support::JsonDoc;
using account_support::Result;
using kit::jx::member;
using loa::contracts::SignInMethod;
using loa::contracts::SignInState;

constexpr std::array<std::string_view, 4> EFFORTS{"low", "medium", "high", "xhigh"};
constexpr std::string_view MODEL_KEY = "model", EFFORT_KEY = "effortLevel", MODEL_SETTINGS_KEY = "modelSettings";

bool only_key(const json::Object& object, std::string_view key) { return object.size() == 1 && object.front().first == key; }

bool method_name(std::string_view name) {
    return !name.empty() && name.size() <= 32 && std::ranges::all_of(name, [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    });
}

SignInState parse_auth_status(std::optional<int> code, std::string_view stdout_text) {
    using K = SignInMethod::Kind;
    static constexpr std::pair<std::string_view, K> methods[]{{"claude.ai", K::Subscription}, {"api_key", K::ApiKey},
        {"api_key_helper", K::ApiKeyHelper}, {"oauth_token", K::OAuthToken}, {"third_party", K::ThirdParty}};
    if (!code) return loa::contracts::SignInUnknown{"claude auth status was ended by a signal"};
    if (*code == 1) return loa::contracts::SignedOut{};
    if (*code != 0) return loa::contracts::SignInUnknown{std::format("claude auth status exited with code {}", *code)};
    auto status = json::parse(stdout_text);
    if (!status || !status->is_object()) return loa::contracts::SignInUnknown{"claude auth status printed unexpected output"};
    const auto* logged_in = status->find("loggedIn");
    if (logged_in && logged_in->as_bool() && !*logged_in->as_bool()) return loa::contracts::SignedOut{};
    const auto* auth_method = status->find("authMethod");
    const std::string* method = auth_method ? auth_method->as_string() : nullptr;
    if (method && *method == "none") return loa::contracts::SignedOut{};
    SignInMethod parsed;
    auto known = std::ranges::find_if(methods, [&](const auto& m) { return method && *method == m.first; });
    if (known != std::end(methods)) parsed.kind = known->second;
    else parsed.other = method && method_name(*method) ? *method : "unknown";
    return loa::contracts::SignedIn{std::move(parsed)};
}

std::optional<std::string_view> name_of(std::optional<ClaudeEffort> effort) {
    return effort ? std::optional<std::string_view>{effort_name(*effort)} : std::nullopt;
}

} // namespace

std::optional<ClaudeEffort> parse_effort(std::string_view value) noexcept {
    auto it = std::ranges::find(EFFORTS, value);
    return it == EFFORTS.end() ? std::nullopt : std::optional(static_cast<ClaudeEffort>(it - EFFORTS.begin()));
}

std::string_view effort_name(ClaudeEffort effort) noexcept { return EFFORTS[static_cast<std::size_t>(effort)]; }

account_support::Result<ClaudeModelSettings> ClaudeCode::read_model_settings() const {
    LOA_BIND(text, loa::settings::models::read_optional(settings_path_));
    LOA_BIND(doc, JsonDoc::parse(text->has_value() ? std::string_view(**text) : std::string_view{}, settings_path_.string()));
    ClaudeModelSettings settings;
    settings.model = doc->get({MODEL_KEY});
    if (settings.model == "default") settings.model.reset();
    if (const auto* top = member(doc->root(), EFFORT_KEY); top && top->as_string()) settings.effort = parse_effort(*top->as_string());
    if (const auto* models = member(doc->root(), MODEL_SETTINGS_KEY); models && models->as_object()) {
        for (const auto& [name, entry] : *models->as_object()) {
            const auto* field = entry.find(EFFORT_KEY);
            if (auto level = field && field->as_string() ? parse_effort(*field->as_string()) : std::nullopt)
                settings.per_model_effort.emplace(name, *level);
        }
    }
    return settings;
}

account_support::Result<> ClaudeCode::set_model(std::optional<std::string_view> model) const {
    if (model == "default") model.reset();
    if (model) LOA_CHECK(account_support::validate_model_name(MODEL_KEY, *model));
    return account_support::edit_path<JsonDoc>(settings_path_, [model](JsonDoc& doc) { return doc.set({MODEL_KEY}, model); });
}

account_support::Result<> ClaudeCode::set_effort(std::optional<ClaudeEffort> effort) const {
    return account_support::edit_path<JsonDoc>(settings_path_, [effort](JsonDoc& doc) { return doc.set({EFFORT_KEY}, name_of(effort)); });
}

account_support::Result<> ClaudeCode::set_model_effort(std::string_view model, std::optional<ClaudeEffort> effort) const {
    LOA_CHECK(account_support::validate_model_name("modelSettings model", model));
    return account_support::edit_path<JsonDoc>(settings_path_, [model, effort](JsonDoc& doc) -> Result<> {
        if (!effort) {
            const auto* models = member(doc.root(), MODEL_SETTINGS_KEY);
            const auto* models_object = models ? models->as_object() : nullptr;
            const auto* entry = models_object ? member(*models_object, model) : nullptr;
            const auto* entry_object = entry ? entry->as_object() : nullptr;
            if (entry_object && only_key(*entry_object, EFFORT_KEY)) {
                if (only_key(*models_object, model)) return doc.set({MODEL_SETTINGS_KEY}, std::nullopt);
                return doc.set({MODEL_SETTINGS_KEY, model}, std::nullopt);
            }
        }
        return doc.set({MODEL_SETTINGS_KEY, model, EFFORT_KEY}, name_of(effort));
    });
}

std::string_view ClaudeCode::id() const { return HARNESS; }

loa::contracts::Awaitable<SignInState> ClaudeCode::sign_in_state() const {
    const auto spec = loa::contracts::CommandSpec::make(program_, {"auth", "status"});
    auto output = co_await runner_->output(spec);
    if (output) co_return parse_auth_status(output->code, output->out);
    if (output.error().kind == Error::Kind::Process)
        co_return loa::contracts::SignInUnknown{std::format("cannot run {}: {}", spec.program_name(), output.error().message)};
    co_return loa::contracts::SignInUnknown{output.error().to_string()};
}

loa::contracts::Result<std::unique_ptr<loa::contracts::LoginStrategy>> ClaudeCode::login(loa::contracts::LoginKind kind) const {
    using loa::contracts::LoginKind;
    static constexpr std::array<account_support::CliLoginArgs, 3> table{
        {{LoginKind::Browser, "auth login"}, {LoginKind::Console, "auth login --console"}, {LoginKind::Sso, "auth login --sso"}}};
    return account_support::cli_login(runner_, program_, table, kind, "Claude Code has no device code login");
}

std::optional<loa::contracts::CommandSpec> ClaudeCode::logout_command() const { return loa::contracts::CommandSpec::make(program_, {"auth", "logout"}); }
std::span<const std::string_view> ClaudeCode::efforts() const { return EFFORTS; }

loa::contracts::Result<loa::contracts::ModelSettings> ClaudeCode::read_model() const {
    LOA_BIND_AS(settings, account_error, read_model_settings());
    return loa::contracts::ModelSettings{std::move(settings->model), name_of(settings->effort).transform([](auto s) { return std::string(s); })};
}

loa::contracts::Result<> ClaudeCode::write_model(const loa::contracts::ModelSettings& settings) const {
    std::optional<ClaudeEffort> effort;
    if (settings.effort && !(effort = parse_effort(*settings.effort)))
        return std::unexpected(account_error(Error::invalid("effortLevel", std::format("\"{}\" is not one of low, medium, high, xhigh", *settings.effort))));
    LOA_BIND_AS(before, account_error, read_model_settings());
    if (before->model != settings.model)
        LOA_CHECK_AS(account_error, set_model(settings.model ? std::optional<std::string_view>{*settings.model} : std::nullopt));
    if (before->effort != effort) LOA_CHECK_AS(account_error, set_effort(effort));
    return {};
}

} // namespace loa::harness::claude
