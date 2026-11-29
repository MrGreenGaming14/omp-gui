#pragma once

// omp's own settings files, edited in place: `config.yml` (roles, fallback chains, enabled
// models and providers), `models.yml` (custom providers, model overrides), agent files and
// workflows (`RULES.md` sections). Plus the model selector grammar, credential sources, the
// login/RPC values omp sends, and the Models screen's read/diff-apply.
//
// Every YAML edit rewrites only the touched key's lines and is checked: the new text must
// parse to the old document with exactly the intended change, otherwise it is refused.

#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "loa/runtime/fs.hpp"
#include "loa/settings/settings.hpp"

namespace loa::settings::omp {

// ---- YAML documents ----

using Path = std::span<const std::string_view>;

// A YAML document whose root is a block mapping (or empty). Values are JSON values:
// mappings are ordered objects, scalars resolve like YAML 1.2 core.
class YamlDoc {
  public:
    // `what` names the document in errors (usually its path).
    [[nodiscard]] static Result<YamlDoc> parse(std::string_view text, std::string what);
    [[nodiscard]] const std::string& text() const noexcept { return text_; }
    [[nodiscard]] const json::Value& root() const noexcept { return root_; }
    [[nodiscard]] const json::Value* get(Path path) const;
    [[nodiscard]] const json::Value* get(std::initializer_list<std::string_view> p) const { return get(Path(p.begin(), p.size())); }
    // Sets `path`, creating parent mappings.
    [[nodiscard]] Result<> set(Path path, json::Value value);
    [[nodiscard]] Result<> set(std::initializer_list<std::string_view> p, json::Value v) { return set(Path(p.begin(), p.size()), std::move(v)); }
    // Removes `path` and parents left empty; false when it was absent.
    [[nodiscard]] Result<bool> remove(Path path);
    [[nodiscard]] Result<bool> remove(std::initializer_list<std::string_view> p) { return remove(Path(p.begin(), p.size())); }

  private:
    YamlDoc(std::string text, json::Value root, std::string what) : text_(std::move(text)), root_(std::move(root)), what_(std::move(what)) {}
    Result<> commit(std::string text, json::Value expected, Path path);
    std::string text_;
    json::Value root_;
    std::string what_;
};

// ---- selectors ----

inline constexpr std::array<std::string_view, 9> THINKING_LEVELS = {"off", "minimal", "low", "medium", "high", "xhigh", "max", "auto", "inherit"};
// Chat roles in omp's picker order, and model-kind roles (no thinking suffix).
inline constexpr std::array<std::string_view, 11> CHAT_ROLES = {"default", "smol", "slow", "vision", "plan", "commit", "tiny", "memory", "task", "advisor", "widget"};
inline constexpr std::array<std::string_view, 5> KIND_ROLES = {"image", "web", "speech", "dictation", "judge"};
[[nodiscard]] bool is_kind_role(std::string_view role) noexcept;
[[nodiscard]] Result<> validate_role_name(std::string_view role);

// One candidate of a role or fallback chain: a model selector (`provider/model`, bare id,
// glob) or a role written `@role`, with an optional `:thinking` suffix.
struct Selector {
    bool role = false;
    std::string name;
    std::optional<std::string> thinking;

