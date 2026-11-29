// Conversion between the raw TOML document and `Config`. The decoder mirrors serde's
// behavior: fields in key order, serde error messages, the path of the failing value
// and the paths of ignored keys. Each struct lists its fields once; both directions use it.

#include "loa/settings/app/codec.hpp"

#include <concepts>
#include <limits>
#include "models/text_util.hpp"

namespace loa::settings::app {
namespace {

using toml::Array;
using toml::Table;
using toml::Value;
using Path = std::vector<std::string>;

struct DecodeError {
    Path path;
    std::string message;
};

std::string join(const Path& path) {
    if (path.empty()) return "(top level)";
    std::string s;
    for (const auto& seg : path) {
        if (!s.empty() && !seg.starts_with('[')) s += '.';
        s += seg;
    }
    return s;
}

[[noreturn]] void fail(const Path& path, std::string message) { throw DecodeError{path, std::move(message)}; }

// serde's `Unexpected` text for a value.
std::string unexpected(const Value& v) {
    if (auto* s = v.as_string()) return "string \"" + *s + "\"";
    if (auto* i = v.as_integer()) return "integer `" + std::to_string(*i) + "`";
    if (auto* f = v.as_float()) return "floating point `" + toml::write_value(*f) + "`";
    if (auto* b = v.as_bool()) return std::string("boolean `") + (*b ? "true" : "false") + "`";
    if (v.as_array()) return "sequence";
    return "map";
}

[[noreturn]] void invalid_type(const Path& path, const Value& v, std::string_view expected) {
    fail(path, "invalid type: " + unexpected(v) + ", expected " + std::string(expected));
}

Path child(const Path& path, std::string key) {
    Path p = path;
    p.push_back(std::move(key));
    return p;
}

// The file form of `McpServer`.
struct McpServerRepr {
    bool enabled = true;
    std::optional<std::string> command, url;
    std::vector<std::string> args;
    std::map<std::string, std::string> env, headers;
};

enum : int { Required = 1, OmitDefault = 2 };

template <class T>
constexpr std::string_view kStruct{};
template <class T>
constexpr bool is_optional = false;
template <class T>
constexpr bool is_optional<std::optional<T>> = true;

// `each(s, f)` calls `f(key, member, flags)` for every field of `T`, const or not.
#define LOA_FIELDS(T)                                                                                                  \
    template <>                                                                                                        \
    constexpr std::string_view kStruct<T> = "struct " #T;                                                              \
    template <class S, class F>                                                                                        \
        requires std::same_as<std::remove_const_t<S>, T>                                                               \
    void each(S& s, F&& f)

LOA_FIELDS(ActiveProject) {
    f("name", s.name, Required);
    f("cwd", s.cwd, Required);
}
LOA_FIELDS(HarnessSettings) {
    f("default", s.default_);
    f("executables", s.executables);
    f("approval_mode", s.approval_mode);
}
LOA_FIELDS(Discovery) {
    f("mdns", s.mdns);
    f("tailscale", s.tailscale);
}
LOA_FIELDS(NetworkSettings) {
    f("port", s.port);
    f("relay", s.relay);
    f("discovery", s.discovery);
}
LOA_FIELDS(UpdaterSettings) {
    f("check_interval_secs", s.check_interval_secs);
    f("pins", s.pins);
    f("github_token", s.github_token);
    f("trusted_keys", s.trusted_keys, OmitDefault);
}
LOA_FIELDS(DecisionDefault) {
    f("timeout_secs", s.timeout_secs, Required);
    f("answer", s.answer, Required);
    f("reason", s.reason);
}
LOA_FIELDS(UnattendedSettings) {
    f("approval", s.approval);
    f("question", s.question);
    f("plan", s.plan);
    f("form", s.form);
}
LOA_FIELDS(SurfaceSettings) {
    f("video", s.video);
    f("browser_capture", s.browser_capture);
}
LOA_FIELDS(McpServerRepr) {
    f("enabled", s.enabled);
    f("command", s.command);
    f("args", s.args, OmitDefault);
    f("env", s.env, OmitDefault);
    f("url", s.url);
    f("headers", s.headers, OmitDefault);
}
LOA_FIELDS(RemoteHost) {
    f("host", s.host, Required);
    f("user", s.user);
    f("port", s.port);
    f("proxy_jump", s.proxy_jump);
    f("allowed_paths", s.allowed_paths);
    f("read_only", s.read_only);
    f("commands", s.commands);
    f("auto_approve", s.auto_approve);
}
LOA_FIELDS(ProjectSettings) {
    f("instructions", s.instructions);
    f("pinned_files", s.pinned_files);
    f("digest_role", s.digest_role);
    f("token_budget", s.token_budget);
    f("disabled_tools", s.disabled_tools);
    f("disabled_mcp_tools", s.disabled_mcp_tools);
}
LOA_FIELDS(Config) {
    f("theme", s.appearance);
    f("pinned", s.pinned, OmitDefault);
    f("pinned_projects", s.pinned_projects, OmitDefault);
    f("active_project", s.active_project);
    f("project_tabs", s.project_tabs, OmitDefault);
    f("harness", s.harness);
    f("network", s.network);
    f("updater", s.updater);
    f("unattended", s.unattended);
    f("surfaces", s.surfaces);
    f("mcp_servers", s.mcp_servers);
    f("remote_hosts", s.remote_hosts);
    f("projects", s.projects);
}
#undef LOA_FIELDS

// Datetimes go through serde's buffered `Content` in the flattened overrides and come
// out as strings, as in the Rust app.
Value strip_datetimes(Value v) {
    if (auto* d = v.as_datetime()) return Value(d->text);
    if (auto* t = v.as_table()) {
        for (auto& [k, e] : *t) e = strip_datetimes(std::move(e));
    } else if (auto* a = std::get_if<Array>(&v.data)) {
        for (auto& e : *a) e = strip_datetimes(std::move(e));
    }
    return v;
}

struct Decoder {
    std::vector<Path> ignored;

