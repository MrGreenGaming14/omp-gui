#pragma once

// The app's central config (`config.toml`): typed structs, each with one field table
// (`LOA_FIELDS`) that drives TOML load/save, defaults and unknown-key preservation, plus the
// generic JSON codec other libs reuse for their own field tables. `Store` reads, edits and
// watches the file.

#include <array>
#include <chrono>
#include <limits>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/semver.hpp"

namespace loa::settings {

// ---- field tables ----------------------------------------------------------------------

enum FieldFlag : int {
    Required = 1,    // decoding fails when the key is missing
    OmitDefault = 2, // encoding skips a value equal to its default
};

// `LOA_FIELDS(T) { f("key", s.member[, flags]); ... }` declares `T`'s field table: `each(s, f)`
// calls `f` for every field, on a const or mutable `T`. Declare it in `T`'s namespace.
// A `json::Object` member collects the keys the table does not name.
#define LOA_FIELDS(T)                                                                                                  \
    template <class S, class F>                                                                                        \
        requires std::same_as<std::remove_const_t<S>, T>                                                               \
    constexpr void each(S& s, F&& f)

template <class T>
concept Described = requires(T& t) { each(t, [](std::string_view, auto&, int = 0) {}); };

// An enum with `constexpr std::array<std::string_view, N> names(E)` found by ADL; the
// enumerators are 0..N-1 in order.
template <class E>
concept Named = std::is_enum_v<E> && requires(E e) { names(e); };

template <Named E>
[[nodiscard]] constexpr std::string_view name_of(E e) {
    return names(e)[static_cast<std::size_t>(e)];
}
template <Named E>
[[nodiscard]] constexpr std::optional<E> parse_name(std::string_view s) {
    const auto all = names(E{});
    for (std::size_t i = 0; i < all.size(); ++i)
        if (all[i] == s) return static_cast<E>(i);
    return std::nullopt;
}

namespace json = runtime::json;
using Version = runtime::semver::Version;

namespace detail {
template <class T>
inline constexpr bool is_optional = false;
template <class T>
inline constexpr bool is_optional<std::optional<T>> = true;
template <class T>
inline constexpr bool is_vector = false;
template <class T>
inline constexpr bool is_vector<std::vector<T>> = true;
template <class T>
inline constexpr bool is_map = false;
template <class T>
inline constexpr bool is_map<std::map<std::string, T>> = true;
// `std::optional<D>` / `std::map<std::string, D>` of a described `D`.
template <class T>
inline constexpr bool optional_described = false;
template <class T>
inline constexpr bool map_described = false;
template <class T>
inline constexpr bool optional_described<std::optional<T>> = Described<T>;
template <class T>
inline constexpr bool map_described<std::map<std::string, T>> = Described<T>;

// Thrown inside decoding, turned into `Errc::parse` at the top.
struct Bad {
    std::string msg;
};
[[noreturn]] void bad(std::string_view key, std::string_view what);

template <class T>
json::Value encode(const T& v);
template <class T>
void decode(const json::Value& j, T& out, std::string_view key);
} // namespace detail

// JSON form of any described struct, named enum, `Version`, container or scalar.
// Optional members that are empty are left out.
template <class T>
[[nodiscard]] json::Value to_json(const T& v) {
    return detail::encode(v);
}
// Reads `j` as `T`; missing optional fields keep their default.
template <class T>
[[nodiscard]] Result<T> from_json(const json::Value& j) {
    T out{};
    try {
        detail::decode(j, out, "");
    } catch (detail::Bad& b) {
        return fail(Errc::parse, std::move(b.msg));
    }
    return out;
}

namespace detail {
template <class T>
json::Value encode(const T& v) {
    if constexpr (requires { json_out(v); }) return json_out(v);
    else if constexpr (std::same_as<T, json::Value>) return v;
    else if constexpr (std::same_as<T, bool> || std::same_as<T, std::string> || std::same_as<T, double>) return json::Value(v);
    else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) return json::Value(static_cast<std::int64_t>(v));
    else if constexpr (std::is_integral_v<T>) return json::Value(static_cast<std::uint64_t>(v));
    else if constexpr (std::same_as<T, std::filesystem::path>) return json::Value(v.string());
    else if constexpr (std::same_as<T, Version>) return json::Value(v.to_string());
    else if constexpr (Named<T>) return json::Value(name_of(v));
    else if constexpr (is_optional<T>) return v ? encode(*v) : json::Value();
    else if constexpr (is_map<T>) {
        json::Object o;
        for (const auto& [k, e] : v) o.emplace_back(k, encode(e));
        return o;
    } else if constexpr (Described<T>) {
        json::Object o;
        each(v, [&](std::string_view key, const auto& m, int flags = 0) {
            using M = std::remove_cvref_t<decltype(m)>;
            if constexpr (std::same_as<M, json::Object>) {
                o.insert(o.end(), m.begin(), m.end());
            } else {
                if constexpr (is_optional<M>)
                    if (!m) return;
                if constexpr (std::equality_comparable<M>)
                    if ((flags & OmitDefault) && m == M{}) return;
                o.emplace_back(std::string(key), encode(m));
            }
        });
        return o;
    } else { // vector, set
        json::Array a;
        for (const auto& e : v) a.push_back(encode(e));
        return a;
    }
}

template <class T>
void decode(const json::Value& j, T& out, std::string_view key) {
    if constexpr (requires { json_in(j, out); }) json_in(j, out);
    else if constexpr (std::same_as<T, json::Value>) out = j;
    else if constexpr (std::same_as<T, bool>) {
        if (!j.as_bool()) bad(key, "a boolean");
        out = *j.as_bool();
    } else if constexpr (std::same_as<T, std::string>) {
        if (!j.as_string()) bad(key, "a string");
        out = *j.as_string();
    } else if constexpr (std::same_as<T, double>) {
        if (!j.as_f64() && !j.as_i64()) bad(key, "a number");
        out = j.as_f64() ? *j.as_f64() : static_cast<double>(*j.as_i64());
    }
    else if constexpr (std::is_integral_v<T> && std::is_signed_v<T>) {
        auto n = j.as_i64();
        if (!n || *n < std::numeric_limits<T>::min() || *n > std::numeric_limits<T>::max()) bad(key, "an integer in range");
        out = static_cast<T>(*n);
    } else if constexpr (std::is_integral_v<T>) {
        auto n = j.as_u64();
        if (!n || *n > std::numeric_limits<T>::max()) bad(key, "an unsigned integer in range");
        out = static_cast<T>(*n);
    } else if constexpr (std::same_as<T, std::filesystem::path>) {
        std::string s;
        decode(j, s, key);
        out = s;
    } else if constexpr (std::same_as<T, Version>) {
        auto v = j.as_string() ? Version::parse(*j.as_string()) : fail(Errc::parse, "not a string");
        if (!v) bad(key, "a version");
        out = *v;
    } else if constexpr (Named<T>) {
        auto e = j.as_string() ? parse_name<T>(*j.as_string()) : std::nullopt;
        if (!e) bad(key, "one of the known names");
        out = *e;
    } else if constexpr (is_optional<T>) {
        if (j.is_null()) out.reset();
        else decode(j, out.emplace(), key);
    } else if constexpr (is_map<T>) {
        if (!j.as_object()) bad(key, "an object");
        for (const auto& [k, e] : *j.as_object()) decode(e, out[k], k);
    } else if constexpr (Described<T>) {
        if (!j.as_object()) bad(key, "an object");
        each(out, [&](std::string_view k, auto& m, int flags = 0) {
            using M = std::remove_cvref_t<decltype(m)>;
            if constexpr (std::same_as<M, json::Object>) {
                for (const auto& [name, e] : *j.as_object()) {
                    bool known = false;
                    each(out, [&](std::string_view n, auto&, int = 0) { known = known || n == name; });
                    if (!known) m.emplace_back(name, e);
                }
            } else if (const json::Value* e = j.find(k)) {
                decode(*e, m, k);
            } else if (flags & Required) {
                bad(k, "present");
            }
        });
    } else { // vector, set
        if (!j.as_array()) bad(key, "an array");
        out.clear();
        for (const auto& e : *j.as_array()) {
            typename T::value_type item{};
            decode(e, item, key);
            out.insert(out.end(), std::move(item));
        }
    }
}
} // namespace detail