    [[nodiscard]] static Result<Selector> parse(std::string_view text);
    [[nodiscard]] Result<> validate() const;
    [[nodiscard]] std::string to_string() const;
    friend bool operator==(const Selector&, const Selector&) = default;
};

// One model as omp's `set_model` takes it.
struct ModelRef {
    std::string provider;
    std::string id;
    // Splits `provider/id` at the first `/` (ids may contain `/`).
    [[nodiscard]] static std::optional<ModelRef> parse(std::string_view selector);
    [[nodiscard]] std::string selector() const { return provider + "/" + id; }
    friend auto operator<=>(const ModelRef&, const ModelRef&) = default;
};

// What the model picker offers.
struct PickerModel {
    ModelRef model;
    std::string name;          // empty: the id
    std::string provider_name; // empty: the provider id
    friend bool operator==(const PickerModel&, const PickerModel&) = default;
};
struct RoleModel {
    std::string role;
    ModelRef model;
    friend bool operator==(const RoleModel&, const RoleModel&) = default;
};
struct Catalog {
    std::vector<PickerModel> models;
    std::vector<RoleModel> roles;
    friend bool operator==(const Catalog&, const Catalog&) = default;
};

// `*` and `?` glob over bytes, and whether an `enabledModels` pattern selects `provider/id`.
[[nodiscard]] bool glob_match(std::string_view pattern, std::string_view text) noexcept;
[[nodiscard]] bool pattern_matches(std::string_view pattern, std::string_view provider, std::string_view id);

// ---- omp's files and validation ----

struct OmpFiles {
    std::filesystem::path agent_dir;
    [[nodiscard]] std::filesystem::path config() const { return agent_dir / "config.yml"; }
    [[nodiscard]] std::filesystem::path models() const { return agent_dir / "models.yml"; }
    [[nodiscard]] std::filesystem::path rules() const { return agent_dir / "RULES.md"; }
    friend bool operator==(const OmpFiles&, const OmpFiles&) = default;
};

// omp itself checking a candidate file before it is saved (the harness provides it).
struct Validator {
    // `expected`: each edited setting's dotted path and the value omp must read back.
    std::function<Result<>(std::string text, std::vector<std::pair<std::string, json::Value>> expected)> config;
    std::function<Result<>(std::string text)> models;
};

// ---- config.yml ----

struct RoleAssignment {
    std::string role;
    std::vector<Selector> candidates;
    friend bool operator==(const RoleAssignment&, const RoleAssignment&) = default;
};

// `retry.fallbackChains.<key>`: a role, a `provider/model`, or `provider/*`.
struct ChainKey {
    enum class Kind : std::uint8_t { Role, Model, Provider } kind = Kind::Role;
    std::string value;
    [[nodiscard]] static Result<ChainKey> parse(std::string_view text);
    [[nodiscard]] Result<> validate() const;
    [[nodiscard]] std::string yaml_key() const { return kind == Kind::Provider ? value + "/*" : value; }
    friend auto operator<=>(const ChainKey&, const ChainKey&) = default;
};
struct FallbackChain {
    ChainKey key;
    std::vector<Selector> fallbacks; // empty: no fallback
    friend bool operator==(const FallbackChain&, const FallbackChain&) = default;
};

// An entry of a path scopable list: one value everywhere, or values for some paths.
struct ScopedEntry {
    std::string value;              // when `paths` is empty
    std::vector<std::string> paths; // path scoped
    std::vector<std::string> values;
    [[nodiscard]] bool everywhere() const noexcept { return paths.empty(); }
    friend bool operator==(const ScopedEntry&, const ScopedEntry&) = default;
};
enum class ScopedList : std::uint8_t { EnabledModels, EnabledProviders, DisabledProviders };

class OmpConfig {
  public:
    // A missing file is an empty config.
    [[nodiscard]] static Result<OmpConfig> load(const std::filesystem::path& path);
    [[nodiscard]] const std::string& text() const noexcept { return doc_.text(); }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return file_.path(); }
    [[nodiscard]] bool is_edited() const noexcept { return !touched_.empty(); }
    // Writes atomically; `conflict` when the file changed since it was loaded.
    [[nodiscard]] Result<> save();
    // Asks omp whether it reads the edited settings back as written.
    [[nodiscard]] Result<> validate(const Validator& validator) const;

    [[nodiscard]] Result<std::vector<RoleAssignment>> model_roles() const;
    [[nodiscard]] Result<std::optional<RoleAssignment>> model_role(std::string_view role) const;
    [[nodiscard]] Result<> set_model_role(std::string_view role, std::span<const Selector> candidates);
    [[nodiscard]] Result<bool> clear_model_role(std::string_view role);
    [[nodiscard]] Result<std::vector<FallbackChain>> fallback_chains() const;
    [[nodiscard]] Result<> set_fallback_chain(const ChainKey& key, std::span<const Selector> fallbacks);
    [[nodiscard]] Result<bool> clear_fallback_chain(const ChainKey& key);
    // Malformed entries (which omp ignores) are skipped; an empty list removes the key.
    [[nodiscard]] std::vector<ScopedEntry> scoped_list(ScopedList list) const;
    [[nodiscard]] Result<> set_scoped_list(ScopedList list, std::span<const ScopedEntry> entries);
    [[nodiscard]] std::vector<std::string> provider_order() const;
    [[nodiscard]] Result<> set_provider_order(std::span<const std::string> providers);