    static const Table& table(const Value& v, const Path& path, std::string_view expected) {
        if (auto* t = v.as_table()) return *t;
        invalid_type(path, v, expected);
    }

    void get(const Value& v, const Path& path, std::string& out, std::string_view expected = "a string") {
        auto* s = v.as_string();
        if (!s) invalid_type(path, v, expected);
        out = *s;
    }

    void get(const Value& v, const Path& path, std::filesystem::path& out) {
        std::string s;
        get(v, path, s, "path string");
        out = s;
    }

    void get(const Value& v, const Path& path, bool& out) {
        auto* b = v.as_bool();
        if (!b) invalid_type(path, v, "a boolean");
        out = *b;
    }

    template <std::unsigned_integral U>
        requires(!std::same_as<U, bool>)
    void get(const Value& v, const Path& path, U& out) {
        const std::string name = "u" + std::to_string(sizeof(U) * 8);
        auto* i = v.as_integer();
        if (!i) invalid_type(path, v, name);
        if (*i < 0 || static_cast<std::uint64_t>(*i) > std::numeric_limits<U>::max())
            fail(path, "invalid value: integer `" + std::to_string(*i) + "`, expected " + name);
        out = static_cast<U>(*i);
    }

    template <class T>
    void get(const Value& v, const Path& path, std::optional<T>& out) {
        get(v, path, out.emplace());
    }

    template <class T>
    void get(const Value& v, const Path& path, std::vector<T>& out) {
        auto* a = v.as_array();
        if (!a) invalid_type(path, v, "a sequence");
        out.clear();
        for (std::size_t i = 0; i < a->size(); ++i) get((*a)[i], child(path, "[" + std::to_string(i) + "]"), out.emplace_back());
    }