// ---- the config ------------------------------------------------------------------------

// Schema version this build reads and writes.
inline constexpr std::uint32_t CURRENT_VERSION = 1;
// The p2p port (UDP for QUIC, TCP fallback).
inline constexpr std::uint16_t DEFAULT_PORT = 31415;
inline constexpr std::string_view CONFIG_FILE_NAME = "config.toml";

struct ActiveProject {
    std::string name;
    std::filesystem::path cwd;
    friend bool operator==(const ActiveProject&, const ActiveProject&) = default;
};

// A theme by registry name or file path, plus token overrides. The file holds
// `theme = "<name>"`, or a `[theme]` table with `name` and the overrides.
struct Appearance {
    std::string theme = "system";
    // The override keys as TOML text (`accent = "#ff8800"`); empty when there are none.
    std::string overrides;
    friend bool operator==(const Appearance&, const Appearance&) = default;
};
// The JSON form is the theme name; `decode`/`encode` handle the table form.
inline json::Value json_out(const Appearance& a) { return a.theme; }
inline void json_in(const json::Value& j, Appearance& a) {
    if (j.as_string()) a.theme = *j.as_string();
}

// Headless Chrome's own screencast, or headed Chrome on an Xvfb display captured raw.
enum class BrowserCapture : std::uint8_t { Screencast, VirtualDisplay };
constexpr std::array<std::string_view, 2> names(BrowserCapture) { return {"screencast", "virtual-display"}; }