  private:
    OmpConfig(YamlDoc doc, runtime::fs::Snapshot file) : doc_(std::move(doc)), file_(std::move(file)) {}
    Result<> set(Path path, json::Value value);
    Result<bool> remove(Path path);
    YamlDoc doc_;
    runtime::fs::Snapshot file_;
    std::vector<std::vector<std::string>> touched_;
};

// ---- models.yml ----

inline constexpr std::array<std::string_view, 14> APIS = {
    "openai-completions", "openai-responses", "openai-codex-responses", "azure-openai-responses", "anthropic-messages",
    "bedrock-converse-stream", "google-generative-ai", "google-gemini-cli", "google-vertex", "typesafe",
    "openrouter-decisions", "openai-decisions", "google-decisions", "workers-ai-systemone"};
inline constexpr std::array<std::string_view, 7> DISCOVERY_TYPES = {"ollama", "llama.cpp", "lm-studio", "openai-models-list", "proxy", "litellm", "apple-foundation-models"};

enum class AuthMode : std::uint8_t { ApiKey, None, OAuth };
constexpr std::array<std::string_view, 3> names(AuthMode) { return {"apiKey", "none", "oauth"}; }
enum class Modality : std::uint8_t { Text, Image };
constexpr std::array<std::string_view, 2> names(Modality) { return {"text", "image"}; }
enum class OverrideKey : std::uint8_t {
    Name, ContextWindow, MaxContextWindow, MaxTokens, Reasoning, Input, ContextPromotionTarget, CompactionModel, PreferWebsockets, Cost
};
constexpr std::array<std::string_view, 10> names(OverrideKey) {
    return {"name", "contextWindow", "maxContextWindow", "maxTokens", "reasoning", "input", "contextPromotionTarget", "compactionModel", "preferWebsockets", "cost"};
}

[[nodiscard]] bool is_env_var_name(std::string_view name) noexcept; // upper case, digits, `_`
[[nodiscard]] bool is_provider_id(std::string_view id) noexcept;    // letters, digits, `-_.`

// Per million token USD rates.
struct ModelCost {
    double input = 0, output = 0, cache_read = 0, cache_write = 0;
    friend bool operator==(const ModelCost&, const ModelCost&) = default;
};
LOA_FIELDS(ModelCost) {
    f("input", s.input);
    f("output", s.output);
    f("cacheRead", s.cache_read);
    f("cacheWrite", s.cache_write);
}

// What `apiKey` holds: an env var `name`, a `!command` (never exposed) or an inline key (never reported).
enum class KeyKind : std::uint8_t { EnvVar, Command, Literal };

struct CustomModel {
    std::string id;
    std::optional<std::string> name, api;
    std::optional<bool> reasoning;
    std::optional<std::vector<Modality>> input;
    std::optional<std::uint64_t> context_window, max_tokens;
    std::optional<ModelCost> cost;
    friend bool operator==(const CustomModel&, const CustomModel&) = default;
};
LOA_FIELDS(CustomModel) {
    f("id", s.id, Required);
    f("name", s.name);
    f("api", s.api);
    f("reasoning", s.reasoning);
    f("input", s.input);
    f("contextWindow", s.context_window);
    f("maxTokens", s.max_tokens);
    f("cost", s.cost);
}

// A per model override as read; keys this editor does not model are listed in `other`.
struct ModelOverrides {
    std::optional<std::string> name;
    std::optional<std::uint64_t> context_window, max_context_window, max_tokens;
    std::optional<bool> reasoning;
    std::optional<std::vector<Modality>> input;
    std::optional<std::string> context_promotion_target, compaction_model;
    std::optional<bool> prefer_websockets;
    std::optional<ModelCost> cost;
    std::vector<std::string> other;
    friend bool operator==(const ModelOverrides&, const ModelOverrides&) = default;
};

// A `providers.<id>` entry as read.
struct YmlProvider {
    std::string id;
    std::optional<std::string> base_url, api;
    std::optional<KeyKind> api_key;
    std::string api_key_env; // when `api_key == EnvVar`
    std::optional<AuthMode> auth;
    std::optional<bool> auth_header;
    std::optional<std::string> discovery;
    std::vector<CustomModel> models;
    std::vector<std::pair<std::string, ModelOverrides>> overrides;
    friend bool operator==(const YmlProvider&, const YmlProvider&) = default;
};

