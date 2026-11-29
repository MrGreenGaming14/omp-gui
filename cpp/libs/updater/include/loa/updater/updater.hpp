#pragma once

// The updater: watches products' release feeds, stages offers side by side under
// `<root>/versions/<product>/<version>/`, gates them and swaps between turns. Calls block.

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/semver.hpp"
#include "loa/settings/updates.hpp"

namespace loa::updater {

using Version = loa::runtime::semver::Version;
using Path = std::filesystem::path;
using Json = loa::runtime::json::Value;
using loa::settings::CheckResult;
using loa::settings::GateCheck;
using loa::settings::GateReport;
using loa::settings::ProductKind;
using loa::settings::RateLimit;
using loa::settings::Release;

// Rust `{:?}` of a string: quoted, with `"`, `\` and control characters escaped.
[[nodiscard]] std::string debug_str(std::string_view s);

// An updater error: a kind to match on and the Rust `Display` text.
struct Error {
    enum class Kind : std::uint8_t {
        Io, Json, UnknownProduct, NotInstalled, NothingOffered, NotStaged, NoExecutable, Http, Status, RateLimited,
        Feed, Unverifiable, BadName, TooLarge, Mismatch, UnsafeEntry, Archive, NoPrevious, Unsigned, Signature,
    };
    Kind kind_;
    std::string message_;
    // For `RateLimited`: the unix time the limit resets.
    std::uint64_t retry_at_ = 0;

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    [[nodiscard]] std::string to_string() const { return message_; }
    [[nodiscard]] std::uint64_t retry_at() const noexcept { return retry_at_; }