struct SurfaceSettings {
    bool video = true;
    BrowserCapture browser_capture = BrowserCapture::Screencast;
    friend bool operator==(const SurfaceSettings&, const SurfaceSettings&) = default;
};

// The harness new sessions use, executable overrides by harness name, omp's approval mode.
struct HarnessSettings {
    std::string default_ = "omp"; // `default` in the file
    std::map<std::string, std::filesystem::path> executables;
    std::optional<std::string> approval_mode;
    friend bool operator==(const HarnessSettings&, const HarnessSettings&) = default;
};

// How peers are found without typing their key: mDNS and Tailscale MagicDNS.
struct Discovery {
    bool mdns = true;
    bool tailscale = true;
    friend bool operator==(const Discovery&, const Discovery&) = default;
};

struct NetworkSettings {
    std::uint16_t port = DEFAULT_PORT;
    // Relay used without a direct path: "default", "off" or an http(s) URL.
    std::string relay = "default";
    Discovery discovery;
    friend bool operator==(const NetworkSettings&, const NetworkSettings&) = default;
};

// Update checks; `pins` holds a version per component, `trusted_keys` hex ed25519 release keys.
struct UpdaterSettings {
    std::uint64_t check_interval_secs = 6 * 60 * 60;
    std::map<std::string, std::string> pins;
    std::optional<std::string> github_token;
    std::vector<std::string> trusted_keys;
    friend bool operator==(const UpdaterSettings&, const UpdaterSettings&) = default;
};

// What to answer when a decision has waited `timeout_secs`; `reason` is recorded with it.
struct DecisionDefault {
    std::uint64_t timeout_secs = 0;
    std::string answer;
    std::optional<std::string> reason;
    friend bool operator==(const DecisionDefault&, const DecisionDefault&) = default;
};

// Default answers for decisions nobody answers in time; a kind without one waits forever.
struct UnattendedSettings {
    std::optional<DecisionDefault> approval, question, plan, form;
    friend bool operator==(const UnattendedSettings&, const UnattendedSettings&) = default;
};

// A registered MCP server: `command` (stdio, with `args`/`env`) or `url` (HTTP, with
// `headers`). A disabled one stays registered but isn't started.
struct McpServer {
    bool enabled = true;
    std::optional<std::string> command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    std::optional<std::string> url;
    std::map<std::string, std::string> headers;
    friend bool operator==(const McpServer&, const McpServer&) = default;
};

// An SSH host and what the agent may do there; the remote library enforces the limits.
struct RemoteHost {
    std::string host;
    std::optional<std::string> user;
    std::optional<std::uint16_t> port;
    std::optional<std::string> proxy_jump;
    std::vector<std::string> allowed_paths;
    bool read_only = true;
    bool commands = false;
    bool auto_approve = false;
    friend bool operator==(const RemoteHost&, const RemoteHost&) = default;
};