// What `set_custom_provider` writes. Empty optionals remove the key.
struct ProviderEdit {
    std::string id;
    std::optional<std::string> base_url, api;
    // none: keep `apiKey` as is; "": remove it; `NAME`: an env var; `!cmd`: a command.
    std::optional<std::string> api_key;
    std::optional<AuthMode> auth;
    std::optional<bool> auth_header;
    std::optional<std::string> discovery;
    std::vector<CustomModel> models;
};

// One override value; the type follows the key (text, count, flag, modalities, cost).
using OverrideValue = std::variant<std::string, std::uint64_t, bool, std::vector<Modality>, ModelCost>;

class ModelsYml {
  public:
    [[nodiscard]] static Result<ModelsYml> load(const std::filesystem::path& path);
    [[nodiscard]] const std::string& text() const noexcept { return doc_.text(); }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return file_.path(); }
    [[nodiscard]] Result<> save();
    [[nodiscard]] Result<> validate(const Validator& validator) const { return validator.models(doc_.text()); }

    [[nodiscard]] std::vector<YmlProvider> providers() const;
    [[nodiscard]] std::optional<YmlProvider> provider(std::string_view id) const;
    // Only the edited keys change; `headers`, `compat`, `modelOverrides`... stay.
    [[nodiscard]] Result<> set_custom_provider(const ProviderEdit& p);
    [[nodiscard]] Result<bool> remove_provider(std::string_view id);
    [[nodiscard]] Result<> set_override(std::string_view provider, std::string_view model, OverrideKey key, const OverrideValue& value);
    // An override left empty is removed, and a provider left empty too.
    [[nodiscard]] Result<bool> clear_override(std::string_view provider, std::string_view model, OverrideKey key);

  private:
    ModelsYml(YamlDoc doc, runtime::fs::Snapshot file) : doc_(std::move(doc)), file_(std::move(file)) {}
    YamlDoc doc_;
    runtime::fs::Snapshot file_;
};

// ---- credential sources (never values) ----

struct KeySource {
    enum class Kind : std::uint8_t {
        ConfigEnvironment, // models.yml names env var `name`
        SecretCommand,     // models.yml runs a secret command
        ConfigEntry,       // models.yml holds an inline key
        Environment,       // omp's built-in variable `name` is set
        NotConfigured,
    } kind = Kind::NotConfigured;
    std::string name;
    friend bool operator==(const KeySource&, const KeySource&) = default;
};
// Presence only; the default checks the process environment.
using EnvPresence = std::function<bool(std::string_view name)>;
[[nodiscard]] bool env_present(std::string_view name);
[[nodiscard]] KeySource credential_source(const ModelsYml& models, std::string_view provider, std::span<const std::string_view> env_names,
                                          const EnvPresence& env = env_present);
[[nodiscard]] std::string key_instructions(std::string_view provider, const KeySource& source, std::span<const std::string_view> env_names);
// omp's built-in key variables for `provider`, in its fallback order.
[[nodiscard]] std::span<const std::string_view> builtin_environment_names(std::string_view provider) noexcept;

// ---- sign-in rows ----

struct ProviderKey {
    std::string harness;
    std::string provider;
    friend auto operator<=>(const ProviderKey&, const ProviderKey&) = default;
};
namespace auth {
struct Login {
    bool signed_in = false;
    std::optional<std::string> account;
    friend bool operator==(const Login&, const Login&) = default;
};
struct ApiKey {
    std::optional<std::string> configured_via; // env var or config key
    std::string instructions;
    friend bool operator==(const ApiKey&, const ApiKey&) = default;
};
struct Unavailable {
    std::string reason;
    friend bool operator==(const Unavailable&, const Unavailable&) = default;
};
} // namespace auth
using Auth = std::variant<auth::Login, auth::ApiKey, auth::Unavailable>;
struct ProviderEntry {
    ProviderKey key;
    std::string name;
    std::string harness_name;
    Auth auth;
    friend bool operator==(const ProviderEntry&, const ProviderEntry&) = default;
};
struct Credential {
    std::optional<std::int64_t> id; // none: the harness keeps one sign-in
    std::string label, detail;
    bool active = false;
    friend bool operator==(const Credential&, const Credential&) = default;
};

