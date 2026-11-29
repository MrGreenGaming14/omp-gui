#pragma once

// The updater: watches products' release feeds (GitHub, npm), stages offers side by side
// under `<root>/versions/<product>/<version>/` (download, sha256/sha512, Ed25519 signature,
// safe unpack), gates them through one table of checks and swaps between turns with
// rollback. Calls block. JSON state goes through the settings field tables.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "loa/runtime/error.hpp"
#include "loa/settings/settings.hpp"

namespace loa::updater {

using settings::Required;
using settings::OmitDefault;
using Version = runtime::semver::Version;
using Path = std::filesystem::path;
namespace json = runtime::json;

// ---- releases ----

// What a product is to the app: decides gate checks and signature rules.
struct ProductKind {
    enum class Kind : std::uint8_t { App, Omp, Harness } kind = Kind::App;
    std::string harness;
    friend bool operator==(const ProductKind&, const ProductKind&) = default;
};
constexpr std::array<std::string_view, 3> names(ProductKind::Kind) { return {"app", "omp", "harness"}; }
LOA_FIELDS(ProductKind) {
    f("type", s.kind);
    f("harness", s.harness, OmitDefault);
}

struct Checksum {
    enum class Algorithm : std::uint8_t { Sha256, Sha512 } algorithm = Algorithm::Sha256;
    std::string hex;
    friend bool operator==(const Checksum&, const Checksum&) = default;
};
constexpr std::array<std::string_view, 2> names(Checksum::Algorithm) { return {"sha256", "sha512"}; }
LOA_FIELDS(Checksum) {
    f("algorithm", s.algorithm);
    f("hex", s.hex);
}

// How an artifact is unpacked; `NpmTarball` is a `.tgz` rooted at `package/`.
enum class ArchiveFormat : std::uint8_t { TarGz, Zip, NpmTarball, Raw };
constexpr std::array<std::string_view, 4> names(ArchiveFormat) { return {"tar_gz", "zip", "npm_tarball", "raw"}; }

struct Artifact {
    std::string name, url;
    std::optional<std::uint64_t> size;
    std::optional<Checksum> checksum;
    ArchiveFormat format = ArchiveFormat::Raw;
    std::optional<std::string> signature_url;
    friend bool operator==(const Artifact&, const Artifact&) = default;
};
LOA_FIELDS(Artifact) {
    f("name", s.name);
    f("url", s.url);
    f("size", s.size);
    f("checksum", s.checksum);
    f("format", s.format);
    f("signature_url", s.signature_url);
}

struct Release {
    std::string product;
    Version version;
    std::string notes;
    std::optional<std::string> published_at;
    std::optional<Artifact> artifact;
    friend bool operator==(const Release&, const Release&) = default;
};
LOA_FIELDS(Release) {
    f("product", s.product);
    f("version", s.version, Required);
    f("notes", s.notes);
    f("published_at", s.published_at);
    f("artifact", s.artifact);
}

struct RateLimit {
    std::uint64_t remaining = 0, reset_unix = 0;
    friend bool operator==(const RateLimit&, const RateLimit&) = default;
};

// ---- gates ----

enum class GateCheck : std::uint8_t { ToolSchemas, SessionFormat, ConfigSchema, RpcProtocol, ContractTests, Changelog };
constexpr std::array<std::string_view, 6> names(GateCheck) {
    return {"tool_schemas", "session_format", "config_schema", "rpc_protocol", "contract_tests", "changelog"};
}
[[nodiscard]] std::string_view label(GateCheck check) noexcept;
enum class Verdict : std::uint8_t { Pass, Harmful };
constexpr std::array<std::string_view, 2> names(Verdict) { return {"pass", "harmful"}; }

struct CheckResult {
    GateCheck check = GateCheck::ToolSchemas;
    Verdict verdict = Verdict::Pass;
    std::vector<std::string> details;
    // Harmful when `details` is not empty.
    [[nodiscard]] static CheckResult flag(GateCheck check, std::vector<std::string> details);
    // The check's probe failed; counts as harmful.
    [[nodiscard]] static CheckResult failed_to_run(GateCheck check, std::string_view error);
    friend bool operator==(const CheckResult&, const CheckResult&) = default;
};
LOA_FIELDS(CheckResult) {
    f("check", s.check);
    f("verdict", s.verdict);
    f("details", s.details);
}

struct GateReport {
    std::string product;
    Version from, to;
    std::vector<CheckResult> checks;
    [[nodiscard]] bool is_clean() const noexcept;
    // A header line, then one line per check and its details.
    [[nodiscard]] std::string to_string() const;
    friend bool operator==(const GateReport&, const GateReport&) = default;
};
LOA_FIELDS(GateReport) {
    f("product", s.product);
    f("from", s.from);
    f("to", s.to);
    f("checks", s.checks);
}

struct ToolSchema {
    std::string name;
    json::Value input_schema;
};
// Tools the app calls, each with the dotted argument fields it fills in.
using UsedTools = std::map<std::string, std::set<std::string>>;
// Config keys a version accepts; keys below an `open` record are accepted too.
struct ConfigSchema {
    std::set<std::string> keys, open;
    std::map<std::string, std::string> renamed; // old key -> new key
    [[nodiscard]] bool accepts(std::string_view key) const;
    friend bool operator==(const ConfigSchema&, const ConfigSchema&) = default;
};
struct ContractFailure {
    std::string test, diff;
    friend bool operator==(const ContractFailure&, const ContractFailure&) = default;
};
struct ChangelogReview {
    std::vector<std::string> breaking, removed;
    friend bool operator==(const ChangelogReview&, const ChangelogReview&) = default;
};
LOA_FIELDS(ChangelogReview) {
    f("breaking", s.breaking, Required);
    f("removed", s.removed, Required);
}
struct Migration {
    std::uint32_t from = 0, to = 0;
    friend auto operator<=>(const Migration&, const Migration&) = default;
};
LOA_FIELDS(Migration) {
    f("from", s.from);
    f("to", s.to);
}
// What the app depends on in omp.
struct OmpGates {
    UsedTools used_tools;
    std::set<std::string> written_keys;
    std::vector<Migration> migrations; // session format steps
    std::uint32_t rpc_min = 1, rpc_max = 2;
    [[nodiscard]] static OmpGates defaults();
    friend bool operator==(const OmpGates&, const OmpGates&) = default;
};
LOA_FIELDS(OmpGates) {
    f("used_tools", s.used_tools);
    f("written_keys", s.written_keys);
    f("migrations", s.migrations);
    f("rpc_min", s.rpc_min);
    f("rpc_max", s.rpc_max);
}

// How the app probes an executable for the gates (the harness provides them). Each may be
// called from several threads at once.
struct GateProbes {
    std::function<Result<std::vector<ToolSchema>>(const Path&)> tools;
    std::function<Result<std::uint32_t>(const Path&)> session_version;
    std::function<Result<ConfigSchema>(const Path&)> config_keys;
    std::function<Result<std::vector<std::uint32_t>>(const Path&)> protocol_versions;
    std::function<Result<std::vector<ContractFailure>>(const Path&)> contract;
    // `reviewer` executable reviews `changelog` with `REVIEW_PROMPT`.
    std::function<Result<ChangelogReview>(const Path& reviewer, const std::string& changelog)> review;
};

// One gate run; `probes`/`omp` null skip the omp checks, an empty `reviewer` the changelog.
struct GateInputs {
    Path old_executable, new_executable;
    const GateProbes* probes = nullptr;
    const OmpGates* omp = nullptr;
    std::optional<Path> reviewer;
    std::string changelog;
};
// Runs the rows of the gate table concurrently; a probe error fails only its check.
[[nodiscard]] GateReport run_gates(std::string_view product, const Version& from, const Version& to, const GateInputs& inputs);
[[nodiscard]] CheckResult check_tool_schemas(const std::vector<ToolSchema>& old_tools, const std::vector<ToolSchema>& new_tools, const UsedTools& used);
[[nodiscard]] CheckResult check_session_format(std::uint32_t old_version, std::uint32_t new_version, const std::vector<Migration>& migrations);
[[nodiscard]] CheckResult check_config_schema(const std::set<std::string>& written_keys, const ConfigSchema& schema);
[[nodiscard]] CheckResult check_rpc_protocol(const std::vector<std::uint32_t>& offered, std::uint32_t min, std::uint32_t max);
extern const std::string_view REVIEW_PROMPT;
// Exactly one JSON object, optionally in a single ```json block.
[[nodiscard]] Result<ChangelogReview> parse_review(std::string_view text);
// serde-style JSON equality: objects compare as maps.
[[nodiscard]] bool json_equal(const json::Value& a, const json::Value& b);

// ---- products and persisted state ----

struct Feed {
    enum class Type : std::uint8_t { GitHub, Npm } type = Type::GitHub;
    std::string owner, repo; // GitHub
    std::string package;     // Npm
    friend bool operator==(const Feed&, const Feed&) = default;
};
constexpr std::array<std::string_view, 2> names(Feed::Type) { return {"github", "npm"}; }
enum class Prereleases : std::uint8_t { Stable, Include };

struct Product {
    std::string id;
    ProductKind kind;
    Feed feed;
    Prereleases prereleases = Prereleases::Stable;
    // GitHub asset name with `{version}` placeholders; npm always installs the tarball.
    std::optional<std::string> asset;
    friend bool operator==(const Product&, const Product&) = default;
};
struct CachedFeed {
    std::optional<std::string> etag;
    std::vector<Release> releases;
    friend bool operator==(const CachedFeed&, const CachedFeed&) = default;
};
LOA_FIELDS(CachedFeed) {
    f("etag", s.etag);
    f("releases", s.releases);
}
// The version the app runs (`running`), or an executable found on `PATH` or by path.
struct Installed {
    std::optional<Version> running;
    Path executable;
    friend bool operator==(const Installed&, const Installed&) = default;
};
struct Gates {
    enum class Type : std::uint8_t { None, Changelog, Omp } type = Type::None;
    OmpGates omp;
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
LOA_FIELDS(StagedManifest) {
    f("product", s.product, Required);
    f("version", s.version, Required);
    f("artifact_name", s.artifact_name, Required);
    f("sha256", s.sha256, Required);
    f("size", s.size);
    f("signature_name", s.signature_name);
}
struct Staged {
    Path dir;
    StagedManifest manifest;
    [[nodiscard]] Path payload() const { return dir / "payload"; }
    [[nodiscard]] Path artifact() const { return dir / "artifact" / manifest.artifact_name; }
    [[nodiscard]] std::optional<Path> signature() const {
        return manifest.signature_name ? std::optional(dir / "artifact" / *manifest.signature_name) : std::nullopt;
    }
};
// `active.json` of a product.
struct Active {
    Version current;
    std::optional<Version> previous;
    friend bool operator==(const Active&, const Active&) = default;
};
LOA_FIELDS(Active) {
    f("current", s.current, Required);
    f("previous", s.previous);
}
struct HeldUpdate {
    Version version;
    GateReport report;
    std::uint64_t held_at_unix = 0;
    friend bool operator==(const HeldUpdate&, const HeldUpdate&) = default;
};
LOA_FIELDS(HeldUpdate) {
    f("version", s.version);
    f("report", s.report);
    f("held_at_unix", s.held_at_unix);
}
// `<root>/state.json`, keyed by product id.
struct UpdaterState {
    std::map<std::string, Version> pins;
    std::map<std::string, HeldUpdate> held;
    std::map<std::string, Version> waits; // neither these nor anything older is offered again
    std::map<std::string, std::uint64_t> last_check_unix;
    std::map<std::string, Version> pending_swap;
    std::map<std::string, GateReport> reports;
    friend bool operator==(const UpdaterState&, const UpdaterState&) = default;
};
LOA_FIELDS(UpdaterState) {
    f("pins", s.pins);
    f("held", s.held);
    f("waits", s.waits);
    f("last_check_unix", s.last_check_unix);
    f("pending_swap", s.pending_swap);
    f("reports", s.reports);
}

// The user's answer to a held update.
enum class HoldChoice : std::uint8_t { UpdateAnyway, PinCurrent, Wait };
// A clean report becomes a pending swap, a harmful one a hold. Returns whether it was clean.
bool record(UpdaterState& state, const GateReport& report, std::uint64_t now_unix);
// Returns the version to swap to now.
std::optional<Version> apply_choice(UpdaterState& state, std::string_view product, const Version& current, HoldChoice choice);
// Not against another pinned version, nor at or below a wait.
[[nodiscard]] bool offer_allowed(const UpdaterState& state, std::string_view product, const Version& version);

// ---- feeds ----

// The highest allowed version above `current`, or only the pin when one is set.
[[nodiscard]] const Release* newest(const std::vector<Release>& releases, const Version& current, Prereleases policy, const Version* pin);
// Oldest first, each under `## <version>`, for releases in `(from, to]` with notes.
[[nodiscard]] std::string changelog_text(const std::vector<Release>& releases, const Version& from, const Version& to);
struct FeedResponse {
    bool not_modified = false;
    CachedFeed feed;
    std::optional<RateLimit> rate_limit;
};
// GitHub releases (drafts, non-semver tags and, when stable, prereleases left out) or npm
// versions (deprecated ones and, when stable, everything above `latest` left out).
[[nodiscard]] Result<FeedResponse> fetch(const Product& product, const CachedFeed* cached, const std::string& base_url,
                                         const std::optional<std::string>& token);

// ---- staging, signatures, swapping ----

struct VerifyingKey {
    std::array<std::uint8_t, 32> bytes{};
    friend bool operator==(const VerifyingKey&, const VerifyingKey&) = default;
};
[[nodiscard]] Result<VerifyingKey> parse_public_key(std::string_view key_hex);
// `verify_strict` Ed25519: canonical scalar, no small-order key or R.
[[nodiscard]] bool verify_strict(const VerifyingKey& key, std::span<const std::uint8_t> message, std::span<const std::uint8_t, 64> signature);
// The artifact's sha256 matches the manifest and `<artifact>.sig` (hex) signs it with a trusted key
// (`Errc::auth` when unsigned).
[[nodiscard]] Result<> verify_staged(const Staged& staged, std::span<const VerifyingKey> trusted);
// `format`'s safe unpack into a new `payload` dir: no `..`, absolute paths, escaping links.
[[nodiscard]] Result<> unpack(ArchiveFormat format, const Path& artifact, const Path& payload);
// Downloads, verifies and unpacks a release in a temp dir renamed into place, `staged.json` last.
[[nodiscard]] Result<Staged> stage(const Path& root, const Release& release);
[[nodiscard]] Result<std::optional<Staged>> staged(const Path& root, std::string_view product, const Version& version);

// Counts running turns; swaps only happen when none does.
class TurnGate {
  public:
    void begin() noexcept { ++running_; }
    void end() noexcept {
        auto n = running_.load();
        while (n > 0 && !running_.compare_exchange_weak(n, n - 1)) {}
    }
    [[nodiscard]] bool running() const noexcept { return running_.load() > 0; }