// Settings shared by every session of one project.
struct ProjectSettings {
    std::string instructions;
    std::vector<std::filesystem::path> pinned_files;
    std::string digest_role = "smol";
    std::uint32_t token_budget = 8000;
    std::set<std::string> disabled_tools;
    std::map<std::string, std::set<std::string>> disabled_mcp_tools; // by MCP server name

    [[nodiscard]] bool mcp_tool_enabled(std::string_view server, std::string_view tool) const;
    friend bool operator==(const ProjectSettings&, const ProjectSettings&) = default;
};

struct Config {
    Appearance appearance; // `theme` in the file
    std::set<std::string> pinned;          // session ids pinned in the sidebar
    std::set<std::string> pinned_projects;
    std::optional<ActiveProject> active_project;
    bool project_tabs = false;
    HarnessSettings harness;
    NetworkSettings network;
    UpdaterSettings updater;
    UnattendedSettings unattended;
    SurfaceSettings surfaces;
    std::map<std::string, McpServer> mcp_servers;
    std::map<std::string, RemoteHost> remote_hosts;
    std::map<std::string, ProjectSettings> projects; // by project id
    // Keys this build does not know, as TOML text, written back on save.
    std::string unknown;

    [[nodiscard]] ProjectSettings project(std::string_view id) const;
    // The first broken rule, as `Errc::invalid_argument` "key: reason".
    [[nodiscard]] Result<> validate() const;
    friend bool operator==(const Config&, const Config&) = default;
};

LOA_FIELDS(ActiveProject) {
    f("name", s.name, Required);
    f("cwd", s.cwd, Required);
}
LOA_FIELDS(SurfaceSettings) {
    f("video", s.video);
    f("browser_capture", s.browser_capture);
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
LOA_FIELDS(McpServer) {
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

// Config text -> validated `Config` (`parse`, `unsupported` for another schema version).
[[nodiscard]] Result<Config> decode(std::string_view text);
// `Config` -> TOML text with `version` and the unknown keys.
[[nodiscard]] Result<std::string> encode(const Config& config);
// Any TOML text as JSON (tables -> objects, dates and times -> text).
[[nodiscard]] Result<json::Value> parse_toml_json(std::string_view text);

// Reads, edits and watches one config file. Copies share the read cache and the watcher.
class Store {
  public:
    explicit Store(std::filesystem::path path);
    [[nodiscard]] static Store in_dir(const std::filesystem::path& config_dir) { return Store(config_dir / CONFIG_FILE_NAME); }

    [[nodiscard]] const std::filesystem::path& path() const noexcept;
    // The file, or the defaults when it doesn't exist. Unchanged files come from memory.
    [[nodiscard]] Result<Config> load() const;
    // Validates `config` and replaces the file atomically.
    [[nodiscard]] Result<> save(const Config& config) const;

    // Loads, lets `change` edit, saves when anything changed.
    template <typename F>
    auto edit(F&& change) const -> Result<std::invoke_result_t<F, Config&>> {
        using R = std::invoke_result_t<F, Config&>;
        auto config = load();
        if (!config) return std::unexpected(std::move(config.error()));
        const Config before = *config;
        auto finish = [&]() -> Result<> { return *config == before ? Result<>{} : save(*config); };
        if constexpr (std::is_void_v<R>) {
            std::forward<F>(change)(*config);
            return finish();
        } else {
            R out = std::forward<F>(change)(*config);
            if (auto saved = finish(); !saved) return std::unexpected(std::move(saved.error()));
            return out;
        }
    }

    // Calls `on_change` (on a watcher thread) with the reloaded config whenever the file's
    // modification time or size changes, whoever wrote it. Replaces an earlier watch.
    void watch(std::function<void(const Config&)> on_change, std::chrono::milliseconds every = std::chrono::milliseconds(500));

  private:
    struct State;
    explicit Store(std::shared_ptr<State> state) : state_(std::move(state)) {}
    std::shared_ptr<State> state_;
};

} // namespace loa::settings
