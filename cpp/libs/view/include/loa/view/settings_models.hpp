#pragma once

// The models screen: provider sign in (`signin`), the session's model (`picker`) and omp's
// model settings (`settings`), over the model settings domain.

#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/contracts/account.hpp"
#include "loa/core/value.hpp"
#include "loa/settings/models/login.hpp"
#include "loa/settings/models/selector.hpp"
#include "loa/settings/models/settings.hpp"
#include "loa/view/version.hpp"

namespace loa::view::settings::models {

using ModelRef = ::loa::settings::models::selector::ModelRef;
using ModelInfo = ::loa::settings::models::selector::ModelInfo;
using RoleAssignment = ::loa::settings::models::selector::RoleAssignment;
using Catalog = ::loa::settings::models::selector::Catalog;

// The session's model as its `<session>` element records it: a `provider/id` (or bare id)
// selector and the role it was picked through.
LOA_VIEW_RECORD(SessionModel, std::optional<std::string> model; std::optional<std::string> role);

// A model picked for the session: through `role` it follows that role, without one it follows none.
LOA_VIEW_RECORD(SessionModelChange, ModelRef model; std::optional<std::string> role);

using ProviderKey = ::loa::settings::models::login::ProviderKey;
namespace auth = ::loa::settings::models::login::auth;
using Auth = ::loa::settings::models::login::Auth;
using ProviderEntry = ::loa::settings::models::login::ProviderEntry;
using Credential = ::loa::settings::models::login::Credential;
using LoginUpdate = ::loa::contracts::LoginUpdate;

// A pending prompt of a running login and what the user typed so far.
LOA_VIEW_RECORD(LoginPrompt, std::string message; std::optional<std::string> placeholder; std::string input);

namespace login_state {
LOA_VIEW_RECORD(Idle);
// Sign in requested, waiting for the URL; progress so far is carried into `Browser`.
LOA_VIEW_RECORD(Starting, std::optional<std::string> progress);
// `copy_url` is what the Copy button writes: the launch URL when the harness sent one, else `url`.
LOA_VIEW_RECORD(Browser, std::string url; std::string copy_url; std::optional<std::string> instructions;
                std::optional<std::string> progress; std::optional<LoginPrompt> prompt);
LOA_VIEW_RECORD(Succeeded, std::optional<std::string> account);
LOA_VIEW_RECORD(Failed, std::string message);
LOA_VIEW_RECORD(Cancelled);
} // namespace login_state

struct LoginState {
    std::variant<login_state::Idle, login_state::Starting, login_state::Browser, login_state::Succeeded,
                 login_state::Failed, login_state::Cancelled>
        value;

    [[nodiscard]] bool is_running() const noexcept {
        return holds_alternative<login_state::Starting>(value) || holds_alternative<login_state::Browser>(value);
    }

    friend bool operator==(const LoginState&, const LoginState&) = default;
};

using ::loa::settings::models::settings::CustomProvider;
using ::loa::settings::models::settings::FieldValue;
using ::loa::settings::models::settings::HarnessModel;
using ::loa::settings::models::settings::ModelOverride;
using ::loa::settings::models::settings::ModelSettings;
using ::loa::settings::models::settings::ModelToggle;
using ::loa::settings::models::settings::OverrideField;
using ::loa::settings::models::settings::OVERRIDE_FIELDS;
using ::loa::settings::models::settings::ProviderToggle;
using ::loa::settings::models::settings::RoleChain;
using ::loa::settings::models::settings::ValidationError;
using ::loa::settings::models::models_yml::AuthMode;
using ::loa::settings::models::models_yml::is_env_var_name;
using ::loa::settings::models::models_yml::is_provider_id;
using ::loa::settings::models::models_yml::OverrideKey;

} // namespace loa::view::settings::models

// The sign in page. `SignOut` lists a provider's stored sign ins to pick the one to remove;
// `RemoveCredential` removes one by `Credential::id`.
namespace loa::view::settings::models::signin {

namespace intent {
LOA_VIEW_RECORD(SignIn, ProviderKey key);
LOA_VIEW_RECORD(Cancel, ProviderKey key);
LOA_VIEW_RECORD(SubmitInput, ProviderKey key; std::string text);
LOA_VIEW_RECORD(OpenUrl, std::string url);
LOA_VIEW_RECORD(CopyUrl, std::string url);
LOA_VIEW_RECORD(SignOut, ProviderKey key);
LOA_VIEW_RECORD(RemoveCredential, ProviderKey key; std::optional<std::int64_t> credential);
} // namespace intent

using Intent = std::variant<intent::SignIn, intent::Cancel, intent::SubmitInput, intent::OpenUrl, intent::CopyUrl,
                            intent::SignOut, intent::RemoveCredential>;

} // namespace loa::view::settings::models::signin

// The model picker: a pick changes the session's model (roles are rows too, and picking one makes
// the session follow it) or the model a role resolves to.
namespace loa::view::settings::models::picker {

namespace target {
LOA_VIEW_RECORD(Session);
LOA_VIEW_RECORD(Role, std::string role);
} // namespace target

using Target = std::variant<target::Session, target::Role>;

namespace intent {
LOA_VIEW_RECORD(SetSessionModel, SessionModelChange change);
LOA_VIEW_RECORD(SetRoleModel, std::string role; ModelRef model);
LOA_VIEW_RECORD(Close);
} // namespace intent

using Intent = std::variant<intent::SetSessionModel, intent::SetRoleModel, intent::Close>;

} // namespace loa::view::settings::models::picker

// The model settings page: `Save` writes and reports the result back to the page.
namespace loa::view::settings::models::settings {

namespace intent {
LOA_VIEW_RECORD(Save, ModelSettings settings);
LOA_VIEW_RECORD(Reverted);
} // namespace intent

using Intent = std::variant<intent::Save, intent::Reverted>;

} // namespace loa::view::settings::models::settings

namespace loa::core {
template <>
struct StrEnum<loa::view::settings::models::AuthMode> {
    static constexpr std::array<std::string_view, 3> values{"apiKey", "none", "oauth"};
};
template <>
struct StrEnum<loa::view::settings::models::OverrideKey> {
    static constexpr std::array<std::string_view, 10> values{
        "name", "contextWindow", "maxContextWindow", "maxTokens", "reasoning",
        "input", "contextPromotionTarget", "compactionModel", "preferWebsockets", "cost"};
};
} // namespace loa::core
