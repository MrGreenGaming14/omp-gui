#pragma once

// Sign-in and model config of one harness, plus native session conversion, as function rows.

#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/contracts/harness.hpp"

namespace loa::contracts {

struct SignInMethod {
    enum class Kind { Subscription, ApiKey, ApiKeyHelper, OAuthToken, ThirdParty, Other };
    Kind kind = Kind::Other;
    std::string other; // `Other`: a safe harness-supplied identifier
    friend bool operator==(const SignInMethod&, const SignInMethod&) = default;
};
struct SignedIn {
    SignInMethod method;
    friend bool operator==(const SignedIn&, const SignedIn&) = default;
};
struct SignedOut {
    friend bool operator==(const SignedOut&, const SignedOut&) = default;
};
// Never holds CLI output that could contain a credential.
struct SignInUnknown {
    std::string reason;
    friend bool operator==(const SignInUnknown&, const SignInUnknown&) = default;
};
using SignInState = std::variant<SignedIn, SignedOut, SignInUnknown>;

enum class LoginKind { Browser, DeviceCode, Console, Sso };

// Model and effort a harness is configured with outside any session.
struct ModelSettings {
    std::optional<std::string> model;
    std::optional<std::string> effort;
    friend bool operator==(const ModelSettings&, const ModelSettings&) = default;
};

// What a running login reports.
namespace login {
struct Url {
    std::string url;
    std::optional<std::string> launch_url;
    std::optional<std::string> instructions;
    friend bool operator==(const Url&, const Url&) = default;
};
struct Progress {
    std::string text;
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
    std::string reason;
    friend bool operator==(const Failed&, const Failed&) = default;
};
struct Cancelled {
    friend bool operator==(const Cancelled&, const Cancelled&) = default;
};
} // namespace login
using LoginUpdate =
    std::variant<login::Url, login::Progress, login::Prompt, login::Succeeded, login::Failed, login::Cancelled>;

struct SubmitInput {
    std::string text;
    friend bool operator==(const SubmitInput&, const SubmitInput&) = default;
};
struct CancelLogin {
    friend bool operator==(const CancelLogin&, const CancelLogin&) = default;
};
using LoginControl = std::variant<SubmitInput, CancelLogin>;

// Between a running login (on its own thread) and the sign-in screen: updates go to `on_update`
// on the login's thread; the screen pushes controls the login takes with `next`.
class LoginChannel {
  public:
    explicit LoginChannel(std::function<void(LoginUpdate)> on_update) : on_update_(std::move(on_update)) {}
    void update(LoginUpdate u) const {
        if (on_update_) on_update_(std::move(u));
    }
    void push(LoginControl c);
    // The next control, waiting up to `timeout`; `nullopt` on timeout.
    [[nodiscard]] std::optional<LoginControl> next(std::chrono::milliseconds timeout);
    [[nodiscard]] bool cancelled();

  private:
    std::function<void(LoginUpdate)> on_update_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<LoginControl> controls_;
    bool cancelled_ = false;
};

// A model provider a harness signs in to itself (omp's OAuth providers).
struct Provider {
    std::string id, name;
    bool available = true, authenticated = false;
    friend bool operator==(const Provider&, const Provider&) = default;
};

// A credential a harness stores for a provider (omp keeps several per provider).
struct StoredCredential {
    std::int64_t id = 0;
    std::string label, detail;
    bool active = false;
    friend bool operator==(const StoredCredential&, const StoredCredential&) = default;
};

// Sign-in state and model config of one harness. Every call blocks; unset rows are unsupported.
struct AccountOps {
    std::function<SignInState()> status;
    // Runs a login to its end; the result is also reported as `Succeeded`/`Failed`/`Cancelled`.
    std::function<Result<>(LoginKind, LoginChannel&)> login;
    std::function<Result<>()> logout;
    std::span<const std::string_view> efforts;
    std::function<std::optional<std::filesystem::path>()> config_path;
    std::function<Result<ModelSettings>()> read_model;
    std::function<Result<>(const ModelSettings&)> write_model;
    std::function<Availability()> availability;
    // Models the harness offers outside a session.
    std::function<Result<std::vector<HarnessModel>>()> models;
    // Per-provider sign-in (omp).
    std::function<Result<std::vector<Provider>>()> providers;
    std::function<Result<>(const std::string& provider, LoginChannel&)> login_provider;
    std::function<Result<std::vector<StoredCredential>>(const std::string& provider)> credentials;
    // Removes one stored credential; returns what still signs the provider in, if anything.
    std::function<Result<std::optional<std::string>>(const std::string& provider, std::int64_t id)> logout_credential;
};

// A native session file of a harness.
struct NativeSession {
    std::string harness;
    std::filesystem::path path;
    std::optional<std::string> project, title; // project: the harness's folder grouping
    std::int64_t modified = 0;                 // unix ms
    std::uint64_t size = 0;
    friend bool operator==(const NativeSession&, const NativeSession&) = default;
};

struct NativeOps {
    // Native sessions under the user's `home`.
    std::function<std::vector<NativeSession>(const std::filesystem::path& home)> list;
    // Reads a native session into the empty `sink`, keeping original timestamps.
    std::function<Result<>(const std::filesystem::path&, core::PatchSink&)> import;
    // Writes `dom` as a native session that imports back to an equal DOM.
    std::function<Result<>(const core::Dom&, const std::filesystem::path&)> export_;
};

// The account side of a harness row, for libs that sign in without running sessions (models).
struct HarnessAccount {
    HarnessMeta meta;
    AccountOps ops;
};

} // namespace loa::contracts