// ---- omp RPC values (JSON through `from_json`/`to_json`) ----

struct LoginProvider {
    std::string id, name;
    bool available = false, authenticated = false;
    friend bool operator==(const LoginProvider&, const LoginProvider&) = default;
};
LOA_FIELDS(LoginProvider) {
    f("id", s.id, Required);
    f("name", s.name, Required);
    f("available", s.available, Required);
    f("authenticated", s.authenticated, Required);
}
struct ThinkingConfig {
    std::string mode;
    std::vector<std::string> efforts;
    std::optional<std::string> default_level;
    friend bool operator==(const ThinkingConfig&, const ThinkingConfig&) = default;
};
LOA_FIELDS(ThinkingConfig) {
    f("mode", s.mode, Required);
    f("efforts", s.efforts);
    f("defaultLevel", s.default_level);
}
// omp's `ModelInfo`; keys the picker does not use stay in `extra`.
struct ModelInfo {
    std::string id, name, provider, api;
    bool reasoning = false;
    std::vector<std::string> input;
    ModelCost cost;
    std::optional<std::uint64_t> context_window, max_tokens;
    std::optional<ThinkingConfig> thinking;
    json::Object extra;
    [[nodiscard]] std::string selector() const { return provider + "/" + id; }
    friend bool operator==(const ModelInfo&, const ModelInfo&) = default;
};
LOA_FIELDS(ModelInfo) {
    f("id", s.id, Required);
    f("name", s.name, Required);
    f("provider", s.provider, Required);
    f("api", s.api);
    f("reasoning", s.reasoning);
    f("input", s.input);
    f("cost", s.cost);
    f("contextWindow", s.context_window);
    f("maxTokens", s.max_tokens);
    f("thinking", s.thinking);
    f("", s.extra);
}
struct LogoutAccount {
    std::int64_t credential_id = 0;
    std::string provider, label, detail;
    std::string kind; // `oauth` or `api_key` (JSON `type`)
    bool active = false;
    friend bool operator==(const LogoutAccount&, const LogoutAccount&) = default;
};
LOA_FIELDS(LogoutAccount) {
    f("credentialId", s.credential_id, Required);
    f("provider", s.provider, Required);
    f("label", s.label, Required);
    f("detail", s.detail, Required);
    f("type", s.kind, Required);
    f("active", s.active, Required);
}

// Login UI frames omp sends while a `login` runs (`extension_ui_request`, tagged `method`).
struct OpenUrl {
    std::string id, url;
    std::optional<std::string> launch_url, instructions;
    friend bool operator==(const OpenUrl&, const OpenUrl&) = default;
};
LOA_FIELDS(OpenUrl) {
    f("id", s.id, Required);
    f("url", s.url, Required);
    f("launchUrl", s.launch_url);
    f("instructions", s.instructions);
}
struct Notify {
    std::string id, message;
    std::optional<std::string> notify_type;
    friend bool operator==(const Notify&, const Notify&) = default;
};
LOA_FIELDS(Notify) {
    f("id", s.id, Required);
    f("message", s.message, Required);
    f("notifyType", s.notify_type);
}
struct Input {
    std::string id, title;
    std::optional<std::string> placeholder;
    std::optional<std::uint64_t> timeout;
    friend bool operator==(const Input&, const Input&) = default;
};
LOA_FIELDS(Input) {
    f("id", s.id, Required);
    f("title", s.title, Required);
    f("placeholder", s.placeholder);
    f("timeout", s.timeout);
}
struct Cancel {
    std::string id, target_id;
    friend bool operator==(const Cancel&, const Cancel&) = default;
};
LOA_FIELDS(Cancel) {
    f("id", s.id, Required);
    f("targetId", s.target_id, Required);
}
using LoginUiRequest = std::variant<OpenUrl, Notify, Input, Cancel>;
[[nodiscard]] Result<LoginUiRequest> login_ui_request(const json::Value& frame);
[[nodiscard]] json::Value to_json(const LoginUiRequest& request);

// The host's answer to an `input` request (`extension_ui_response`): a value or a cancel.
struct UiResponse {
    std::string id;
    std::optional<std::string> value; // none: cancelled
    friend bool operator==(const UiResponse&, const UiResponse&) = default;
};
[[nodiscard]] json::Value to_json(const UiResponse& response);
[[nodiscard]] Result<UiResponse> ui_response(const json::Value& v);