    void get(const Value& v, const Path& path, std::set<std::string>& out) {
        std::vector<std::string> list;
        get(v, path, list);
        out = {list.begin(), list.end()};
    }

    template <class T>
    void get(const Value& v, const Path& path, std::map<std::string, T>& out) {
        out.clear();
        for (const auto& [k, e] : table(v, path, "a map")) get(e, child(path, k), out[k]);
    }

    void get(const Value& v, const Path& path, Appearance& out) {
        if (auto* s = v.as_string()) {
            out = Appearance{ThemeRef{*s}, {}};
            return;
        }
        if (auto* t = v.as_table()) {
            Appearance a;
            bool ok = true;
            for (const auto& [k, e] : *t) {
                if (k != "name") a.overrides.emplace(k, strip_datetimes(e));
                else if (auto* s = e.as_string()) a.theme = ThemeRef{*s};
                else ok = false;
            }
            if (ok) {
                out = std::move(a);
                return;
            }
        }
        fail(path, "data did not match any variant of untagged enum AppearanceRepr");
    }

    void get(const Value& v, const Path& path, Relay& out) {
        auto* s = v.as_string();
        if (!s) fail(path, "data did not match any variant of untagged enum Relay");
        out = Relay::from_string(*s);
    }

    void get(const Value& v, const Path& path, BrowserCapture& out) {
        std::string s;
        get(v, path, s, "enum BrowserCapture");
        if (s == "screencast") out = BrowserCapture::Screencast;
        else if (s == "virtual-display") out = BrowserCapture::VirtualDisplay;
        else fail(path, "unknown variant `" + s + "`, expected `screencast` or `virtual-display`");
    }

    void get(const Value& v, const Path& path, McpServer& out) {
        McpServerRepr r;
        get(v, path, r);
        out.enabled = r.enabled;
        if (r.command && !r.url && r.headers.empty())
            out.transport = loa::contracts::McpStdio{std::move(*r.command), std::move(r.args), std::move(r.env)};
        else if (!r.command && r.url && r.args.empty() && r.env.empty())
            out.transport = loa::contracts::McpHttp{std::move(*r.url), std::move(r.headers)};
        else if (r.command && r.url) fail(path, "set `command` or `url`, not both");
        else if (!r.command && !r.url) fail(path, "set `command` (stdio) or `url` (HTTP)");
        else fail(path, "`args` and `env` only apply to `command` servers, `headers` only to `url` ones");
    }

    template <class T>
        requires(!kStruct<T>.empty())
    void get(const Value& v, const Path& path, T& out) {
        fields(table(v, path, kStruct<T>), path, out);
    }

    template <class T>
    void fields(const Table& t, const Path& path, T& out) {
        std::set<std::string, std::less<>> seen;
        for (const auto& [k, e] : t) {
            bool hit = false;
            each(out, [&](std::string_view key, auto& member, int = 0) {
                if (key == k) get(e, child(path, k), member), hit = true;
            });
            if (hit) seen.insert(k);
            else ignored.push_back(child(path, k));
        }
        each(out, [&](std::string_view key, auto&, int flags = 0) {
            if ((flags & Required) && !seen.contains(key)) fail(path, "missing field `" + std::string(key) + "`");
        });
    }
};

struct Encoder {
    static Value put(const std::string& s) { return s; }
    static Value put(const std::filesystem::path& p) { return p.string(); }
    static Value put(bool b) { return b; }
    static Value put(const Relay& r) { return r.to_string(); }
    static Value put(BrowserCapture c) { return std::string(to_string(c)); }

    template <std::unsigned_integral U>
        requires(!std::same_as<U, bool>)
    static Value put(U u) {
        return static_cast<std::int64_t>(u);
    }

    template <class C>
    static Value list(const C& items) {
        Array out;
        for (const auto& e : items) out.push_back(put(e));
        return out;
    }
    template <class T>
    static Value put(const std::vector<T>& items) { return list(items); }
    template <class T>
    static Value put(const std::set<T>& items) { return list(items); }

