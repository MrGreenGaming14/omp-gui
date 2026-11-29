// The Updater service: products, detection, check/stage/verify/gate/choose/swap, overview.

#include <algorithm>
#include <future>
#include <mutex>

#include "loa/runtime/exec.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/proc.hpp"
#include "loa/runtime/time.hpp"
#include "net.hpp"

namespace loa::updater {
namespace fs = std::filesystem;

std::string platform() {
#if defined(__APPLE__)
    const std::string os = "darwin";
#elif defined(_WIN32)
    const std::string os = "windows";
#elif defined(__linux__)
    const std::string os = "linux";
#else
    const std::string os = "unknown";
#endif
#if defined(__x86_64__) || defined(_M_X64)
    return os + "-x64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return os + "-arm64";
#else
    return os + "-unknown";
#endif
}

std::vector<ProductSpec> default_products(const Version& app_version) {
    using K = ProductKind::Kind;
    auto harness = [](const char* id, const char* label, const char* package) {
        return ProductSpec{{id, {K::Harness, id}, {Feed::Type::Npm, {}, {}, package}}, label, {std::nullopt, id}, std::nullopt, {Gates::Type::Changelog}};
    };
    return {
        {{"app", {K::App}, {Feed::Type::GitHub, "MrGreenGaming14", "omp-gui"}, Prereleases::Stable, "loa-app-" + platform() + ".tar.gz"},
         "loa", {app_version, {}}, "loa-app", {}},
        {{"omp", {K::Omp}, {Feed::Type::GitHub, "can1357", "oh-my-pi"}, Prereleases::Stable, "omp-" + platform()},
         "omp", {std::nullopt, "omp"}, std::nullopt, {Gates::Type::Omp, OmpGates::defaults()}},
        harness("claude", "Claude Code", "@anthropic-ai/claude-code"),
        harness("codex", "Codex", "@openai/codex"),
        harness("opencode", "OpenCode", "opencode-ai"),
    };
}

Result<Version> executable_version(const Path& executable, std::chrono::milliseconds timeout) {
    auto out = runtime::run({.program = runtime::exec::resolve(executable), .args = {"--version"}}, {}, timeout);
    if (!out) return std::unexpected(out.error());
    const std::string text = out->out.empty() ? out->err : out->out;
    if (auto candidate = runtime::exec::parse_version(text))
        if (auto v = Version::parse(*candidate)) return *v;
    return fail(Errc::parse, "no version in \"" + text.substr(0, 200) + "\"");
}

namespace {
struct Current {
    Version version;
    std::optional<Path> executable;
};

template <class T>
Result<std::optional<T>> read_json(const Path& path) {
    auto bytes = runtime::fs::read_optional(path);
    if (!bytes) return std::unexpected(bytes.error());
    if (!*bytes) return std::optional<T>();
    auto value = json::parse(**bytes);
    auto decoded = value ? settings::from_json<T>(*value) : std::unexpected(value.error());
    if (!decoded) return fail(Errc::corrupt, path.string() + " is not valid: " + decoded.error().msg);
    return std::optional(std::move(*decoded));
}

// The executable inside a staged payload: the spec's pattern, the raw artifact, or package.json `bin`.
Result<Path> staged_executable(const ProductSpec& spec, const Staged& staged) {
    const auto& v = staged.manifest.version;
    const auto payload = staged.payload();
    auto none = [&](const std::string& why) { return fail(Errc::not_found, "cannot find the executable of " + spec.product.id + " " + v.to_string() + ": " + why); };
    Path path;
    if (spec.executable) {
        std::string pattern = *spec.executable;
        for (auto at = pattern.find("{version}"); at != std::string::npos; at = pattern.find("{version}", at)) pattern.replace(at, 9, v.to_string());
        path = payload / pattern;
    } else if (fs::is_regular_file(payload / staged.manifest.artifact_name)) {
        path = payload / staged.manifest.artifact_name;
    } else if (auto package = read_json<json::Value>(payload / "package.json"); package && *package) {
        const auto* bin = (*package)->find("bin");
        std::optional<std::string> name;
        if (bin && bin->as_string()) name = *bin->as_string();
        else if (bin && bin->as_object()) {
            for (const auto& [k, e] : *bin->as_object())
                if ((k == spec.product.id || bin->as_object()->size() == 1) && e.as_string()) name = *e.as_string();
        }
        if (!name) return none("package.json names no executable");
        path = payload / *name;
    } else {
        return none("the payload is neither a single file nor an npm package");
    }
    auto rel = path.lexically_relative(payload);
    auto resolved = rel.empty() ? Result<Path>(fail(Errc::invalid_argument, "")) : runtime::fs::confine(payload, rel);
    if (!resolved || !fs::is_regular_file(*resolved)) return none(path.string() + " is not a file in the payload");
    return path;
}
} // namespace

struct Updater::Inner {
    UpdaterConfig config;
    std::string app; // the product whose versions must be signed
    mutable std::mutex mutex;
    UpdaterState state;
    std::map<std::string, CachedFeed> cache;
    std::map<std::string, Result<std::pair<Version, Path>>> installed;
    std::map<std::pair<std::string, Version>, SignatureStatus> signatures;
    std::map<std::string, std::string> errors;
    std::optional<RateLimit> rate_limit;

