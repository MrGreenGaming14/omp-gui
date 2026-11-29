#include "loa/mcp/import.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <iterator>
#include <sstream>
#include <system_error>

#include "loa/runtime/json.hpp"
#include "loa/settings/app/toml.hpp"

namespace loa::mcp::import {

namespace json = loa::runtime::json;
namespace toml = loa::settings::app::toml;

namespace {

using Spec = std::expected<ServerSpec, std::string>;
using Map = std::map<std::string, std::string>;

// One entry, as a JSON object (TOML tables converted the way serde_json does); absent and null are both none.
struct Entry {
    const json::Value& object;

    const json::Value* get(std::string_view key) const {
        const auto* value = object.find(key);
        return value && !value->is_null() ? value : nullptr;
    }
    std::string err(std::string_view key, std::string_view what) const { return "`" + std::string(key) + "` " + std::string(what); }

    std::expected<std::optional<std::string>, std::string> str(std::string_view key) const {
        const auto* value = get(key);
        if (!value) return std::nullopt;
        if (const auto* text = value->as_string()) return *text;
        return std::unexpected(err(key, "isn't a string"));
    }
    std::expected<std::vector<std::string>, std::string> strings(std::string_view key) const {
        std::vector<std::string> out;
        const auto* value = get(key);
        if (!value) return out;
        if (!value->as_array()) return std::unexpected(err(key, "isn't a list"));
        for (const auto& item : *value->as_array()) {
            if (!item.as_string()) return std::unexpected(err(key, "holds a non string"));
            out.push_back(*item.as_string());
        }
        return out;
    }
    // Numbers and booleans are written as text.
    std::expected<Map, std::string> map(std::string_view key) const {
        Map out;
        const auto* value = get(key);
        if (!value) return out;
        if (!value->as_object()) return std::unexpected(err(key, "isn't a map"));
        for (const auto& [name, item] : *value->as_object()) {
            if (const auto* text = item.as_string()) out.insert_or_assign(name, *text);
            else if (item.is_number() || item.is_bool()) out.insert_or_assign(name, json::dump(item));
            else return std::unexpected(err(std::string(key) + "." + name, "isn't a string"));
        }
        return out;
    }
    std::optional<bool> flag(std::string_view key) const {
        const auto* value = get(key);
        return value && value->as_bool() ? std::optional(*value->as_bool()) : std::nullopt;
    }
};

#define LOA_TRY(var, expr)                                                      \
    auto var##_result = (expr);                                                 \
    if (!var##_result) return std::unexpected(std::move(var##_result.error())); \
    auto var = std::move(*var##_result)

// One entry in any dialect: Claude/Cursor `type`/`headers`/`disabled`, Codex `http_headers`/`bearer_token`/`enabled`.
Spec entry_spec(std::string_view name, const Entry& entry) {
    LOA_TRY(kind, entry.str("type"));
    const bool http = kind && (*kind == "http" || *kind == "streamable-http" || *kind == "streamableHttp");
    if (kind && *kind == "sse") return std::unexpected(std::string("SSE servers aren't supported, only streamable HTTP"));
    if (kind && *kind != "stdio" && !http) return std::unexpected("transport `" + *kind + "` isn't supported");
    if (entry.get("envFile")) return std::unexpected(std::string("`envFile` isn't supported"));
    LOA_TRY(token_var, entry.str("bearer_token_env_var"));
    if (token_var) return std::unexpected("the bearer token comes from the environment variable `" + *token_var + "`, which isn't supported");
    LOA_TRY(env_headers, entry.map("env_http_headers"));
    if (!env_headers.empty())
        return std::unexpected(std::string("headers taken from environment variables (`env_http_headers`) aren't supported"));
    LOA_TRY(command, entry.str("command"));
    LOA_TRY(url, entry.str("url"));
    Transport transport;
    if (command && !http) {
        LOA_TRY(cwd, entry.str("cwd"));
        LOA_TRY(args, entry.strings("args"));
        LOA_TRY(env, entry.map("env"));
        transport = StdioSpec{std::move(*command), std::move(args), std::move(env), cwd ? std::optional<Path>(*cwd) : std::nullopt};
    } else if (url) {
        LOA_TRY(headers, entry.map("headers"));
        LOA_TRY(http_headers, entry.map("http_headers"));
        for (auto& [k, v] : http_headers) headers.insert_or_assign(k, std::move(v));
        LOA_TRY(token, entry.str("bearer_token"));
        if (token) headers.insert_or_assign("Authorization", "Bearer " + *token);
        transport = HttpSpec{std::move(*url), std::move(headers)};
    } else {
        return std::unexpected(std::string("the entry needs a `command` or a `url`"));
    }
    ServerSpec spec{std::string(name), entry.flag("enabled").value_or(true) && !entry.flag("disabled").value_or(false), std::move(transport)};
    if (auto ok = spec.validate(); !ok) return std::unexpected(ok.error().to_string());
    return spec;
}

#undef LOA_TRY

// `serde_json::to_value` of a TOML value.
json::Value to_json(const toml::Value& value) {
    return std::visit(
        [](const auto& v) -> json::Value {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, toml::Datetime>) {
                return json::Object{{"$__toml_private_datetime", v.text}};
            } else if constexpr (std::is_same_v<T, toml::Array>) {
                json::Array out;
                for (const auto& item : v) out.push_back(to_json(item));
                return out;
            } else if constexpr (std::is_same_v<T, toml::Table>) {
                json::Object out;
                for (const auto& [k, item] : v) out.emplace_back(k, to_json(item));
                return out;
            } else {
                return json::Value(v);
            }
        },
        value.data);
}

// The `(name, spec)` pairs of a file's text.
std::expected<std::vector<std::pair<std::string, Spec>>, std::string> entries(const ImportSource& source, std::string_view text) {
    std::vector<std::pair<std::string, Spec>> out;
    if (source.app == App::Codex) {
        auto root = toml::parse(text);
        if (!root) return std::unexpected(root.error());
        auto it = root->find("mcp_servers");
        if (it == root->end() || !it->second.as_table()) return out;
        for (const auto& [name, value] : *it->second.as_table()) {
            if (!value.as_table()) out.emplace_back(name, std::unexpected(std::string("the entry isn't a table")));
            else out.emplace_back(name, entry_spec(name, Entry{to_json(value)}));
        }
        return out;
    }
    auto root = json::parse(text);
    if (!root) return std::unexpected(root.error().message());
    std::vector<const json::Value*> scopes{&*root};
    if (const auto* projects = source.project ? root->find("projects") : nullptr)
        if (const auto* local = projects->find(source.project->string())) scopes.push_back(local);
    for (const auto* scope : scopes) {
        const auto* servers = scope->find("mcpServers");
        if (!servers || !servers->as_object()) continue;
        const auto first = out.size();
        for (const auto& [name, entry] : *servers->as_object()) {
            if (!entry.is_object()) out.emplace_back(name, std::unexpected(std::string("the entry isn't an object")));
            else out.emplace_back(name, entry_spec(name, Entry{entry}));
        }
        std::ranges::stable_sort(out.begin() + static_cast<std::ptrdiff_t>(first), out.end(), {}, &std::pair<std::string, Spec>::first);
    }
    return out;
}

} // namespace

std::expected<std::vector<Found>, std::string> ImportSource::read() const {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) && !ec) return std::vector<Found>();
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::unexpected("reading " + path.string() + ": " + std::make_error_code(std::errc::io_error).message());
    std::ostringstream text;
    text << in.rdbuf();
    auto found = entries(*this, text.str());
    if (!found) return std::unexpected("parsing " + path.string() + ": " + found.error());
    std::vector<Found> out;
    for (auto& [name, spec] : *found) out.push_back(Found{app, path, std::move(name), std::move(spec)});
    return out;
}

