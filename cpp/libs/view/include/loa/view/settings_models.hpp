#pragma once

// The models screen: provider sign in (`signin`), the session's model (`picker`)
// and omp's model settings (`settings`), mirrored from the model settings domain.

#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/core/value.hpp"
#include "loa/settings/models/login.hpp"
#include "loa/settings/models/selector.hpp"
#include "loa/settings/models/settings.hpp"

namespace loa::view::settings::models {

using ModelRef = ::loa::settings::models::selector::ModelRef;
using ModelInfo = ::loa::settings::models::selector::ModelInfo;
using RoleAssignment = ::loa::settings::models::selector::RoleAssignment;
using Catalog = ::loa::settings::models::selector::Catalog;

// The session's model as its `<session>` element records it (`model`, `model_role`).
struct SessionModel {
    // Model selector, `provider/id` or a bare id some harnesses write.
    std::optional<std::string> model;
    // The role the model was picked through, when it follows one.
    std::optional<std::string> role;

    friend bool operator==(const SessionModel&, const SessionModel&) = default;
};

// A model picked for the session: through `role` it follows that role, without one it follows none.
struct SessionModelChange {
    ModelRef model;
    std::optional<std::string> role;

    friend bool operator==(const SessionModelChange&, const SessionModelChange&) = default;
};

using ProviderKey = ::loa::settings::models::login::ProviderKey;
namespace auth = ::loa::settings::models::login::auth;
using Auth = ::loa::settings::models::login::Auth;
using ProviderEntry = ::loa::settings::models::login::ProviderEntry;
using Credential = ::loa::settings::models::login::Credential;

// A pending prompt of a running login and what the user typed so far.
struct LoginPrompt {
    std::string message;
    std::optional<std::string> placeholder;
    std::string input;

    friend bool operator==(const LoginPrompt&, const LoginPrompt&) = default;
};

// What a row shows about its login.
namespace login_state {
struct Idle {
    friend bool operator==(const Idle&, const Idle&) = default;
};
// Sign in requested, waiting for the URL; progress so far is carried into `Browser`.
struct Starting {
    std::optional<std::string> progress;
    friend bool operator==(const Starting&, const Starting&) = default;
};
// Browser step: URL shown and copyable, waiting for the user to finish.
struct Browser {
    std::string url;
    // The URL the Copy button writes: the launch URL when the harness sent one, the full URL otherwise.
    std::string copy_url;
    std::optional<std::string> instructions;
    // The latest progress message.
    std::optional<std::string> progress;
    std::optional<LoginPrompt> prompt;
    friend bool operator==(const Browser&, const Browser&) = default;
};
struct Succeeded {
    std::optional<std::string> account;
    friend bool operator==(const Succeeded&, const Succeeded&) = default;
};
struct Failed {
    std::string message;
    friend bool operator==(const Failed&, const Failed&) = default;
};
struct Cancelled {
    friend bool operator==(const Cancelled&, const Cancelled&) = default;
};
} // namespace login_state

struct LoginState {
    std::variant<login_state::Idle, login_state::Starting, login_state::Browser, login_state::Succeeded,
                 login_state::Failed, login_state::Cancelled>
        value;

    // Whether a login is running for the row.
    [[nodiscard]] bool is_running() const noexcept;

