// `config.toml` <-> `Config` through the field tables, the validation rules and `Store`.

#include "loa/settings/settings.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <ranges>
#include <sstream>
#include <stop_token>
#include <thread>

#include <toml++/toml.hpp>

#include "loa/runtime/fs.hpp"

namespace loa::settings {

void detail::bad(std::string_view key, std::string_view what) {
    throw Bad{key.empty() ? "expected " + std::string(what) : "`" + std::string(key) + "` must be " + std::string(what)};
}

bool ProjectSettings::mcp_tool_enabled(std::string_view server, std::string_view tool) const {
    auto it = disabled_mcp_tools.find(std::string(server));
    return it == disabled_mcp_tools.end() || !it->second.contains(std::string(tool));
}

ProjectSettings Config::project(std::string_view id) const {
    auto it = projects.find(std::string(id));
    return it == projects.end() ? ProjectSettings{} : it->second;
}

namespace {

// ---- TOML <-> JSON for the known keys; unknown keys stay TOML ----

json::Value from_toml(const toml::node& n) {
    if (auto* t = n.as_table()) {
        json::Object o;
        for (const auto& [k, v] : *t) o.emplace_back(std::string(k.str()), from_toml(v));
        return o;
    }
    if (auto* a = n.as_array()) {
        json::Array out;
        for (const auto& v : *a) out.push_back(from_toml(v));
        return out;
    }
    if (auto s = n.value_exact<std::string>()) return *s;
    if (auto i = n.value_exact<std::int64_t>()) return *i;
    if (auto d = n.value_exact<double>()) return *d;
    if (auto b = n.value_exact<bool>()) return *b;
    std::ostringstream text; // dates and times
    n.visit([&](const auto& v) { text << v; });
    return text.str();
}

std::unique_ptr<toml::node> to_toml(const json::Value& v) {
    if (auto* o = v.as_object()) {
        auto t = std::make_unique<toml::table>();
        for (const auto& [k, e] : *o) {
            const bool empty = e.as_object() && e.as_object()->empty();
            if (!e.is_null() && !empty) t->insert(k, std::move(*to_toml(e)));
        }
        return t;
    }
    if (auto* a = v.as_array()) {
        auto out = std::make_unique<toml::array>();
        for (const auto& e : *a) out->push_back(std::move(*to_toml(e)));
        return out;
    }
    if (auto* s = v.as_string()) return std::make_unique<toml::value<std::string>>(*s);
    if (auto* b = v.as_bool()) return std::make_unique<toml::value<bool>>(*b);
    if (auto i = v.as_i64()) return std::make_unique<toml::value<std::int64_t>>(*i);
    if (auto u = v.as_u64()) return std::make_unique<toml::value<std::int64_t>>(static_cast<std::int64_t>(*u));
    return std::make_unique<toml::value<double>>(v.as_f64().value_or(0.0));
}

std::string write(const toml::table& t) {
    std::ostringstream out;
    out << toml::toml_formatter(t, toml::toml_formatter::default_flags & ~toml::format_flags::indentation & ~toml::format_flags::allow_literal_strings);
    return out.str();
}

// Moves the keys of `doc` that `T`'s field table doesn't name into `unknown`, recursing into
// described members and maps of described values.
template <class T>
void split_unknown(toml::table& doc, toml::table& unknown) {
    std::vector<std::string> stray;
    for (auto& [key, node] : doc) {
        bool known = false;
        T proto{};
        each(proto, [&](std::string_view name, auto& m, int = 0) {
            using M = std::remove_cvref_t<decltype(m)>;
            if (name != key.str()) return;
            known = true;
            auto* sub = node.as_table();
            if (!sub) return;
            toml::table inner;
            if constexpr (Described<M>) split_unknown<M>(*sub, inner);
            else if constexpr (detail::optional_described<M>) split_unknown<typename M::value_type>(*sub, inner);
            else if constexpr (detail::map_described<M>) {
                for (auto& [k, e] : *sub) {
                    toml::table deeper;
                    if (auto* et = e.as_table()) split_unknown<typename M::mapped_type>(*et, deeper);
                    if (!deeper.empty()) inner.insert(k, std::move(deeper));
                }
            }
            if (!inner.empty()) unknown.insert(key, std::move(inner));
        });
        if (!known) stray.emplace_back(key.str());
    }
    for (const auto& k : stray) {
        unknown.insert_or_assign(k, std::move(*doc.get(k)));
        doc.erase(k);
    }
}

// Puts unknown keys back where the schema of `T` says they were; a key whose known parent
// table is gone goes with it.
template <class T>
void merge_unknown(toml::table& doc, const toml::table& unknown) {
    for (const auto& [key, v] : unknown) {
        toml::table* at = doc.get_as<toml::table>(key);
        bool known = false;
        T proto{};
        each(proto, [&](std::string_view name, auto& m, int = 0) {
            using M = std::remove_cvref_t<decltype(m)>;
            if (name != key.str()) return;
            known = true;
            if (!at || !v.is_table()) return;
            if constexpr (Described<M>) merge_unknown<M>(*at, *v.as_table());
            else if constexpr (detail::optional_described<M>) merge_unknown<typename M::value_type>(*at, *v.as_table());
            else if constexpr (detail::map_described<M>)
                for (const auto& [k, e] : *v.as_table())
                    if (auto* entry = at->get_as<toml::table>(k); entry && e.is_table()) merge_unknown<typename M::mapped_type>(*entry, *e.as_table());
        });
        if (!known) doc.insert(key, v);
    }
}

Result<toml::table> parse_toml(std::string_view text) {
#if TOML_EXCEPTIONS
    try {
        return toml::parse(text);
    } catch (const toml::parse_error& e) {
        std::ostringstream m;
        m << e;
        return fail(Errc::parse, m.str());
    }
#else
    auto r = toml::parse(text);
    if (!r) {
        std::ostringstream m;
        m << r.error();
        return fail(Errc::parse, m.str());
    }
    return std::move(r).table();
#endif
}

} // namespace

Result<Config> decode(std::string_view text) {
    auto doc = parse_toml(text);
    if (!doc) return std::unexpected(std::move(doc.error()));
    auto version = (*doc)["version"].value_exact<std::int64_t>();
    if (!version) return fail(Errc::invalid_argument, "version: missing or not an integer");
    if (*version != CURRENT_VERSION)
        return fail(Errc::unsupported, "config schema version " + std::to_string(*version) + ", this build reads " +
                                           std::to_string(CURRENT_VERSION));
    doc->erase("version");
    Appearance appearance;
    if (auto* theme = doc->get("theme")) {
        if (auto name = theme->value_exact<std::string>()) appearance.theme = *name;
        else if (auto* t = theme->as_table()) {
            if (auto n = (*t)["name"].value_exact<std::string>()) appearance.theme = *n;
            t->erase("name");
            appearance.overrides = write(*t);
        } else return fail(Errc::invalid_argument, "theme: must be a name or a table");
        doc->erase("theme");
    }
    toml::table unknown;
    split_unknown<Config>(*doc, unknown);
    auto config = from_json<Config>(from_toml(*doc));
    if (!config) return fail(Errc::invalid_argument, config.error().msg);
    config->appearance = std::move(appearance);
    if (!unknown.empty()) config->unknown = write(unknown);
    if (auto ok = config->validate(); !ok) return std::unexpected(std::move(ok.error()));
    return config;
}

Result<std::string> encode(const Config& config) {
    auto doc = std::move(*to_toml(to_json(config))->as_table());
    if (config.appearance.overrides.empty()) {
        doc.insert_or_assign("theme", config.appearance.theme);
    } else {
        auto t = parse_toml(config.appearance.overrides);
        if (!t) return fail(Errc::invalid_argument, "theme overrides: " + t.error().msg);
        t->insert_or_assign("name", config.appearance.theme);
        doc.insert_or_assign("theme", std::move(*t));
    }
    doc.insert_or_assign("version", std::int64_t{CURRENT_VERSION});
    if (!config.unknown.empty()) {
        auto unknown = parse_toml(config.unknown);
        if (!unknown) return fail(Errc::invalid_argument, "unknown keys: " + unknown.error().msg);
        merge_unknown<Config>(doc, *unknown);
    }
    return write(doc);
}

Result<json::Value> parse_toml_json(std::string_view text) {
    return parse_toml(text).transform([](const toml::table& t) { return from_toml(t); });
}

// ---- validation ----

namespace {

bool blank(std::string_view s) {
    return std::ranges::all_of(s, [](unsigned char c) { return c == ' ' || (c >= '\t' && c <= '\r'); });
}
bool http(std::string_view s) {
    for (std::string_view scheme : {"https://", "http://"})
        if (s.starts_with(scheme) && s.size() > scheme.size()) return true;
    return false;
}

// The reason `answer` is not a valid default for decision kind `kind`, or empty.
std::string bad_answer(std::string_view kind, const std::string& answer) {
    if (kind == "approval" && answer != "allow_once" && answer != "allow_session" && answer != "deny")
        return "must be one of allow_once, allow_session, deny, found \"" + answer + "\"";
    if (kind == "plan" && answer != "approve" && answer != "reject") return "must be one of approve, reject, found \"" + answer + "\"";
    if (kind == "question" && blank(answer)) return "must not be empty";
    if (kind == "form") {
        auto v = json::parse(answer);
        if (!v || !v->is_object()) return "must be a JSON object";
    }
    return {};
}

// One rule: the key it reports and a check returning the failing map key (for `*`) and reason.
struct Rule {
    std::string_view key;
    std::function<std::optional<std::pair<std::string, std::string>>(const Config&)> check;
};

template <class Map, class Bad>
std::optional<std::pair<std::string, std::string>> any(const Map& map, Bad bad) {
    for (const auto& [k, v] : map)
        if (std::string r = bad(v); !r.empty()) return std::pair{std::string(k), r};
    return std::nullopt;
}
std::optional<std::pair<std::string, std::string>> when(bool broken, std::string reason) {
    if (broken) return std::pair{std::string(), std::move(reason)};
    return std::nullopt;
}

const std::vector<Rule>& rules() {
    static const std::vector<Rule> r = {
        {"harness.default", [](const Config& c) { return when(blank(c.harness.default_), "must name a harness"); }},
        {"harness.executables.*", [](const Config& c) { return any(c.harness.executables, [](const auto& p) { return p.empty() ? "must not be empty" : ""; }); }},
        {"network.port", [](const Config& c) { return when(c.network.port == 0, "must be between 1 and 65535"); }},
        {"network.relay",
         [](const Config& c) {
             const auto& r = c.network.relay;
             return when(r != "default" && r != "off" && !http(r), "must be \"default\", \"off\" or an http(s) URL, found \"" + r + "\"");
         }},
        {"updater.check_interval_secs", [](const Config& c) { return when(c.updater.check_interval_secs == 0, "must be at least 1"); }},
        {"updater.pins.*", [](const Config& c) { return any(c.updater.pins, [](const auto& v) { return blank(v) ? "must be a version" : ""; }); }},
        {"unattended.*.answer",
         [](const Config& c) {
             const auto& u = c.unattended;
             const std::map<std::string, const std::optional<DecisionDefault>*> kinds = {
                 {"approval", &u.approval}, {"question", &u.question}, {"plan", &u.plan}, {"form", &u.form}};
             for (const auto& [kind, d] : kinds) {
                 if (!*d) continue;
                 if ((*d)->timeout_secs == 0) return std::optional(std::pair{kind, std::string("timeout_secs must be at least 1")});
                 if (auto why = bad_answer(kind, (*d)->answer); !why.empty()) return std::optional(std::pair{kind, why});
             }
             return std::optional<std::pair<std::string, std::string>>();
         }},
        {"mcp_servers", [](const Config& c) { return when(std::ranges::any_of(c.mcp_servers, [](const auto& e) { return blank(e.first); }), "server names must not be empty"); }},
        {"mcp_servers.*",
         [](const Config& c) {
             return any(c.mcp_servers, [](const McpServer& s) -> std::string {
                 if (s.command && s.url) return "set `command` or `url`, not both";
                 if (!s.command && !s.url) return "set `command` (stdio) or `url` (HTTP)";
                 if (s.command && (blank(*s.command) || !s.headers.empty())) return "`command` must not be empty; `headers` only apply to `url` servers";
                 if (s.url && (!http(*s.url) || !s.args.empty() || !s.env.empty())) return "`url` must be http(s); `args`/`env` only apply to `command` servers";
                 return "";
             });
         }},
        {"remote_hosts.*",
         [](const Config& c) {
             return any(c.remote_hosts, [](const RemoteHost& h) -> std::string {
                 if (blank(h.host)) return "host must not be empty";
                 if (h.port == std::optional<std::uint16_t>(0)) return "port must be between 1 and 65535";
                 for (const auto& p : h.allowed_paths) {
                     auto parts = std::views::split(std::string_view(p), '/');
                     bool dotdot = std::ranges::any_of(parts, [](auto part) { return std::string_view(part.begin(), part.end()) == ".."; });
                     if (!p.starts_with('/') || dotdot) return "allowed_paths must be absolute without `..`, found \"" + p + "\"";
                 }
                 return "";
             });
         }},
        {"projects.*",
         [](const Config& c) {
             return any(c.projects, [](const ProjectSettings& p) -> std::string {
                 if (blank(p.digest_role)) return "digest_role must name a model role";
                 if (p.token_budget == 0) return "token_budget must be at least 1";
                 if (std::ranges::any_of(p.pinned_files, [](const auto& f) { return f.empty(); })) return "pinned_files must not hold empty paths";
                 return "";
             });
         }},
    };
    return r;
}

} // namespace

Result<> Config::validate() const {
    for (const Rule& rule : rules()) {
        if (auto f = rule.check(*this)) {
            std::string key(rule.key);
            if (auto star = key.find('*'); star != std::string::npos) key.replace(star, 1, f->first);
            return fail(Errc::invalid_argument, key + ": " + f->second);
        }
    }
    return {};
}

// ---- Store ----

namespace {
struct Stamp {
    std::filesystem::file_time_type modified;
    std::uintmax_t size = 0;
    friend bool operator==(const Stamp&, const Stamp&) = default;
};
std::optional<Stamp> stamp(const std::filesystem::path& path) {
    std::error_code ec;
    auto modified = std::filesystem::last_write_time(path, ec);
    if (ec) return std::nullopt;
    auto size = std::filesystem::file_size(path, ec);
    if (ec) return std::nullopt;
    return Stamp{modified, size};
}
} // namespace

struct Store::State {
    std::filesystem::path path;
    std::mutex mutex;
    std::optional<std::pair<Stamp, Config>> cache;
    std::jthread watcher; // last member: stops first