    template <class T>
    static Value put(const std::map<std::string, T>& map) {
        Table out;
        for (const auto& [k, e] : map) out.emplace(k, put(e));
        return out;
    }

    static Value put(const Appearance& a) {
        if (a.overrides.empty()) return a.theme.name;
        Table t = a.overrides;
        t.insert_or_assign("name", a.theme.name);
        return t;
    }

    static Value put(const McpServer& s) {
        McpServerRepr r{.enabled = s.enabled};
        if (auto* stdio = std::get_if<loa::contracts::McpStdio>(&s.transport)) {
            r.command = stdio->command, r.args = stdio->args, r.env = stdio->env;
        } else {
            const auto& http = std::get<loa::contracts::McpHttp>(s.transport);
            r.url = http.url, r.headers = http.headers;
        }
        return put(r);
    }

    template <class T>
        requires(!kStruct<T>.empty())
    static Value put(const T& s) {
        Table t;
        each(s, [&](std::string_view key, const auto& m, int flags = 0) {
            using M = std::remove_cvref_t<decltype(m)>;
            if constexpr (is_optional<M>) {
                if (m) t.emplace(std::string(key), put(*m));
            } else if (!(flags & OmitDefault) || !(m == M{})) {
                t.emplace(std::string(key), put(m));
            }
        });
        return t;
    }
};

const Value* lookup(const Table& doc, const Path& path) {
    const Table* t = &doc;
    for (std::size_t i = 0; i + 1 < path.size(); ++i) {
        auto it = t->find(path[i]);
        if (it == t->end() || !(t = it->second.as_table())) return nullptr;
    }
    auto it = t->find(path.back());
    return it == t->end() ? nullptr : &it->second;
}

// Puts an unknown key back where it was. When its parent no longer exists (the user
// deleted that server or project), the key goes with it.
void restore(Table& doc, const UnknownKey& key) {
    if (key.path.empty()) return;
    Table* t = &doc;
    for (std::size_t i = 0; i + 1 < key.path.size(); ++i) {
        auto it = t->find(key.path[i]);
        if (it == t->end() || !(t = it->second.as_table())) return;
    }
    t->try_emplace(key.path.back(), key.value);
}

} // namespace

Result<toml::Table> parse(std::string_view text) {
    auto doc = toml::parse(text);
    if (!doc) return std::unexpected(ConfigError{.kind = ConfigError::Kind::Parse, .message = std::move(doc.error())});
    return std::move(*doc);
}

Result<std::uint32_t> version_of(const toml::Table& doc) {
    auto it = doc.find("version");
    if (it == doc.end()) return std::unexpected(ConfigError{.kind = ConfigError::Kind::MissingVersion});
    const auto* v = it->second.as_integer();
    if (!v || *v < 0 || *v > std::numeric_limits<std::uint32_t>::max())
        return std::unexpected(ConfigError::invalid(
            "version", "must be a non-negative integer, found " + toml::write_value(it->second)));
    return static_cast<std::uint32_t>(*v);
}

Result<Config> decode(toml::Table doc) {
    doc.erase("version");
    Decoder decoder;
    Config config;
    try {
        decoder.fields(doc, {}, config);
    } catch (DecodeError& e) {
        return std::unexpected(ConfigError::invalid(join(e.path), std::move(e.message)));
    }
    for (auto& path : decoder.ignored)
        if (const Value* v = lookup(doc, path)) config.unknown.push_back(UnknownKey{std::move(path), *v});
    LOA_SETTINGS_OK(config.validate());
    return config;
}

Result<std::string> encode(const Config& config) {
    Table doc = std::get<Table>(Encoder::put(config).data);
    doc.insert_or_assign("version", Value(std::int64_t{CURRENT_VERSION}));
    for (const auto& key : config.unknown) restore(doc, key);
    return toml::write(doc);
}

} // namespace loa::settings::app