// ---- agent files: Markdown with YAML frontmatter ----

// User agents live in `<agent_dir>/agents/`, project ones in `<project>/.omp/agents/`;
// `<name>.md.disabled` is disabled. Unedited text round-trips byte for byte.
class Agent {
  public:
    [[nodiscard]] static Result<Agent> parse(std::string_view text);
    [[nodiscard]] static Result<Agent> create(std::string_view name, std::string_view description);

    [[nodiscard]] std::string name() const { return str("name").value_or(""); }
    [[nodiscard]] std::string description() const { return str("description").value_or(""); }
    [[nodiscard]] std::optional<std::string> thinking_level() const { return str("thinkingLevel"); }
    // `model`: one entry or a fallback chain.
    [[nodiscard]] std::optional<std::vector<std::string>> model() const { return list("model"); }
    [[nodiscard]] std::optional<std::vector<std::string>> tools() const { return list("tools"); }
    [[nodiscard]] std::optional<std::vector<std::string>> spawns() const { return list("spawns"); }
    [[nodiscard]] const std::string& body() const noexcept { return body_; }

    // none removes the key; a string sets a scalar, a list a sequence (`model` with one entry stays scalar).
    [[nodiscard]] Result<> set(std::string_view key, std::optional<std::vector<std::string>> value);
    [[nodiscard]] Result<> set(std::string_view key, std::string value) { return front_.set({key}, json::Value(std::move(value))); }
    void set_body(std::string body) { body_ = std::move(body); }
    [[nodiscard]] std::string to_text() const;

  private:
    Agent(std::string open, std::string close, bool crlf, YamlDoc front, std::string body)
        : open_(std::move(open)), close_(std::move(close)), crlf_(crlf), front_(std::move(front)), body_(std::move(body)) {}
    [[nodiscard]] std::optional<std::string> str(std::string_view key) const;
    [[nodiscard]] std::optional<std::vector<std::string>> list(std::string_view key) const;
    std::string open_, close_;
    bool crlf_ = false;
    YamlDoc front_;
    std::string body_;
};

struct AgentFile {
    Agent agent;
    std::filesystem::path path;
    bool project = false; // from `<project>/.omp/agents`
    bool enabled = true;
};
struct AgentList {
    std::vector<AgentFile> files;                              // by name
    std::vector<std::pair<std::filesystem::path, Error>> broken; // by path
};
[[nodiscard]] AgentList list_agents(const std::filesystem::path& agent_dir, const std::optional<std::filesystem::path>& project);

struct FieldError {
    std::string field, message;
    friend bool operator==(const FieldError&, const FieldError&) = default;
};
// Tool and agent names are checked only against non-empty lists.
[[nodiscard]] std::vector<FieldError> validate_agent(const Agent& agent, std::span<const std::string> known_tools,
                                                     std::span<const std::string> known_agents);
// Writes `<dir>/<name>.md` atomically; without `overwrite`, refuses an existing file or `.md.disabled` twin.
[[nodiscard]] Result<std::filesystem::path> write_agent(const std::filesystem::path& dir, const Agent& agent, bool overwrite);
// Renames `.md` <-> `.md.disabled`; returns the new path.
[[nodiscard]] Result<std::filesystem::path> set_agent_enabled(const std::filesystem::path& path, bool enabled);
[[nodiscard]] Result<> remove_agent(const std::filesystem::path& path);

// ---- the Models screen ----