    ~State() {
        if (watcher.joinable() && watcher.get_id() == std::this_thread::get_id()) watcher.detach();
    }
};

Store::Store(std::filesystem::path path) : state_(std::make_shared<State>()) { state_->path = std::move(path); }

const std::filesystem::path& Store::path() const noexcept { return state_->path; }

Result<Config> Store::load() const {
    auto& s = *state_;
    auto on_disk = stamp(s.path);
    {
        std::lock_guard lock(s.mutex);
        if (s.cache && on_disk && s.cache->first == *on_disk) return s.cache->second;
    }
    auto text = runtime::fs::read_optional(s.path);
    if (!text) return fail(Errc::io, "reading " + s.path.string() + ": " + text.error().msg);
    if (!*text) return Config{};
    auto config = decode(**text);
    if (!config) return fail(config.error().code, s.path.string() + ": " + config.error().msg);
    std::lock_guard lock(s.mutex);
    if (on_disk) s.cache.emplace(*on_disk, *config);
    return config;
}

Result<> Store::save(const Config& config) const {
    if (auto ok = config.validate(); !ok) return ok;
    auto text = encode(config);
    if (!text) return std::unexpected(std::move(text.error()));
    auto& s = *state_;
    std::lock_guard lock(s.mutex);
    s.cache.reset();
    if (auto written = runtime::fs::write_atomic(s.path, *text); !written)
        return fail(Errc::io, "writing " + s.path.string() + ": " + written.error().msg);
    if (auto at = stamp(s.path)) s.cache.emplace(*at, config);
    return {};
}

void Store::watch(std::function<void(const Config&)> on_change, std::chrono::milliseconds every) {
    std::weak_ptr<State> weak = state_;
    // The baseline is taken here, not on the thread: a write right after `watch` returns must count
    // as a change even if the thread has not started yet.
    state_->watcher = std::jthread([weak, on_change = std::move(on_change), every, seen = stamp(state_->path)](std::stop_token stop) mutable {
        std::mutex m;
        std::condition_variable_any cv;
        while (!stop.stop_requested()) {
            std::unique_lock lock(m);
            cv.wait_for(lock, stop, every, [] { return false; });
            auto s = weak.lock();
            if (!s || stop.stop_requested()) return;
            auto now = stamp(s->path);
            if (now == seen) continue;
            seen = now;
            auto config = Store(s).load();
            s.reset();
            if (config) on_change(*config);
        }
    });
}

} // namespace loa::settings