    Result<const ProductSpec*> spec(std::string_view id) const {
        for (const auto& s : config.products)
            if (s.product.id == id) return &s;
        return fail(Errc::not_found, "unknown product " + std::string(id));
    }
    Result<> save_state() const { return runtime::fs::write_json_atomic(config.root / "state.json", settings::to_json(state)); }
    std::string cache_key(const Product& p) const {
        const std::string src = p.feed.type == Feed::Type::GitHub ? "github:" + p.feed.owner + "/" + p.feed.repo : "npm:" + p.feed.package;
        return p.id + "|" + src + "|" + (p.prereleases == Prereleases::Stable ? "stable" : "include") + "|" + p.asset.value_or("");
    }
    // Records the last error per product for the overview.
    template <class T>
    Result<T> note(std::string_view id, Result<T> r) {
        std::lock_guard lock(mutex);
        if (r) errors.erase(std::string(id));
        else errors.insert_or_assign(std::string(id), r.error().msg);
        return r;
    }
    Result<std::optional<Current>> current(const ProductSpec& spec) const {
        const auto& id = spec.product.id;
        if (spec.installed.running) return std::optional(Current{*spec.installed.running, std::nullopt});
        auto act = active(config.root, id);
        if (!act) return std::unexpected(act.error());
        if (*act) {
            auto found = staged(config.root, id, (*act)->current);
            if (!found) return std::unexpected(found.error());
            if (!*found) return fail(Errc::not_found, id + " " + (*act)->current.to_string() + " is not staged yet");
            auto exe = staged_executable(spec, **found);
            return std::optional(Current{(*act)->current, exe ? std::optional(*exe) : std::nullopt});
        }
        std::lock_guard lock(mutex);
        if (auto it = installed.find(id); it != installed.end() && it->second) return std::optional(Current{it->second->first, it->second->second});
        return std::optional<Current>();
    }
    std::optional<Release> offer(const ProductSpec& spec, const Version& current) const {
        std::lock_guard lock(mutex);
        auto feed = cache.find(cache_key(spec.product));
        if (feed == cache.end()) return std::nullopt;
        std::vector<Release> allowed;
        for (const auto& r : feed->second.releases)
            if (offer_allowed(state, spec.product.id, r.version)) allowed.push_back(r);
        auto pin = state.pins.find(spec.product.id);
        const auto* r = newest(allowed, current, spec.product.prereleases, pin == state.pins.end() ? nullptr : &pin->second);
        return r ? std::optional(*r) : std::nullopt;
    }
    std::string changelog(const ProductSpec& spec, const Version& from, const Version& to) const {
        std::lock_guard lock(mutex);
        auto it = cache.find(cache_key(spec.product));
        return it == cache.end() ? std::string() : changelog_text(it->second.releases, from, to);
    }
    SignatureStatus verify(std::string_view id, const Staged& s) {
        SignatureStatus status{SignatureStatus::Kind::NoTrustedKeys};
        if (!config.trusted_keys.empty()) {
            auto r = verify_staged(s, config.trusted_keys);
            status = r ? SignatureStatus{SignatureStatus::Kind::Verified}
                       : r.error().code == Errc::auth ? SignatureStatus{SignatureStatus::Kind::Unsigned}
                                                       : SignatureStatus{SignatureStatus::Kind::Rejected, r.error().msg};
        }
        std::lock_guard lock(mutex);
        signatures.insert_or_assign({std::string(id), s.manifest.version}, status);
        return status;
    }
    Result<SwapOutcome> do_swap(std::string_view id, const Version& to, const TurnGate& turns) const {
        return updater::swap(config.root, id, to, config.trusted_keys, id == app, turns);
    }
    GateReport run_checks(const ProductSpec& spec, const Current& current, const Path& next, const Version& to, const Updater& self) const;
    ProductStatus status(const ProductSpec& spec) const;
};

GateReport Updater::Inner::run_checks(const ProductSpec& spec, const Current& current, const Path& next, const Version& to, const Updater& self) const {
    const auto& id = spec.product.id;
    const auto notes = changelog(spec, current.version, to);
    const auto reviewer = id == config.reviewer ? current.executable : self.executable(config.reviewer);
    std::optional<CheckResult> note;
    if (notes.find_first_not_of(" \t\r\n") == std::string::npos)
        note = CheckResult{GateCheck::Changelog, Verdict::Pass, {"no release notes published after " + current.version.to_string()}};
    else if (!reviewer || !config.probes.review)
        note = CheckResult::failed_to_run(GateCheck::Changelog, config.reviewer + " is not installed to review it");
    const bool omp = spec.gates.type == Gates::Type::Omp;
    if (omp && !current.executable)
        return {id, current.version, to, {CheckResult::failed_to_run(GateCheck::ToolSchemas, "the version in use has no executable to compare with")}};
    if (omp && !config.probes.tools)
        return {id, current.version, to, {CheckResult::failed_to_run(GateCheck::ToolSchemas, "no gate probes are configured")}};
    GateInputs in{current.executable.value_or(Path{}), next, &config.probes, omp ? &spec.gates.omp : nullptr, note ? std::nullopt : reviewer, notes};
    auto report = run_gates(id, current.version, to, in);
    if (note) report.checks.push_back(std::move(*note));
    return report;
}

ProductStatus Updater::Inner::status(const ProductSpec& spec) const {
    const auto& id = spec.product.id;
    ProductStatus s{id, spec.label, spec.product.kind};
    s.source = spec.product.feed.type == Feed::Type::GitHub ? "GitHub " + spec.product.feed.owner + "/" + spec.product.feed.repo
                                                            : "npm " + spec.product.feed.package;
    auto act = active(config.root, id);
    if (act) s.active = *act;
    auto cur = current(spec);
    if (cur && *cur) s.current = (*cur)->version;
    using K = InstalledStatus::Kind;
    if (spec.installed.running) s.installed.kind = K::Running;
    else if (s.active) s.installed = cur && *cur && (*cur)->executable ? InstalledStatus{K::Managed, *(*cur)->executable} : InstalledStatus{K::Missing, {}, "the active version has no executable"};
    const auto version = s.current.value_or(Version{});
    s.offer = offer(spec, version);
    if (s.offer) s.changelog = changelog(spec, version, s.offer->version);
    std::lock_guard lock(mutex);
    if (auto it = errors.find(id); it != errors.end()) s.error = it->second;
    if (!act && !s.error) s.error = act.error().msg;
    if (auto it = installed.find(id); it != installed.end() && !spec.installed.running && !s.active)
        s.installed = it->second ? InstalledStatus{K::System, it->second->second} : InstalledStatus{K::Missing, {}, it->second.error().msg};
    if (auto it = cache.find(cache_key(spec.product)); it != cache.end())
        for (const auto& r : it->second.releases)
            if ((spec.product.prereleases == Prereleases::Include || r.version.pre.empty()) && (!s.newest || r.version > *s.newest)) s.newest = r.version;
    auto get = [](const auto& map, const auto& key) { auto it = map.find(key); return it == map.end() ? std::nullopt : std::optional(it->second); };
    if (s.offer) s.signature = get(signatures, std::pair{id, s.offer->version});
    s.last_check_unix = get(state.last_check_unix, id);
    s.report = get(state.reports, id);
    s.held = get(state.held, id);
    s.pending_swap = get(state.pending_swap, id);
    s.pin = get(state.pins, id);
    s.waiting_past = get(state.waits, id);
    std::error_code ec;
    for (fs::directory_iterator it(config.root / "versions" / id, ec), end; !ec && it != end; it.increment(ec))
        if (auto v = Version::parse(it->path().filename().string()); v && fs::is_regular_file(it->path() / std::string(MANIFEST_FILE))) s.staged.push_back(*v);
    std::ranges::sort(s.staged);
    s.restart_required = spec.installed.running && s.active && s.active->current != *spec.installed.running;
    return s;
}

Result<Updater> Updater::open(UpdaterConfig config) {
    auto state = read_json<UpdaterState>(config.root / "state.json");
    if (!state) return std::unexpected(state.error());
    auto cache = read_json<std::map<std::string, CachedFeed>>(config.root / "feeds.json"); // a corrupt cache is refetched
    if (!cache && cache.error().code != Errc::corrupt) return std::unexpected(cache.error());
    auto inner = std::make_shared<Inner>();
    for (const auto& p : config.products)
        if (p.product.kind.kind == ProductKind::Kind::App && inner->app.empty()) inner->app = p.product.id;
    inner->config = std::move(config);
    inner->state = state->value_or(UpdaterState{});
    inner->cache = cache ? cache->value_or(std::map<std::string, CachedFeed>{}) : std::map<std::string, CachedFeed>{};
    return Updater(std::move(inner));
}

const UpdaterConfig& Updater::config() const { return inner_->config; }

void Updater::detect() const {
    std::vector<std::future<std::pair<std::string, Result<std::pair<Version, Path>>>>> running;
    for (const auto& spec : inner_->config.products) {
        if (spec.installed.running) continue;
        running.push_back(std::async(std::launch::async, [id = spec.product.id, path = spec.installed.executable, t = inner_->config.probe_timeout] {
            auto found = runtime::exec::which(path);
            if (!found) return std::pair{id, Result<std::pair<Version, Path>>(fail(Errc::not_found, path.string() + " not found"))};
            auto v = executable_version(*found, t);
            return std::pair{id, v ? Result<std::pair<Version, Path>>(std::pair{*v, *found}) : std::unexpected(v.error())};
        }));
    }
    std::vector<std::pair<std::string, Result<std::pair<Version, Path>>>> results;
    for (auto& f : running) results.push_back(f.get());
    std::lock_guard lock(inner_->mutex);
    for (auto& [id, r] : results) inner_->installed.insert_or_assign(id, std::move(r));
}

std::optional<Path> Updater::executable(std::string_view id) const {
    auto spec = inner_->spec(id);
    auto cur = spec ? inner_->current(**spec) : std::unexpected(spec.error());
    return cur && *cur ? (*cur)->executable : std::nullopt;
}

namespace {
// The version in use, detecting system executables first when nothing was detected yet.
Result<std::optional<Current>> current_or_detect(const Updater& self, Updater::Inner& in, const ProductSpec& spec) {
    bool detected = spec.installed.running.has_value();
    {
        std::lock_guard lock(in.mutex);
        detected = detected || in.installed.contains(spec.product.id);
    }
    auto cur = in.current(spec);
    if (!detected && cur && !*cur) self.detect(), cur = in.current(spec);
    return cur;
}
} // namespace

Result<std::optional<Release>> Updater::check(std::string_view id) const {
    auto work = [&]() -> Result<std::optional<Release>> {
        auto spec = inner_->spec(id);
        if (!spec) return std::unexpected(spec.error());
        const auto& product = (*spec)->product;
        const auto key = inner_->cache_key(product);
        std::optional<CachedFeed> cached;
        {
            std::lock_guard lock(inner_->mutex);
            if (auto it = inner_->cache.find(key); it != inner_->cache.end()) cached = it->second;
        }
        const bool gh = product.feed.type == Feed::Type::GitHub;
        auto r = fetch(product, cached ? &*cached : nullptr, gh ? inner_->config.github_api : inner_->config.npm_registry,
                       inner_->config.github_token);
        if (!r) return std::unexpected(r.error());
        if (r->not_modified && !cached) return fail(Errc::protocol, key + " answered 304 without a cached response");
        {
            std::lock_guard lock(inner_->mutex);
            if (!r->not_modified) {
                if (r->rate_limit) inner_->rate_limit = r->rate_limit;
                inner_->cache.insert_or_assign(key, std::move(r->feed));
                if (auto ok = runtime::fs::write_json_atomic(inner_->config.root / "feeds.json", settings::to_json(inner_->cache)); !ok)
                    return std::unexpected(ok.error());
            }
            inner_->state.last_check_unix.insert_or_assign(std::string(id), runtime::time::now_secs());
            if (auto ok = inner_->save_state(); !ok) return std::unexpected(ok.error());
        }
        auto cur = current_or_detect(*this, *inner_, **spec);
        if (!cur) return std::unexpected(cur.error());
        return inner_->offer(**spec, *cur ? (*cur)->version : Version{});
    };
    return inner_->note(id, work());
}

std::vector<std::pair<std::string, Result<std::optional<Release>>>> Updater::check_all() const {
    std::vector<std::future<std::pair<std::string, Result<std::optional<Release>>>>> running;
    for (const auto& spec : inner_->config.products)
        running.push_back(std::async(std::launch::async, [this, id = spec.product.id] { return std::pair{id, check(id)}; }));
    std::vector<std::pair<std::string, Result<std::optional<Release>>>> out;
    for (auto& f : running) out.push_back(f.get());
    return out;
}

namespace {
// The spec, the version in use and the release offered over it.
struct Offered {
    const ProductSpec* spec;
    std::optional<Current> current;
    Release release;
};
Result<Offered> offered(const Updater& self, Updater::Inner& in, std::string_view id) {
    auto spec = in.spec(id);
    if (!spec) return std::unexpected(spec.error());
    auto cur = current_or_detect(self, in, **spec);
    if (!cur) return std::unexpected(cur.error());
    auto release = in.offer(**spec, *cur ? (*cur)->version : Version{});
    if (!release) return fail(Errc::not_found, "no update is offered for " + std::string(id) + "; check its feed first");
    return Offered{*spec, *cur, std::move(*release)};
}
Result<Staged> staged_offer(const Updater::Inner& in, const Offered& o) {
    auto found = staged(in.config.root, o.spec->product.id, o.release.version);
    if (!found) return std::unexpected(found.error());
    if (!*found) return fail(Errc::not_found, o.spec->product.id + " " + o.release.version.to_string() + " is not staged yet");
    return std::move(**found);
}
} // namespace

Result<Version> Updater::stage(std::string_view id) const {
    auto work = [&]() -> Result<Version> {
        auto o = offered(*this, *inner_, id);
        if (!o) return std::unexpected(o.error());
        auto s = updater::stage(inner_->config.root, o->release);
        if (!s) return std::unexpected(s.error());
        if (id == inner_->app) inner_->verify(id, *s);
        return o->release.version;
    };
    return inner_->note(id, work());
}

Result<SignatureStatus> Updater::verify(std::string_view id) const {
    auto o = offered(*this, *inner_, id);
    auto s = o ? staged_offer(*inner_, *o) : std::unexpected(o.error());
    if (!s) return std::unexpected(s.error());
    return inner_->verify(id, *s);
}

Result<GateReport> Updater::gate(std::string_view id) const {
    auto work = [&]() -> Result<GateReport> {
        auto o = offered(*this, *inner_, id);
        if (!o) return std::unexpected(o.error());
        if (!o->current) {
            std::lock_guard lock(inner_->mutex);
            auto it = inner_->installed.find(std::string(id));
            return fail(Errc::not_found, std::string(id) + " is not installed: " + (it != inner_->installed.end() && !it->second ? it->second.error().msg : "no version found"));
        }
        auto s = staged_offer(*inner_, *o);
        if (!s) return std::unexpected(s.error());
        GateReport report{std::string(id), o->current->version, o->release.version, {}};
        if (o->spec->gates.type != Gates::Type::None) {
            auto next = staged_executable(*o->spec, *s);
            if (!next) return std::unexpected(next.error());
            report = inner_->run_checks(*o->spec, *o->current, *next, o->release.version, *this);
        }
        std::lock_guard lock(inner_->mutex);
        record(inner_->state, report, runtime::time::now_secs());
        inner_->state.reports.insert_or_assign(std::string(id), report);
        if (auto ok = inner_->save_state(); !ok) return std::unexpected(ok.error());
        return report;
    };
    return inner_->note(id, work());
}

Result<std::optional<Version>> Updater::choose(std::string_view id, HoldChoice choice) const {
    auto work = [&]() -> Result<std::optional<Version>> {
        auto spec = inner_->spec(id);
        auto cur = spec ? inner_->current(**spec) : std::unexpected(spec.error());
        if (!cur) return std::unexpected(cur.error());
        if (!*cur) return fail(Errc::not_found, std::string(id) + " is not installed: no version in use");
        std::lock_guard lock(inner_->mutex);
        auto to = apply_choice(inner_->state, id, (*cur)->version, choice);
        if (auto ok = inner_->save_state(); !ok) return std::unexpected(ok.error());
        return to;
    };
    return inner_->note(id, work());
}

Result<> Updater::unpin(std::string_view id) const {
    if (auto spec = inner_->spec(id); !spec) return std::unexpected(spec.error());
    std::lock_guard lock(inner_->mutex);
    inner_->state.pins.erase(std::string(id));
    inner_->state.waits.erase(std::string(id));
    return inner_->save_state();
}

Result<> Updater::set_pins(std::map<std::string, Version> pins) const {
    for (const auto& [id, _] : pins)
        if (auto spec = inner_->spec(id); !spec) return std::unexpected(spec.error());
    std::lock_guard lock(inner_->mutex);
    if (inner_->state.pins == pins) return {};
    inner_->state.pins = std::move(pins);
    return inner_->save_state();
}

std::vector<std::pair<std::string, Result<SwapOutcome>>> Updater::apply_pending(const TurnGate& turns) const {
    std::vector<std::string> pending;
    {
        std::lock_guard lock(inner_->mutex);
        for (const auto& [id, _] : inner_->state.pending_swap) pending.push_back(id);
    }
    std::vector<std::pair<std::string, Result<SwapOutcome>>> out;
    for (const auto& id : pending) out.emplace_back(id, swap(id, turns));
    return out;
}

Result<SwapOutcome> Updater::swap(std::string_view id, const TurnGate& turns) const {
    auto work = [&]() -> Result<SwapOutcome> {
        if (auto spec = inner_->spec(id); !spec) return std::unexpected(spec.error());
        Version to;
        {
            std::lock_guard lock(inner_->mutex);
            auto it = inner_->state.pending_swap.find(std::string(id));
            if (it == inner_->state.pending_swap.end()) return fail(Errc::not_found, "no update is pending for " + std::string(id));
            to = it->second;
        }
        auto outcome = inner_->do_swap(id, to, turns);
        if (!outcome || outcome->type != SwapOutcome::Type::Deferred) {
            std::lock_guard lock(inner_->mutex);
            inner_->state.pending_swap.erase(std::string(id));
            if (auto ok = inner_->save_state(); !ok) return std::unexpected(ok.error());
        }
        return outcome;
    };
    return inner_->note(id, work());
}

Result<SwapOutcome> Updater::rollback(std::string_view id, const TurnGate& turns) const {
    auto work = [&]() -> Result<SwapOutcome> {
        if (auto spec = inner_->spec(id); !spec) return std::unexpected(spec.error());
        auto outcome = updater::rollback(inner_->config.root, id, inner_->config.trusted_keys, id == inner_->app, turns);
        if (outcome && outcome->type == SwapOutcome::Type::Swapped) {
            std::lock_guard lock(inner_->mutex);
            inner_->state.pending_swap.erase(std::string(id));
            if (auto ok = inner_->save_state(); !ok) return std::unexpected(ok.error());
        }
        return outcome;
    };
    return inner_->note(id, work());
}

Overview Updater::overview() const {
    Overview out;
    for (const auto& spec : inner_->config.products) out.products.push_back(inner_->status(spec));
    std::lock_guard lock(inner_->mutex);
    out.github_rate_limit = inner_->rate_limit;
    return out;
}

} // namespace loa::updater