// Another harness's own default model and effort (Claude Code, Codex).
struct HarnessModel {
    std::string harness, name, config_path, model, effort;
    std::vector<std::string> efforts;
    friend bool operator==(const HarnessModel&, const HarnessModel&) = default;
};
// `chain[0]` is the primary (`modelRoles.<role>`), the rest its fallbacks.
struct RoleChain {
    std::string role;
    std::vector<std::string> chain;
    friend bool operator==(const RoleChain&, const RoleChain&) = default;
};
struct ModelToggle {
    std::string selector;
    bool enabled = false;
    friend bool operator==(const ModelToggle&, const ModelToggle&) = default;
};
struct ProviderToggle {
    std::string id, name;
    bool enabled = false;
    friend bool operator==(const ProviderToggle&, const ProviderToggle&) = default;
};
using FieldValue = std::variant<std::string, std::int64_t, double, bool>;
struct OverrideField {
    std::string key;
    FieldValue value;
    friend bool operator==(const OverrideField&, const OverrideField&) = default;
};
struct ModelOverride {
    std::string selector;
    std::vector<OverrideField> fields;
    friend bool operator==(const ModelOverride&, const ModelOverride&) = default;
};
// A models.yml provider; the key is only ever an env var name.
struct CustomProvider {
    std::string id, base_url, api;
    AuthMode auth = AuthMode::ApiKey;
    std::string api_key_env;
    std::vector<std::string> models;
    friend bool operator==(const CustomProvider&, const CustomProvider&) = default;
};
struct ModelSettings {
    std::vector<RoleChain> roles;
    std::vector<ModelToggle> models;
    std::vector<ProviderToggle> providers;
    std::vector<ModelOverride> overrides;
    std::vector<CustomProvider> custom_providers;
    std::vector<HarnessModel> harnesses;
    friend bool operator==(const ModelSettings&, const ModelSettings&) = default;
};
struct ValidationError {
    std::string location, message;
    friend bool operator==(const ValidationError&, const ValidationError&) = default;
};
// The override fields the screen edits, in order.
inline constexpr std::array<OverrideKey, 8> OVERRIDE_FIELDS = {
    OverrideKey::Name, OverrideKey::ContextWindow, OverrideKey::MaxContextWindow, OverrideKey::MaxTokens,
    OverrideKey::Reasoning, OverrideKey::ContextPromotionTarget, OverrideKey::CompactionModel, OverrideKey::PreferWebsockets};

[[nodiscard]] Result<ModelSettings> read_settings(const OmpConfig& config, const ModelsYml& models, std::span<const ModelInfo> available,
                                                  const std::unordered_map<std::string, std::string>& provider_names);
struct Edited {
    bool config = false, models = false;
    friend bool operator==(const Edited&, const Edited&) = default;
};
// Applies `after - before` to the loaded files (keys the screen doesn't show stay). Writes nothing.
[[nodiscard]] std::expected<Edited, std::vector<ValidationError>> apply_settings(OmpConfig& config, ModelsYml& models,
                                                                                const ModelSettings& before, const ModelSettings& after);

// ---- workflows: a `modelRoles` entry plus its RULES.md section ----

struct RoutingNote {
    std::string agent, note;
    friend bool operator==(const RoutingNote&, const RoutingNote&) = default;
};
struct RuleBlock {
    std::string heading, text;
    friend bool operator==(const RuleBlock&, const RuleBlock&) = default;
};
// A RULES.md section: rendered from fields between app markers (`Managed`), a marked body
// kept verbatim (`External`), a hand-written `## <Name> Mode` section, or none.
struct Rules {
    enum class Kind : std::uint8_t { Managed, External, HandWritten, None } kind = Kind::None;
    std::string name; // Managed: display name
    std::vector<std::string> allowed, disallowed;
    std::string notes;
    std::string description;
    std::vector<RoutingNote> routing;
    std::vector<std::string> steps;
    std::vector<RuleBlock> blocks;
    std::string text; // External, HandWritten
    friend bool operator==(const Rules&, const Rules&) = default;
};
struct Workflow {
    std::string role;
    std::vector<Selector> models;
    Rules rules;
    friend bool operator==(const Workflow&, const Workflow&) = default;
};
// Both files as loaded; edits refuse when either changed since.
struct WorkflowSnapshot {
    std::optional<std::string> config, rules;
};
// `Deep Research` -> `DEEP_RESEARCH`.
[[nodiscard]] Result<std::string> role_for(std::string_view name);
[[nodiscard]] Result<std::pair<std::vector<Workflow>, WorkflowSnapshot>> load_workflows(const OmpFiles& files);
// Creates (`previous_role` none), updates or renames a workflow. Hand-written sections stay hand-written.
[[nodiscard]] Result<> save_workflow(const OmpFiles& files, const Workflow& workflow, std::optional<std::string_view> previous_role,
                                     const WorkflowSnapshot& snapshot, const Validator& validator);
[[nodiscard]] Result<> remove_workflow(const OmpFiles& files, std::string_view role, const WorkflowSnapshot& snapshot, const Validator& validator);

} // namespace loa::settings::omp