std::vector<ImportSource> defaults(const Path& home, const std::optional<Path>& project) {
    std::vector<ImportSource> files{JsonServers(App::Claude, home / ".claude.json", project)};
    if (project) files.push_back(JsonServers(App::Claude, *project / ".mcp.json"));
    files.push_back(JsonServers(App::Cursor, home / ".cursor/mcp.json"));
    if (project) files.push_back(JsonServers(App::Cursor, *project / ".cursor/mcp.json"));
    files.push_back(CodexToml(home / ".codex/config.toml"));
    return files;
}

std::vector<ServerSpec> ImportReport::imported() const {
    std::vector<ServerSpec> out;
    for (const auto& entry : entries)
        if (const auto* imported = std::get_if<outcome::Imported>(&entry.outcome)) out.push_back(imported->spec);
    return out;
}

ImportReport plan_found(std::span<const ServerSpec> existing, std::vector<Found> found) {
    std::vector<ServerSpec> known(existing.begin(), existing.end());
    ImportReport report;
    for (auto& item : found) {
        Outcome outcome = outcome::Unsupported{item.spec ? std::string() : item.spec.error()};
        if (item.spec) {
            auto& spec = *item.spec;
            auto other = std::ranges::find_if(known, [&](const ServerSpec& o) { return o.same_server(spec) || o.name == spec.name; });
            if (other != known.end()) {
                outcome = outcome::Duplicate{other->name};
            } else {
                known.push_back(spec);
                outcome = outcome::Imported{std::move(spec)};
            }
        }
        report.entries.push_back(ImportEntry{item.app, std::move(item.file), std::move(item.name), std::move(outcome)});
    }
    return report;
}

std::pair<std::vector<Found>, std::vector<FileError>> scan(std::span<const ImportSource> files) {
    std::pair<std::vector<Found>, std::vector<FileError>> out;
    for (const auto& file : files) {
        if (auto entries = file.read()) std::ranges::move(*entries, std::back_inserter(out.first));
        else out.second.push_back(FileError{file.path, std::move(entries.error())});
    }
    return out;
}

} // namespace loa::mcp::import