  private:
    std::atomic<std::size_t> running_{0};
};

struct SwapOutcome {
    enum class Type : std::uint8_t { Deferred, AlreadyActive, Swapped } type = Type::Deferred;
    std::optional<Version> from;
    Version to;
    friend bool operator==(const SwapOutcome&, const SwapOutcome&) = default;
};
// `<root>/versions/<product>/active.json`, swapped atomically keeping the previous version;
// `trusted` keys are required for the app product and, when given, for every product.
[[nodiscard]] Result<std::optional<Active>> active(const Path& root, std::string_view product);
[[nodiscard]] Result<SwapOutcome> swap(const Path& root, std::string_view product, const Version& to, std::span<const VerifyingKey> trusted,
                                       bool require_signature, const TurnGate& turns);
[[nodiscard]] Result<SwapOutcome> rollback(const Path& root, std::string_view product, std::span<const VerifyingKey> trusted,
                                           bool require_signature, const TurnGate& turns);

// ---- peers ----

struct PeerInfo {
    std::string node;
    std::optional<std::string> name;
    std::optional<Version> app_version;
    std::vector<std::string> alpns;
    friend bool operator==(const PeerInfo&, const PeerInfo&) = default;
};
// A peer's app version relative to ours; `Behind` counts only the most significant differing part.
struct Standing {
    enum class Kind : std::uint8_t { Current, Behind, Ahead, Unknown } kind = Kind::Unknown;
    std::uint64_t majors = 0, minors = 0, patches = 0;
    friend bool operator==(const Standing&, const Standing&) = default;
};
struct ProtocolStatus {
    std::string family;
    std::optional<std::uint32_t> shared, local, peer; // highest exact shared / ours / theirs
    friend bool operator==(const ProtocolStatus&, const ProtocolStatus&) = default;
};
struct PeerStanding {
    std::string node;
    std::optional<std::string> name;
    std::optional<Version> app_version;
    Standing standing;
    std::vector<ProtocolStatus> protocols;
    // Every family we speak, and at least control and session, shared with the same label.
    bool can_talk = false;
    friend bool operator==(const PeerStanding&, const PeerStanding&) = default;
};
// Splits an `omp/<family>/<n>` label.
[[nodiscard]] std::optional<std::pair<std::string_view, std::uint32_t>> parse_alpn(std::string_view label);
// Peers that can't talk first, then the most behind, then by node.
[[nodiscard]] std::vector<PeerStanding> classify(const Version& local_version, const std::vector<std::string>& local_alpns,
                                                 const std::vector<PeerInfo>& peers);

// ---- the service ----

struct InstalledStatus {
    enum class Kind : std::uint8_t { Unknown, Running, Managed, System, Missing } kind = Kind::Unknown;
    Path path;          // Managed, System
    std::string reason; // Missing
    friend bool operator==(const InstalledStatus&, const InstalledStatus&) = default;
};
struct SignatureStatus {
    enum class Kind : std::uint8_t { Verified, Unsigned, NoTrustedKeys, Rejected } kind = Kind::Unsigned;
    std::string reason; // Rejected
    friend bool operator==(const SignatureStatus&, const SignatureStatus&) = default;
};
// One product on the Updates screen.
struct ProductStatus {
    std::string id, label;
    ProductKind kind;
    std::string source; // `GitHub can1357/oh-my-pi`
    std::optional<Version> current;
    InstalledStatus installed;
    std::optional<Release> offer;
    std::optional<Version> newest;
    std::string changelog; // between `current` and the offer
    std::optional<std::uint64_t> last_check_unix;
    std::vector<Version> staged;
    std::optional<Active> active;
    std::optional<GateReport> report;
    std::optional<HeldUpdate> held;
    std::optional<Version> pending_swap, pin, waiting_past;
    std::optional<SignatureStatus> signature;
    bool restart_required = false;
    std::optional<std::string> error;
    friend bool operator==(const ProductStatus&, const ProductStatus&) = default;
};
struct Overview {
    std::vector<ProductStatus> products;
    std::optional<RateLimit> github_rate_limit;
    friend bool operator==(const Overview&, const Overview&) = default;
};

struct UpdaterConfig {
    Path root; // versions, state and feed cache
    std::vector<ProductSpec> products;
    std::string github_api = "https://api.github.com";
    std::string npm_registry = "https://registry.npmjs.org";
    std::optional<std::string> github_token;
    std::vector<VerifyingKey> trusted_keys; // app updates must be signed with one
    GateProbes probes;
    std::string reviewer = "omp"; // product whose executable reviews changelogs
    std::chrono::milliseconds probe_timeout = std::chrono::seconds(60);
};

// `linux-x64`, `darwin-arm64`, `windows-x64`, ...
[[nodiscard]] std::string platform();
// The app itself, omp and the harnesses its adapters drive.
[[nodiscard]] std::vector<ProductSpec> default_products(const Version& app_version);
// Runs `<executable> --version` and reads the first semantic version it prints.
[[nodiscard]] Result<Version> executable_version(const Path& executable, std::chrono::milliseconds timeout);

// Copies share state.
class Updater {
  public:
    // Loads state and feed cache; nothing is fetched.
    [[nodiscard]] static Result<Updater> open(UpdaterConfig config);
    [[nodiscard]] const UpdaterConfig& config() const;
    // Finds the system executables and their versions.
    void detect() const;
    // The active staged version's executable, else the system one.
    [[nodiscard]] std::optional<Path> executable(std::string_view id) const;
    [[nodiscard]] Result<std::optional<Release>> check(std::string_view id) const;
    [[nodiscard]] std::vector<std::pair<std::string, Result<std::optional<Release>>>> check_all() const;
    // App releases have their signature checked now.
    [[nodiscard]] Result<Version> stage(std::string_view id) const;
    [[nodiscard]] Result<SignatureStatus> verify(std::string_view id) const;
    [[nodiscard]] Result<GateReport> gate(std::string_view id) const;
    // Returns the version now pending swap.
    [[nodiscard]] Result<std::optional<Version>> choose(std::string_view id, HoldChoice choice) const;
    [[nodiscard]] Result<> unpin(std::string_view id) const;
    [[nodiscard]] Result<> set_pins(std::map<std::string, Version> pins) const;
    [[nodiscard]] std::vector<std::pair<std::string, Result<SwapOutcome>>> apply_pending(const TurnGate& turns) const;
    // A failed swap is dropped from pending.
    [[nodiscard]] Result<SwapOutcome> swap(std::string_view id, const TurnGate& turns) const;
    [[nodiscard]] Result<SwapOutcome> rollback(std::string_view id, const TurnGate& turns) const;
    [[nodiscard]] Overview overview() const;

    struct Inner;

  private:
    explicit Updater(std::shared_ptr<Inner> inner) : inner_(std::move(inner)) {}
    std::shared_ptr<Inner> inner_;
};

} // namespace loa::updater
