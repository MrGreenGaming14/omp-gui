#pragma once

// The service behind the model screens, built from injected `Parts` (tests pass fakes).
// No function here accepts, stores or returns an API key value.

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/contracts/account.hpp"
#include "loa/contracts/async.hpp"
#include "loa/settings/models/config.hpp"
#include "loa/settings/models/error.hpp"
#include "loa/settings/models/files.hpp"
#include "loa/settings/models/keys.hpp"
#include "loa/settings/models/login.hpp"
#include "loa/settings/models/models_yml.hpp"
#include "loa/settings/models/rpc.hpp"
#include "loa/settings/models/selector.hpp"
#include "loa/settings/models/settings.hpp"
#include "loa/settings/models/workflows.hpp"

namespace loa::models {

using contracts::HarnessAccount;
using contracts::LoginUpdate;
using contracts::UrlOpener;
using settings::models::SettingsValidator;
using settings::models::files::OmpFiles;
using settings::models::files::OmpFilesResolver;
using settings::models::keys::EnvironmentPresence;
using settings::models::keys::KeySource;
using settings::models::login::Auth;
using settings::models::login::Credential;
using settings::models::login::LoginStrategy;
using settings::models::login::OmpProviderAccount;
using settings::models::login::ProviderEntry;
using settings::models::login::ProviderKey;
using settings::models::models_yml::ModelsYml;
using settings::models::rpc::OmpRpc;
using settings::models::selector::Catalog;
using settings::models::selector::ModelInfo;
using settings::models::selector::ModelRef;
using settings::models::selector::RoleAssignment;
using settings::models::selector::Selector;
using settings::models::settings::HarnessModel;
using settings::models::settings::ModelSettings;
using settings::models::settings::ValidationError;
namespace auth = settings::models::login::auth;

inline constexpr std::string_view OMP = "omp";

// A fixed directory, or the one omp reports (a successful answer is kept, a failure asked again).
using FilesSource = std::variant<OmpFiles, std::shared_ptr<OmpFilesResolver>>;

struct Parts {
    std::shared_ptr<OmpRpc> rpc;
    std::shared_ptr<OmpProviderAccount> omp_account;
    FilesSource files;
    std::shared_ptr<SettingsValidator> validator;
    std::shared_ptr<UrlOpener> opener;
    std::vector<std::shared_ptr<HarnessAccount>> harnesses;
    std::shared_ptr<EnvironmentPresence> environment;
};

struct SettingsLoad {
    ModelSettings settings;
    std::vector<std::string> known_models;
    friend bool operator==(const SettingsLoad&, const SettingsLoad&) = default;
};

// The progress a running login reports; defined in `login_updates.hpp`, which pulls in Asio.
struct LoginUpdates;

// Cheap to copy; copies share state.
class Backend {
  public:
    explicit Backend(Parts parts);

    [[nodiscard]] std::shared_ptr<OmpRpc> rpc() const;

    [[nodiscard]] contracts::Awaitable<std::expected<OmpFiles, std::string>> files() const;

    [[nodiscard]] contracts::Awaitable<settings::models::Result<
        std::pair<std::vector<settings::models::workflows::Workflow>, settings::models::workflows::WorkflowSnapshot>>>
    load_workflows() const;
    // Saves/deletes against the exact files last loaded. Arguments must outlive the coroutine.
    [[nodiscard]] contracts::Awaitable<settings::models::Result<>> save_workflow(
        const settings::models::workflows::Workflow& workflow, std::optional<std::string_view> previous_role,
        const settings::models::workflows::WorkflowSnapshot& snapshot) const;
    [[nodiscard]] contracts::Awaitable<settings::models::Result<>> delete_workflow(
        std::string_view role, const settings::models::workflows::WorkflowSnapshot& snapshot) const;

    // omp's login providers, providers omp reads an API key for, then one row per other harness.
    [[nodiscard]] contracts::Awaitable<std::vector<ProviderEntry>> providers() const;

    // Runs a login to its end on `executor`; starting another login of `key` ends this one.
    [[nodiscard]] std::shared_ptr<LoginUpdates> login(const asio::any_io_executor& executor, ProviderKey key) const;
    void submit_input(const ProviderKey& key, std::string text) const;
    void cancel(const ProviderKey& key) const;

    [[nodiscard]] std::expected<void, std::string> open_url(std::string_view url) const;

    // omp's stored credentials for the provider (active first), or another harness's one sign in.
    [[nodiscard]] contracts::Awaitable<std::expected<std::vector<Credential>, std::string>> credentials(ProviderKey key) const;
    // Returns what still signs the provider in, if anything.
    [[nodiscard]] contracts::Awaitable<std::expected<std::optional<std::string>, std::string>> sign_out(
        ProviderKey key, std::optional<std::int64_t> credential) const;

    [[nodiscard]] contracts::Awaitable<std::expected<Catalog, std::string>> catalog() const;
    // Keeps the thinking level the role had; omp validates the file before it is saved.
    [[nodiscard]] contracts::Awaitable<std::expected<void, std::string>> assign_role(std::string role, ModelRef model) const;

    // Models that cannot be listed (omp not running) leave the model lists empty.
    [[nodiscard]] contracts::Awaitable<std::expected<SettingsLoad, std::string>> load_settings() const;
    // Edits only changed keys; omp validates both files before either is written.
    [[nodiscard]] contracts::Awaitable<std::expected<ModelSettings, std::vector<ValidationError>>> save_settings(
        ModelSettings settings) const;

    struct Inner;

  private:
    std::shared_ptr<Inner> inner_;
};

} // namespace loa::models