    using S = std::string_view;
    static Error io(const Path& path, S source) { return {Kind::Io, path.string() + ": " + std::string(source)}; }
    static Error io(const Path& path, std::error_code ec) { return io(path, ec.message() + " (os error " + std::to_string(ec.value()) + ")"); }
    static Error io(const Path& path, const loa::Error& source) { return io(path, source.to_string()); }
    static Error json(const Path& path, S source) { return {Kind::Json, path.string() + " is not valid: " + std::string(source)}; }
    static Error unknown_product(S id) { return {Kind::UnknownProduct, "unknown product " + std::string(id)}; }
    static Error not_installed(S product, S reason) { return {Kind::NotInstalled, std::string(product) + " is not installed: " + std::string(reason)}; }
    static Error nothing_offered(S product) { return {Kind::NothingOffered, "no update is offered for " + std::string(product) + "; check its feed first"}; }
    static Error not_staged(S product, const Version& v) { return {Kind::NotStaged, std::string(product) + " " + v.to_string() + " is not staged yet"}; }
    static Error no_executable(S product, const Version& v, S reason) {
        return {Kind::NoExecutable, "cannot find the executable of " + std::string(product) + " " + v.to_string() + ": " + std::string(reason)};
    }
    static Error http(S url, S reason) { return {Kind::Http, "request to " + std::string(url) + " failed: " + std::string(reason)}; }
    static Error status(S url, long status) { return {Kind::Status, std::string(url) + " answered HTTP " + std::to_string(status)}; }
    static Error rate_limited(std::uint64_t until) { return {Kind::RateLimited, "rate limited until unix time " + std::to_string(until), until}; }
    static Error feed(S message) { return {Kind::Feed, "feed: " + std::string(message)}; }
    static Error unverifiable(S product, const Version& v, S what) {
        return {Kind::Unverifiable, std::string(product) + " " + v.to_string() + " has no " + std::string(what) + "; refusing to install it"};
    }
    static Error bad_name(S name) { return {Kind::BadName, debug_str(name) + " is not a single file name"}; }
    static Error too_large(S url, std::uint64_t limit) { return {Kind::TooLarge, std::string(url) + " sent more than " + std::to_string(limit) + " bytes"}; }
    static Error mismatch(S what, S expected, S actual) {
        return {Kind::Mismatch, "artifact " + std::string(what) + " mismatch: expected " + std::string(expected) + ", got " + std::string(actual)};
    }
    static Error unsafe_entry(S entry, S reason) { return {Kind::UnsafeEntry, "archive entry " + debug_str(entry) + " rejected: " + std::string(reason)}; }
    static Error archive(S message) { return {Kind::Archive, "archive: " + std::string(message)}; }
    static Error no_previous(S product) { return {Kind::NoPrevious, std::string(product) + " has no previous version to roll back to"}; }
    static Error unsigned_artifact(const Path& artifact) { return {Kind::Unsigned, "signature check failed: " + artifact.string() + " has no signature"}; }
    static Error signature(S message) { return {Kind::Signature, "signature check failed: " + std::string(message)}; }
};

template <typename T = void>
using Result = std::expected<T, Error>;
template <typename T>
using Decoded = std::expected<T, std::string>;

// ---- Gates: ports the app implements and the pure checks over their answers ----

struct ToolSchema {
    std::string name;
    Json input_schema;
};

// Tools the app calls, each with the dotted argument fields it fills in.
using UsedTools = std::map<std::string, std::set<std::string>>;

// Config keys a version accepts; keys below an `open` record are accepted too.
struct ConfigSchema {
    std::set<std::string> keys;
    std::set<std::string> open;
    std::map<std::string, std::string> renamed; // old key -> new key
    [[nodiscard]] bool accepts(std::string_view key) const;
    friend bool operator==(const ConfigSchema&, const ConfigSchema&) = default;
};

struct ContractFailure {
    std::string test;
    std::string diff;
    friend bool operator==(const ContractFailure&, const ContractFailure&) = default;
};

struct ChangelogReview {
    std::vector<std::string> breaking;
    std::vector<std::string> removed;
    friend bool operator==(const ChangelogReview&, const ChangelogReview&) = default;
};

// What the app depends on in omp.
struct OmpGates {
    UsedTools used_tools;
    std::set<std::string> written_keys;
    std::set<std::pair<std::uint32_t, std::uint32_t>> migrations; // `(from, to)` session format steps
    std::pair<std::uint32_t, std::uint32_t> rpc_supported{1, 2};   // inclusive
    [[nodiscard]] static OmpGates defaults();
    friend bool operator==(const OmpGates&, const OmpGates&) = default;
};

template <typename T>
using PortResult = std::expected<T, std::string>;

// Every probe of a fully gated product. Calls may come from several threads at once.
class Probe {
  public:
    virtual ~Probe() = default;
    virtual PortResult<std::vector<ToolSchema>> tools(const Path& executable) = 0;
    virtual PortResult<std::uint32_t> session_version(const Path& executable) = 0;
    virtual PortResult<ConfigSchema> config_keys(const Path& executable) = 0;
    virtual PortResult<std::vector<std::uint32_t>> protocol_versions(const Path& executable) = 0;
    virtual PortResult<std::vector<ContractFailure>> run(const Path& executable) = 0;
};

class ChangelogSummarizer {
  public:
    virtual ~ChangelogSummarizer() = default;
    virtual PortResult<ChangelogReview> review(const std::string& changelog) = 0;
};

// Builds the gate adapters of one gate run.
class GatePorts {
  public:
    virtual ~GatePorts() = default;
    virtual std::unique_ptr<Probe> probe(const OmpGates& gates, std::chrono::milliseconds timeout) = 0;
    virtual std::unique_ptr<ChangelogSummarizer> reviewer(const Path& reviewer, const std::string& model, std::chrono::milliseconds timeout) = 0;
};

// Null skips the checks that don't apply.
struct GateInputs {
    Path old_executable;
    Path new_executable;
    Probe* probe = nullptr;
    const OmpGates* omp = nullptr;
    ChangelogSummarizer* reviewer = nullptr;
    std::string changelog;
};

// Runs the applicable checks with their ports queried concurrently; a port error fails only its check.
[[nodiscard]] GateReport run_gates(std::string_view product, const Version& from, const Version& to, const GateInputs& inputs);
[[nodiscard]] CheckResult check_tool_schemas(const std::vector<ToolSchema>& old_tools, const std::vector<ToolSchema>& new_tools, const UsedTools& used);
[[nodiscard]] CheckResult check_session_format(std::uint32_t old_version, std::uint32_t new_version,
                                               const std::set<std::pair<std::uint32_t, std::uint32_t>>& migrations);
[[nodiscard]] CheckResult check_config_schema(const std::set<std::string>& written_keys, const ConfigSchema& schema);
[[nodiscard]] CheckResult check_rpc_protocol(const std::vector<std::uint32_t>& offered, std::pair<std::uint32_t, std::uint32_t> supported);
[[nodiscard]] CheckResult check_contract(const std::vector<ContractFailure>& failures);
[[nodiscard]] CheckResult check_changelog(const ChangelogReview& review);

extern const std::string_view REVIEW_PROMPT;
// Exactly one JSON object, optionally in a single ```json block.
[[nodiscard]] Decoded<ChangelogReview> parse_review(std::string_view text);
// Oldest first, each under `## <version>`.
[[nodiscard]] std::string changelog_text(const std::vector<std::pair<Version, std::string>>& notes);
// serde_json `Value` equality: objects compare as maps.
[[nodiscard]] bool json_equal(const Json& a, const Json& b);

// ---- Products ----

// JSON: `{"type":"github","owner","repo"}` or `{"type":"npm","package"}`.
struct Feed {
    enum class Type : std::uint8_t { GitHub, Npm } type = Type::GitHub;
    std::string owner, repo; // GitHub
    std::string package;     // Npm
    static Feed github(std::string owner, std::string repo) { return {Type::GitHub, std::move(owner), std::move(repo), {}}; }
    static Feed npm(std::string package) { return {Type::Npm, {}, {}, std::move(package)}; }
    friend bool operator==(const Feed&, const Feed&) = default;
};

enum class PrereleasePolicy : std::uint8_t { Stable, Include };

struct Product {
    std::string id;
    ProductKind kind;
    Feed feed;
    PrereleasePolicy prereleases = PrereleasePolicy::Stable;
    // GitHub asset name with `{version}` placeholders; npm always installs the tarball.
    std::optional<std::string> asset;
    friend bool operator==(const Product&, const Product&) = default;
};

// A feed's last response, kept for conditional requests.
struct CachedFeed {
    std::optional<std::string> etag;
    std::vector<Release> releases;
    friend bool operator==(const CachedFeed&, const CachedFeed&) = default;
};

// JSON: `{"running":"1.0.0"}` or `{"executable":"omp"}`.
struct Installed {
    enum class Type : std::uint8_t { Running, Executable } type = Type::Running;
    Version version; // Running
    Path path;       // Executable: a bare name looked up on `PATH`, or a path.
    static Installed running(Version v) { return {Type::Running, std::move(v), {}}; }
    static Installed executable(Path p) { return {Type::Executable, {}, std::move(p)}; }
    friend bool operator==(const Installed&, const Installed&) = default;
};

// JSON: `{"type":"none"}`, `{"type":"changelog"}`, `{"type":"omp", <OmpGates fields>}`.
struct Gates {
    enum class Type : std::uint8_t { None, Changelog, Omp } type = Type::None;
    OmpGates omp;
    static Gates none() { return {}; }
    static Gates changelog() { return {Type::Changelog, {}}; }
    static Gates omp_gates(OmpGates g) { return {Type::Omp, std::move(g)}; }
    friend bool operator==(const Gates&, const Gates&) = default;
};

struct ProductSpec {
    Product product;
    std::string label;
    Installed installed;
    // Executable inside a staged payload (`{version}` replaced); none derives it.
    std::optional<std::string> executable;
    Gates gates;
    friend bool operator==(const ProductSpec&, const ProductSpec&) = default;
};

struct SwapOutcome {
    enum class Type : std::uint8_t { Deferred, AlreadyActive, Swapped } type = Type::Deferred;
    std::optional<Version> from; // Swapped
    Version to;                  // Swapped
    static SwapOutcome deferred() { return {}; }
    static SwapOutcome already_active() { return {Type::AlreadyActive, {}, {}}; }
    static SwapOutcome swapped(std::optional<Version> from, Version to) { return {Type::Swapped, std::move(from), std::move(to)}; }
    friend bool operator==(const SwapOutcome&, const SwapOutcome&) = default;
};

// ---- Persisted state ----

inline constexpr std::string_view MANIFEST_FILE = "staged.json";

struct StagedManifest {
    std::string product;
    Version version;
    std::string artifact_name; // inside `artifact/`
    std::string sha256;
    std::uint64_t size = 0;
    std::optional<std::string> signature_name;
    friend bool operator==(const StagedManifest&, const StagedManifest&) = default;
};

struct Staged {
    Path dir;
    StagedManifest manifest;
    [[nodiscard]] Path payload() const { return dir / "payload"; }
    [[nodiscard]] Path artifact() const { return dir / "artifact" / manifest.artifact_name; }
    [[nodiscard]] std::optional<Path> signature() const {
        return manifest.signature_name ? std::optional(dir / "artifact" / *manifest.signature_name) : std::nullopt;
    }
    friend bool operator==(const Staged&, const Staged&) = default;
};

// `<root>/state.json`, keyed by product id. Missing fields read as empty.
struct UpdaterState {
    std::map<std::string, Version> pins;
    std::map<std::string, loa::settings::HeldUpdate> held;
    // Neither these nor anything older is offered again.
    std::map<std::string, Version> waits;
    std::map<std::string, std::uint64_t> last_check_unix;
    std::map<std::string, Version> pending_swap;
    std::map<std::string, loa::settings::GateReport> reports;
    [[nodiscard]] static Result<UpdaterState> load(const Path& root);
    [[nodiscard]] Result<> save(const Path& root) const;
    friend bool operator==(const UpdaterState&, const UpdaterState&) = default;
};

// serde JSON forms, field order as in Rust.
[[nodiscard]] Json to_json(const ToolSchema& v);
[[nodiscard]] Json to_json(const ConfigSchema& v);
[[nodiscard]] Json to_json(const ContractFailure& v);
[[nodiscard]] Json to_json(const ChangelogReview& v);
[[nodiscard]] Json to_json(const OmpGates& v);
[[nodiscard]] Json to_json(const Feed& v);
[[nodiscard]] Json to_json(const Product& v);
[[nodiscard]] Json to_json(const CachedFeed& v);
[[nodiscard]] Json to_json(const Installed& v);
[[nodiscard]] Json to_json(const Gates& v);
[[nodiscard]] Json to_json(const ProductSpec& v);
[[nodiscard]] Json to_json(const StagedManifest& v);
[[nodiscard]] Json to_json(const UpdaterState& v);
[[nodiscard]] Decoded<OmpGates> omp_gates_from_json(const Json& v);
[[nodiscard]] Decoded<Feed> feed_from_json(const Json& v);
[[nodiscard]] Decoded<Product> product_from_json(const Json& v);
[[nodiscard]] Decoded<CachedFeed> cached_feed_from_json(const Json& v);
[[nodiscard]] Decoded<Installed> installed_from_json(const Json& v);
[[nodiscard]] Decoded<Gates> gates_from_json(const Json& v);
[[nodiscard]] Decoded<ProductSpec> product_spec_from_json(const Json& v);
[[nodiscard]] Decoded<StagedManifest> staged_manifest_from_json(const Json& v);
[[nodiscard]] Decoded<UpdaterState> updater_state_from_json(const Json& v);

namespace decision {
// A clean report becomes a pending swap, a harmful one a hold. Returns whether it was clean.
bool record(UpdaterState& state, const GateReport& report, std::uint64_t now_unix);
// Returns the version to swap to now.
std::optional<Version> apply_choice(UpdaterState& state, std::string_view product, const Version& current, loa::settings::HoldChoice choice);
// Not against another pinned version, nor at or below a wait.
[[nodiscard]] bool offer_allowed(const UpdaterState& state, std::string_view product, const Version& version);
} // namespace decision

namespace peers {
// Splits an `omp/<family>/<n>` label into family and version.
[[nodiscard]] std::optional<std::pair<std::string_view, std::uint32_t>> parse_alpn(std::string_view label);
// Sorted with peers that can't talk first, then the most behind, then by node.
[[nodiscard]] std::vector<loa::settings::PeerStanding> classify(const Version& local_version, const std::vector<std::string>& local_alpns,
                                                                const std::vector<loa::settings::PeerInfo>& peers);
} // namespace peers

// ---- HTTP (libcurl, system CA store, redirects followed) ----

// Response headers with lowercase names.
struct HttpHeaders {
    std::vector<std::pair<std::string, std::string>> entries;
    [[nodiscard]] std::optional<std::string> get(std::string_view name) const;
    [[nodiscard]] std::optional<std::uint64_t> number(std::string_view name) const;
};

struct HttpResponse {
    long status = 0;
    HttpHeaders headers;
    std::string body;
};

class Http {
  public:
    using RequestHeaders = std::vector<std::pair<std::string, std::string>>;
    // Called once the final response's headers arrived; an error aborts the transfer.
    using OnHead = std::function<std::optional<Error>(long status, const HttpHeaders& headers, std::optional<std::uint64_t> content_length)>;
    using OnChunk = std::function<std::optional<Error>(std::span<const char> chunk)>;