    friend bool operator==(const LoginState&, const LoginState&) = default;
};

// Progress of a running login, as the harness reports it.
namespace login_update {
struct Url {
    std::string url;
    std::optional<std::string> launch_url;
    std::optional<std::string> instructions;
    friend bool operator==(const Url&, const Url&) = default;
};
struct Progress {
    std::string message;
    friend bool operator==(const Progress&, const Progress&) = default;
};
struct Prompt {
    std::string message;
    std::optional<std::string> placeholder;
    friend bool operator==(const Prompt&, const Prompt&) = default;
};
struct Succeeded {
    std::optional<std::string> account;
    friend bool operator==(const Succeeded&, const Succeeded&) = default;
};
struct Failed {
    std::string message;
    friend bool operator==(const Failed&, const Failed&) = default;
};
struct Cancelled {
    friend bool operator==(const Cancelled&, const Cancelled&) = default;
};
} // namespace login_update

using LoginUpdate = std::variant<login_update::Url, login_update::Progress, login_update::Prompt,
                                 login_update::Succeeded, login_update::Failed, login_update::Cancelled>;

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

// The sign in page.
namespace loa::view::settings::models::signin {

// What the app acts on.
namespace intent {
// Start this provider's login with its harness.
struct SignIn {
    ProviderKey key;
    friend bool operator==(const SignIn&, const SignIn&) = default;
};
// Abort the running login.
struct Cancel {
    ProviderKey key;
    friend bool operator==(const Cancel&, const Cancel&) = default;
};
// Answer the running login's prompt.
struct SubmitInput {
    ProviderKey key;
    std::string text;
    friend bool operator==(const SubmitInput&, const SubmitInput&) = default;
};
// Open a login's URL in the system browser.
struct OpenUrl {
    std::string url;
    friend bool operator==(const OpenUrl&, const OpenUrl&) = default;
};
// Put a login's URL on the clipboard.
struct CopyUrl {
    std::string url;
    friend bool operator==(const CopyUrl&, const CopyUrl&) = default;
};
// List the stored sign ins of a signed in provider, to pick the one to remove.
struct SignOut {
    ProviderKey key;
    friend bool operator==(const SignOut&, const SignOut&) = default;
};
// Remove the stored sign in `credential` (a `Credential::id`) of the provider.
struct RemoveCredential {
    ProviderKey key;
    std::optional<std::int64_t> credential;
    friend bool operator==(const RemoveCredential&, const RemoveCredential&) = default;
};
} // namespace intent

using Intent = std::variant<intent::SignIn, intent::Cancel, intent::SubmitInput, intent::OpenUrl, intent::CopyUrl,
                            intent::SignOut, intent::RemoveCredential>;

} // namespace loa::view::settings::models::signin

// The model picker.
namespace loa::view::settings::models::picker {

// What a pick changes.
namespace target {
// The session's model; roles are rows too, and picking one makes the session follow it.
struct Session {
    friend bool operator==(const Session&, const Session&) = default;
};
// The model a role resolves to.
struct Role {
    std::string role;
    friend bool operator==(const Role&, const Role&) = default;
};
} // namespace target

using Target = std::variant<target::Session, target::Role>;

// What the app acts on.
namespace intent {
// Switch the session's model, following the change's role (or none).
struct SetSessionModel {
    SessionModelChange change;
    friend bool operator==(const SetSessionModel&, const SetSessionModel&) = default;
};
// Assign `model` to `role` in the harness config.
struct SetRoleModel {
    std::string role;
    ModelRef model;
    friend bool operator==(const SetRoleModel&, const SetRoleModel&) = default;
};
// Dismissed without a pick.
struct Close {
    friend bool operator==(const Close&, const Close&) = default;
};
} // namespace intent

using Intent = std::variant<intent::SetSessionModel, intent::SetRoleModel, intent::Close>;

} // namespace loa::view::settings::models::picker

// The model settings page.
namespace loa::view::settings::models::settings {

// What the app acts on.
namespace intent {
// Write these settings, then report the result back to the page.
struct Save {
    ModelSettings settings;
    friend bool operator==(const Save&, const Save&) = default;
};
// The unsaved changes were dropped.
struct Reverted {
    friend bool operator==(const Reverted&, const Reverted&) = default;
};
} // namespace intent

using Intent = std::variant<intent::Save, intent::Reverted>;

} // namespace loa::view::settings::models::settings

// `loa::core::as_str` and `parse` texts (Rust `str_enum!`).
namespace loa::core {
template <>
struct StrEnum<loa::view::settings::models::AuthMode> {
    static constexpr std::array<std::string_view, 3> values{"apiKey", "none", "oauth"};
};
template <>
struct StrEnum<loa::view::settings::models::OverrideKey> {
    static constexpr std::array<std::string_view, 10> values{"name",
                                                            "contextWindow",
                                                            "maxContextWindow",
                                                            "maxTokens",
                                                            "reasoning",
                                                            "input",
                                                            "contextPromotionTarget",
                                                            "compactionModel",
                                                            "preferWebsockets",
                                                            "cost"};
};
} // namespace loa::core
