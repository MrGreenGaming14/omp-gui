#pragma once

// The service behind the model screens: sign-in rows and logins of every harness, omp's stored
// credentials, the role picker catalog, the Models screen load/save and workflows. Every call
// blocks; logins run on their own threads. Nothing here accepts, stores or returns a key value.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/account.hpp"
#include "loa/settings/models.hpp"

namespace loa::models {

namespace omp = settings::omp;
inline constexpr std::string_view OMP = "omp";

struct Parts {
    // Account rows, omp's among them (`harness::accounts()` by default).
    std::vector<contracts::HarnessAccount> accounts;
    // none: the directory of the config file omp reports (asked again until it answers).
    std::optional<omp::OmpFiles> files;
    // omp checking candidate files before they are written.
    omp::Validator validator;
    omp::EnvPresence env = omp::env_present;
    std::function<Result<>(std::string_view url)> open_url;
};
// The real harness accounts, omp's validator and the platform URL opener.
[[nodiscard]] Parts default_parts();

struct SettingsLoad {
    omp::ModelSettings settings;
    std::vector<std::string> known_models; // `provider/id` of every model omp lists
    friend bool operator==(const SettingsLoad&, const SettingsLoad&) = default;
};
using Workflows = std::pair<std::vector<omp::Workflow>, omp::WorkflowSnapshot>;

class Service {
  public:
    explicit Service(Parts parts);
    ~Service(); // cancels and joins running logins
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    [[nodiscard]] Result<omp::OmpFiles> files();

    [[nodiscard]] Result<Workflows> load_workflows();
    [[nodiscard]] Result<> save_workflow(const omp::Workflow& workflow, std::optional<std::string_view> previous_role,
                                         const omp::WorkflowSnapshot& snapshot);
    [[nodiscard]] Result<> remove_workflow(std::string_view role, const omp::WorkflowSnapshot& snapshot);

    // omp's login providers (signed in, available, unavailable; by name), the providers omp reads
    // an API key for, then one row per other harness.
    [[nodiscard]] std::vector<omp::ProviderEntry> providers();

    // Runs a login on its own thread; `on_update` gets its progress there and one final
    // `Succeeded`/`Failed`/`Cancelled`. Starting another login of `key` cancels this one.
    void login(const omp::ProviderKey& key, std::function<void(contracts::LoginUpdate)> on_update);
    void submit_input(const omp::ProviderKey& key, std::string text);
    void cancel(const omp::ProviderKey& key);
    [[nodiscard]] Result<> open_url(std::string_view url) const;

    // omp's stored credentials of the provider (active first), or another harness's one sign-in.
    [[nodiscard]] Result<std::vector<omp::Credential>> credentials(const omp::ProviderKey& key);
    // Returns what still signs the provider in, if anything.
    [[nodiscard]] Result<std::optional<std::string>> sign_out(const omp::ProviderKey& key, std::optional<std::int64_t> credential);

    [[nodiscard]] Result<omp::Catalog> catalog();
    // Keeps the thinking level the role had; omp validates the file before it is saved.
    [[nodiscard]] Result<> assign_role(std::string_view role, const omp::ModelRef& model);

    // Models that cannot be listed (omp not running) leave the model lists empty.
    [[nodiscard]] Result<SettingsLoad> load_settings();
    // Edits only changed keys of what `load_settings` showed; omp validates both files before
    // either is written.
    [[nodiscard]] std::expected<omp::ModelSettings, std::vector<omp::ValidationError>> save_settings(const omp::ModelSettings& settings);

    struct State;

  private:
    std::unique_ptr<State> s_;
};

} // namespace loa::models