    Http();
    [[nodiscard]] Result<HttpResponse> get(const std::string& url, const RequestHeaders& headers = {}) const;
    [[nodiscard]] Result<> stream(const std::string& url, const RequestHeaders& headers, const OnHead& on_head, const OnChunk& on_chunk) const;
};

namespace feeds {

struct FeedResponse {
    bool not_modified = false;
    CachedFeed feed;
    std::optional<RateLimit> rate_limit;
};

// The highest allowed version above `current`, or only the pin when one is set.
[[nodiscard]] const Release* newest(const std::vector<Release>& releases, const Version& current, PrereleasePolicy policy, const Version* pin);
// Releases in `(from, to]`, ascending.
[[nodiscard]] std::vector<const Release*> between(const std::vector<Release>& releases, const Version& from, const Version& to);
[[nodiscard]] std::string cache_key(const Product& product);

// GitHub releases; leaves out drafts, non-semver tags and, for stable products, prereleases.
struct GitHub {
    Http client;
    std::string api;
    std::optional<std::string> token;
    [[nodiscard]] Result<FeedResponse> fetch(const Product& product, const CachedFeed* cached) const;
};

// npm versions; leaves out deprecated ones and, for stable products, everything above `latest`.
struct Npm {
    Http client;
    std::string registry;
    [[nodiscard]] Result<FeedResponse> fetch(const Product& product, const CachedFeed* cached) const;
};

} // namespace feeds

// ---- Staging, signatures, swapping ----

namespace unpack {
// A gzipped tar, dropping the first `strip` components (npm tarballs nest under `package/`).
struct TarGz {
    std::size_t strip = 0;
    [[nodiscard]] Result<> unpack(const Path& artifact, const Path& payload) const;
};
struct Zip {
    [[nodiscard]] Result<> unpack(const Path& artifact, const Path& payload) const;
};
// A single executable kept under its own name.
struct Raw {
    [[nodiscard]] Result<> unpack(const Path& artifact, const Path& payload) const;
};
[[nodiscard]] Result<> unpack(loa::settings::ArchiveFormat format, const Path& artifact, const Path& payload);
} // namespace unpack

namespace stage {
[[nodiscard]] inline Path product_dir(const Path& root, std::string_view product) { return root / "versions" / std::string(product); }
[[nodiscard]] inline Path version_dir(const Path& root, std::string_view product, const Version& version) {
    return product_dir(root, product) / version.to_string();
}
// The staged version, when fully staged.
[[nodiscard]] Result<std::optional<Staged>> staged(const Path& root, std::string_view product, const Version& version);
} // namespace stage

// Downloads, verifies and unpacks releases in a temp dir renamed into place, `staged.json` last.
class Stager {
  public:
    Stager(Http client, Path root) : client_(std::move(client)), root_(std::move(root)) {}
    // Returns the existing staging when that version is already staged.
    [[nodiscard]] Result<Staged> stage(const Release& release) const;

  private:
    Http client_;
    Path root_;
};

// A 32-byte Ed25519 public key.
struct VerifyingKey {
    std::array<std::uint8_t, 32> bytes{};
    friend bool operator==(const VerifyingKey&, const VerifyingKey&) = default;
};

// Ed25519 over the SHA-256 of an artifact; `<artifact>.sig` holds the signature as hex.
namespace signature {
[[nodiscard]] Result<std::array<std::uint8_t, 32>> artifact_digest(const Path& path);
// `verify_strict`: canonical scalar, no small-order key or R.
[[nodiscard]] bool verify_strict(const VerifyingKey& key, std::span<const std::uint8_t> message, std::span<const std::uint8_t, 64> signature);
[[nodiscard]] Result<> verify_staged(const Staged& staged, std::span<const VerifyingKey> trusted);
[[nodiscard]] Result<VerifyingKey> parse_public_key(std::string_view key_hex);
} // namespace signature

[[nodiscard]] std::string to_hex(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::optional<std::vector<std::uint8_t>> from_hex(std::string_view text);

// Whether a turn runs; swaps only happen when none does.
class Activity {
  public:
    virtual ~Activity() = default;
    [[nodiscard]] virtual bool turn_running() const = 0;
};

// Counts running turns.
class TurnGate final : public Activity {
  public:
    void begin() noexcept { ++running_; }
    void end() noexcept {
        auto n = running_.load();
        while (n > 0 && !running_.compare_exchange_weak(n, n - 1)) {}
    }
    void set(std::size_t running) noexcept { running_ = running; }
    [[nodiscard]] bool turn_running() const override { return running_.load() > 0; }

  private:
    std::atomic<std::size_t> running_{0};
};

// Swaps `<root>/versions/<product>/active.json` atomically, keeping the previous version.
class Swapper {
  public:
    explicit Swapper(Path root) : root(std::move(root)) {}
    [[nodiscard]] Result<std::optional<loa::settings::Active>> active(std::string_view product) const;
    // `trusted` keys are required for the app and, when given, for any product.
    [[nodiscard]] Result<SwapOutcome> try_swap(std::string_view product, const Version& to, std::optional<std::span<const VerifyingKey>> trusted,
                                               const Activity& activity) const;
    [[nodiscard]] Result<SwapOutcome> rollback(std::string_view product, std::optional<std::span<const VerifyingKey>> trusted,
                                               const Activity& activity) const;
    Path root;
    // Versions older than the previous one kept after a swap.
    std::size_t keep = 0;
    // The product whose versions must always carry a trusted signature.
    std::string app_product = "app";

  private:
    [[nodiscard]] Result<Staged> verified(std::string_view product, const Version& version, std::optional<std::span<const VerifyingKey>> trusted) const;
    void prune(std::string_view product, const loa::settings::Active& active) const;
};

// ---- Service ----

struct UpdaterConfig {
    Path root; // versions, state and feed cache
    std::vector<ProductSpec> products;
    std::string github_api = "https://api.github.com";
    std::string npm_registry = "https://registry.npmjs.org";
    std::optional<std::string> github_token;
    // Keys app updates must be signed with.
    std::vector<VerifyingKey> trusted_keys;
    std::shared_ptr<GatePorts> ports;
    // Product whose executable reviews changelogs, and its `--model`.
    std::string reviewer = "omp";
    std::string review_model = "@smol";
    std::chrono::milliseconds probe_timeout = std::chrono::seconds(60);
    std::chrono::milliseconds review_timeout = std::chrono::seconds(180);

    UpdaterConfig(Path root, std::vector<ProductSpec> products) : root(std::move(root)), products(std::move(products)) {}
};

// `linux-x64`, `darwin-arm64`, ...
[[nodiscard]] std::string platform();
// The app itself, omp and the harnesses its adapters drive.
[[nodiscard]] std::vector<ProductSpec> default_products(const Version& app_version);
// Runs `<executable> --version` and reads the first semantic version it prints.
[[nodiscard]] Decoded<Version> executable_version(const Path& executable, std::chrono::milliseconds timeout);

// Copies share state.
class Updater {
  public:
    // Loads state and feed cache; nothing is fetched.
    [[nodiscard]] static Result<Updater> open(UpdaterConfig config);
    [[nodiscard]] const UpdaterConfig& config() const;
    void detect() const;
    // The active staged version's executable, else the system one.
    [[nodiscard]] std::optional<Path> executable(std::string_view id) const;
    [[nodiscard]] Result<std::optional<Release>> check(std::string_view id) const;
    [[nodiscard]] std::vector<std::pair<std::string, Result<std::optional<Release>>>> check_all() const;
    // App releases have their signature checked now.
    [[nodiscard]] Result<Version> stage(std::string_view id) const;
    [[nodiscard]] Result<loa::settings::SignatureStatus> verify(std::string_view id) const;
    [[nodiscard]] Result<GateReport> gate(std::string_view id) const;
    // Returns the version now pending swap.
    [[nodiscard]] Result<std::optional<Version>> choose(std::string_view id, loa::settings::HoldChoice choice) const;
    [[nodiscard]] Result<> unpin(std::string_view id) const;
    // Unknown products are refused.
    [[nodiscard]] Result<> set_pins(std::map<std::string, Version> pins) const;
    [[nodiscard]] std::vector<std::pair<std::string, Result<SwapOutcome>>> apply_pending(const Activity& activity) const;
    // A failed swap is dropped from pending.
    [[nodiscard]] Result<SwapOutcome> swap(std::string_view id, const Activity& activity) const;
    [[nodiscard]] Result<SwapOutcome> rollback(std::string_view id, const Activity& activity) const;
    [[nodiscard]] loa::settings::Overview overview() const;

    struct Inner;

  private:
    explicit Updater(std::shared_ptr<Inner> inner) : inner_(std::move(inner)) {}
    std::shared_ptr<Inner> inner_;
};

} // namespace loa::updater
