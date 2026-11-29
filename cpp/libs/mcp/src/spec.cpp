// Server specs, protocol values, imports from other apps, and the central config forms.

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <iterator>
#include <sstream>

#include "loa/mcp/mcp.hpp"
#include "loa/mcp/server.hpp"
#include <toml++/toml.hpp>

namespace loa::mcp {

namespace json = runtime::json;
using Map = std::map<std::string, std::string>;

namespace {

bool any_of(std::string_view set, unsigned char c) { return set.find(static_cast<char>(c)) != std::string_view::npos; }

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string_view::npos) return {};
    return std::string(s.substr(first, s.find_last_not_of(" \t\r\n\f\v") - first + 1));
}

const std::string* str(const Json* object, std::string_view key) {
    const auto* value = object ? object->find(key) : nullptr;
    return value ? value->as_string() : nullptr;
}

std::optional<std::string> opt(const Json& object, std::string_view key) {
    const auto* text = str(&object, key);
    return text ? std::optional(*text) : std::nullopt;
}

Result<std::string> required(const Json& object, std::string_view key, std::string_view what) {
    if (!object.is_object()) return fail(Errc::parse, std::string(what) + " isn't an object");
    if (const auto* text = str(&object, key)) return *text;
    return fail(Errc::parse, std::string(what) + ": missing or invalid `" + std::string(key) + "`");
}

// POSIX shell words: `'…'`, `"…"` (backslash escapes `$`, backquote, `"`, `\`), backslash escapes
// outside quotes, `#` comments at word starts. None on an unclosed quote or a trailing backslash.
std::optional<std::vector<std::string>> shell_split(std::string_view in) {
    std::vector<std::string> words;
    std::size_t i = 0;
    const auto n = in.size();
    auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\n'; };
    while (i < n) {
        while (i < n && blank(in[i])) ++i;
        if (i >= n) break;
        if (in[i] == '#') {
            while (i < n && in[i] != '\n') ++i;
            continue;
        }
        std::string word;
        while (i < n && !blank(in[i])) {
            const char c = in[i++];
            if (c == '\\') {
                if (i >= n) return std::nullopt;
                if (in[i] != '\n') word.push_back(in[i]);
                ++i;
            } else if (c == '\'') {
                const auto end = in.find('\'', i);
                if (end == std::string_view::npos) return std::nullopt;
                word.append(in.substr(i, end - i));
                i = end + 1;
            } else if (c == '"') {
                for (;;) {
                    if (i >= n) return std::nullopt;
                    const char q = in[i++];
                    if (q == '"') break;
                    if (q != '\\') {
                        word.push_back(q);
                        continue;
                    }
                    if (i >= n) return std::nullopt;
                    const char e = in[i++];
                    if (e == '$' || e == '`' || e == '"' || e == '\\') word.push_back(e);
                    else if (e != '\n') word.append({'\\', e});
                }
            } else {
                word.push_back(c);
            }
        }
        words.push_back(std::move(word));
    }
    return words;
}

// The word as is when it needs no quoting, else single quoted; none with a NUL byte.
std::optional<std::string> quote(std::string_view word) {
    if (word.find('\0') != std::string_view::npos) return std::nullopt;
    if (word.empty()) return "''";
    if (std::ranges::all_of(word, [](unsigned char c) { return std::isalnum(c) || any_of("+-./:@]_,=%^", c); })) return std::string(word);
    std::string out = "'";
    for (char c : word) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

bool header_name(std::string_view name) {
    return !name.empty() && std::ranges::all_of(name, [](unsigned char c) { return std::isalnum(c) || any_of("!#$%&'*+-.^_`|~", c); });
}

bool header_value(std::string_view value) {
    return std::ranges::all_of(value, [](unsigned char c) { return c == '\t' || (c >= 32 && c != 127); });
}

struct ParsedUrl {
    std::string scheme, host, normalized;
};

Result<ParsedUrl> parse_url(std::string_view text) {
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), &curl_url_cleanup);
    if (const auto rc = curl_url_set(url.get(), CURLUPART_URL, std::string(text).c_str(), CURLU_NON_SUPPORT_SCHEME); rc != CURLUE_OK)
        return fail(Errc::invalid_argument, curl_url_strerror(rc));
    auto part = [&](CURLUPart which, unsigned flags = 0) {
        char* out = nullptr;
        if (curl_url_get(url.get(), which, &out, flags) != CURLUE_OK || !out) return std::string();
        std::string s(out);
        curl_free(out);
        return s;
    };
    ParsedUrl parsed{part(CURLUPART_SCHEME), part(CURLUPART_HOST), {}};
    if (!parsed.host.empty()) curl_url_set(url.get(), CURLUPART_HOST, lower(parsed.host).c_str(), 0);
    parsed.normalized = part(CURLUPART_URL, CURLU_NO_DEFAULT_PORT);
    return parsed;
}

} // namespace

// ---- specs ----

Result<> validate_name(std::string_view name) {
    if (!name.empty() && std::ranges::all_of(name, [](unsigned char c) { return (c < 128 && std::isalnum(c)) || any_of("-_.", c); }))
        return {};
    return fail(Errc::invalid_argument, "`" + std::string(name) + "` isn't a valid server name: use letters, digits, `-`, `_` or `.`");
}

bool same_url(std::string_view a, std::string_view b) {
    auto pa = parse_url(a), pb = parse_url(b);
    return pa && pb ? pa->normalized == pb->normalized : a == b;
}

Result<StdioSpec> StdioSpec::parse(std::string_view line) {
    auto words = shell_split(line);
    if (!words) return fail(Errc::parse, "the command line has an unclosed quote");
    StdioSpec spec;
    auto word = words->begin();
    for (; word != words->end(); ++word) {
        const auto eq = word->find('='); // `NAME=value` with a shell variable name
        if (eq == std::string::npos || eq == 0 || std::isdigit(static_cast<unsigned char>((*word)[0])) ||
            !std::ranges::all_of(word->substr(0, eq), [](unsigned char c) { return (c < 128 && std::isalnum(c)) || c == '_'; }))
            break;
        spec.env.insert_or_assign(word->substr(0, eq), word->substr(eq + 1));
    }
    if (word == words->end()) return fail(Errc::invalid_argument, "the command line is empty");
    spec.command = std::move(*word++);
    spec.args.assign(std::make_move_iterator(word), std::make_move_iterator(words->end()));
    return spec;
}

std::optional<std::string> StdioSpec::command_line() const {
    std::string line;
    for (const auto& [name, value] : env) {
        auto quoted = quote(value);
        if (!quoted) return std::nullopt;
        line += name + "=" + *quoted + " ";
    }
    auto command_word = quote(command);
    if (!command_word) return std::nullopt;
    line += *command_word;
    for (const auto& arg : args) {
        auto quoted = quote(arg);
        if (!quoted) return std::nullopt;
        line += " " + *quoted;
    }
    return line;
}

Result<HttpSpec> HttpSpec::make(std::string_view url, Map headers) {
    HttpSpec spec{trim(url), std::move(headers)};
    return spec.validate().transform([&] { return std::move(spec); });
}

Result<> HttpSpec::validate() const {
    auto bad = [&](const std::string& why) { return fail(Errc::invalid_argument, "`" + url + "` isn't a usable MCP url: " + why); };
    auto parsed = parse_url(url);
    if (!parsed) return bad(parsed.error().msg);
    if (parsed->scheme != "http" && parsed->scheme != "https") return bad("the scheme must be http or https");
    if (parsed->host.empty()) return bad("there is no host");
    static constexpr std::array<std::string_view, 4> reserved = {"accept", "mcp-session-id", "last-event-id", "mcp-protocol-version"};
    for (const auto& [name, value] : headers) {
        if (std::ranges::find(reserved, lower(name)) != reserved.end())
            return fail(Errc::invalid_argument, "the `" + name + "` header is set by the MCP client and can't be overridden");
        if (!header_name(name) || !header_value(value)) return fail(Errc::invalid_argument, "`" + name + "` isn't a valid HTTP header");
    }
    return {};
}

Result<std::pair<std::string, std::string>> parse_header(std::string_view line) {
    const auto colon = line.find(':');
    auto name = trim(line.substr(0, colon));
    auto value = colon == std::string_view::npos ? std::string() : trim(line.substr(colon + 1));
    if (colon == std::string_view::npos || !header_name(name) || !header_value(value))
        return fail(Errc::invalid_argument, "`" + std::string(line) + "` isn't a valid HTTP header");
    return std::pair{std::move(name), std::move(value)};
}

Result<ServerSpec> ServerSpec::make(std::string name, Transport transport) {
    ServerSpec spec{std::move(name), true, std::move(transport)};
    return spec.validate().transform([&] { return std::move(spec); });
}

Result<> ServerSpec::validate() const {
    if (auto ok = validate_name(name); !ok) return ok;
    if (const auto* stdio = std::get_if<StdioSpec>(&transport))
        return trim(stdio->command).empty() ? fail(Errc::invalid_argument, "the command line is empty") : Result<>();
    return std::get<HttpSpec>(transport).validate();
}

bool ServerSpec::same_server(const ServerSpec& other) const {
    const auto *a = std::get_if<StdioSpec>(&transport), *b = std::get_if<StdioSpec>(&other.transport);
    if (a && b) return a->command == b->command && a->args == b->args && a->cwd == b->cwd;
    const auto *ha = std::get_if<HttpSpec>(&transport), *hb = std::get_if<HttpSpec>(&other.transport);
    return ha && hb && same_url(ha->url, hb->url);
}

settings::McpServer ServerSpec::to_config() const {
    if (const auto* stdio = std::get_if<StdioSpec>(&transport)) return {.enabled = enabled, .command = stdio->command, .args = stdio->args, .env = stdio->env};
    const auto& http = std::get<HttpSpec>(transport);
    return {.enabled = enabled, .url = http.url, .headers = http.headers};
}

contracts::McpServerSpec ServerSpec::session_spec() const {
    if (const auto* stdio = std::get_if<StdioSpec>(&transport)) return {name, contracts::McpStdio{stdio->command, stdio->args, stdio->env}};
    const auto& http = std::get<HttpSpec>(transport);
    return {name, contracts::McpHttp{http.url, http.headers}};
}

ServerSpec ServerSpec::from_config(std::string_view name, const settings::McpServer& server) {
    if (server.command) return {std::string(name), server.enabled, StdioSpec{*server.command, server.args, server.env, {}}};
    return {std::string(name), server.enabled, HttpSpec{server.url.value_or(""), server.headers}};
}

ToolFilter project_filter(settings::ProjectSettings settings) {
    return [settings = std::move(settings)](std::string_view server, std::string_view tool) { return settings.mcp_tool_enabled(server, tool); };
}

std::string harness_tool_name(std::string_view server, std::string_view tool) { return "mcp__" + std::string(server) + "__" + std::string(tool); }

std::vector<std::string> session_disabled_tools(const settings::ProjectSettings& settings) {
    std::vector<std::string> out(settings.disabled_tools.begin(), settings.disabled_tools.end());
    for (const auto& [server, tools] : settings.disabled_mcp_tools)
        for (const auto& tool : tools) out.push_back(harness_tool_name(server, tool));
    return out;
}

std::string host_tool_name(std::string_view server, std::string_view tool) {
    std::string out;
    for (const char c : std::string(server) + "__" + std::string(tool)) {
        const auto u = static_cast<unsigned char>(c);
        if ((u & 0xC0) == 0x80) continue; // one `_` per non-ASCII character
        out.push_back((u < 128 && (std::isalnum(u) || c == '_' || c == '-')) ? c : '_');
    }
    return out;
}

std::optional<contracts::surface::SurfaceUri> surface_uri(const model::Resource& resource) {
    auto uri = contracts::surface::SurfaceUri::parse(resource.uri);
    return uri ? std::optional(std::move(*uri)) : std::nullopt;
}

// ---- protocol values ----

namespace model {

Result<Tool> Tool::from_json(const Json& value) {
    auto name = required(value, "name", "a tool");
    if (!name) return std::unexpected(name.error());
    Tool tool{std::move(*name), opt(value, "title"), opt(value, "description"), {}, value};
    if (const auto* schema = value.find("inputSchema"); schema && schema->as_object()) tool.input_schema = *schema->as_object();
    return tool;
}

Result<Resource> Resource::from_json(const Json& value) {
    auto uri = required(value, "uri", "a resource");
    auto name = uri ? required(value, "name", "a resource") : uri;
    if (!name) return std::unexpected(name.error());
    return Resource{std::move(*uri), std::move(*name), opt(value, "description"), opt(value, "mimeType"), value};
}

Result<ResourceContents> ResourceContents::from_json(const Json& value) {
    auto uri = required(value, "uri", "resource contents");
    if (!uri) return std::unexpected(uri.error());
    if (auto text = opt(value, "text")) return ResourceContents{std::move(*uri), opt(value, "mimeType"), std::move(*text), false};
    if (auto blob = opt(value, "blob")) return ResourceContents{std::move(*uri), opt(value, "mimeType"), std::move(*blob), true};
    return fail(Errc::parse, "resource contents have neither `text` nor `blob`");
}

Result<CallToolResult> CallToolResult::from_json(const Json& value) {
    if (!value.is_object()) return fail(Errc::parse, "a tool result isn't an object");
    CallToolResult result;
    if (const auto* content = value.find("content"); content && content->as_array()) result.content = *content->as_array();
    if (const auto* structured = value.find("structuredContent"); structured && !structured->is_null()) result.structured_content = *structured;
    if (const auto* error = value.find("isError"); error && error->as_bool()) result.is_error = *error->as_bool();
    return result;
}

contracts::ToolOutput CallToolResult::to_output() const {
    contracts::ToolOutput output;
    auto text = [&](std::string s) { output.blocks.emplace_back(contracts::TextBlock{std::move(s)}); };
    auto field = [](const Json* object, std::string_view key) {
        const auto* s = str(object, key);
        return s ? *s : std::string();
    };
    for (const auto& block : content) {
        const auto kind = field(&block, "type");
        const auto* resource = block.find("resource");
        if (kind == "text") text(field(&block, "text"));
        else if (kind == "image") {
            if (auto decoded = image(field(&block, "data"), field(&block, "mimeType"))) output.blocks.push_back(std::move(*decoded));
            else text("[undecodable " + field(&block, "mimeType") + " image]");
        } else if (kind == "resource") {
            if (str(resource, "text")) text(*str(resource, "text"));
            else text(resource && resource->find("blob") ? "[binary resource " + field(resource, "uri") + "]" : "[resource]");
        } else if (kind == "resource_link") text("[resource " + field(&block, "uri") + "]");
        else if (kind == "audio") text("[" + field(&block, "mimeType") + " audio]");
        else text("[unsupported content]");
    }
    if (output.blocks.empty() && structured_content) text(json::dump(*structured_content));
    output.is_error = is_error;
    return output;
}

} // namespace model

std::optional<std::string> base64_decode(std::string_view text) {
    // Strict standard alphabet, four-character groups, canonical padding.
    static constexpr std::string_view ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (text.size() % 4 != 0) return std::nullopt;
    std::string out;
    out.reserve(text.size() / 4 * 3);
    for (std::size_t i = 0; i < text.size(); i += 4) {
        const bool pad2 = text[i + 2] == '=', pad3 = text[i + 3] == '=';
        if ((pad2 && !pad3) || ((pad2 || pad3) && i + 4 != text.size())) return std::nullopt;
        std::uint32_t group = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            const auto pos = (k == 2 && pad2) || (k == 3 && pad3) ? 0 : ALPHABET.find(text[i + k]);
            if (pos == std::string_view::npos) return std::nullopt;
            group = group << 6 | static_cast<std::uint32_t>(pos);
        }
        if ((pad2 && (group & 0xffff)) || (pad3 && (group & 0xff))) return std::nullopt;
        out.push_back(static_cast<char>(group >> 16));
        if (!pad2) out.push_back(static_cast<char>(group >> 8 & 0xff));
        if (!pad3) out.push_back(static_cast<char>(group & 0xff));
    }
    return out;
}

std::optional<contracts::OutputBlock> image(std::string_view data, std::string_view mime) {
    auto bytes = base64_decode(data);
    if (!bytes) return std::nullopt;
    const auto* begin = reinterpret_cast<const std::byte*>(bytes->data());
    return contracts::ImageBlock{std::string(mime), std::vector<std::byte>(begin, begin + bytes->size())};
}

// ---- imports ----

namespace import {

namespace {

using Spec = std::expected<ServerSpec, std::string>;

const Json* get(const Json& entry, std::string_view key) {
    const auto* value = entry.find(key);
    return value && !value->is_null() ? value : nullptr;
}

// A string field; `bad` set when present with another type.
std::optional<std::string> text(const Json& entry, std::string_view key, std::string& bad) {
    const auto* value = get(entry, key);
    if (value && !value->as_string()) bad = "`" + std::string(key) + "` isn't a string";
    return value && value->as_string() ? std::optional(*value->as_string()) : std::nullopt;
}

std::vector<std::string> strings(const Json& entry, std::string_view key, std::string& bad) {
    std::vector<std::string> out;
    const auto* value = get(entry, key);
    if (value && !value->as_array()) bad = "`" + std::string(key) + "` isn't a list";
    for (const auto& item : value && value->as_array() ? *value->as_array() : json::Array{}) {
        if (item.as_string()) out.push_back(*item.as_string());
        else bad = "`" + std::string(key) + "` holds a non string";
    }
    return out;
}

// Numbers and booleans are written as text.
Map map(const Json& entry, std::string_view key, std::string& bad) {
    Map out;
    const auto* value = get(entry, key);
    if (value && !value->as_object()) bad = "`" + std::string(key) + "` isn't a map";
    for (const auto& [name, item] : value && value->as_object() ? *value->as_object() : json::Object{}) {
        if (item.as_string()) out.insert_or_assign(name, *item.as_string());
        else if (item.is_number() || item.is_bool()) out.insert_or_assign(name, json::dump(item));
        else bad = "`" + std::string(key) + "." + name + "` isn't a string";
    }
    return out;
}

// One entry in any dialect: Claude/Cursor `type`/`headers`/`disabled`, Codex `http_headers`/`bearer_token`/`enabled`.
Spec entry_spec(std::string_view name, const Json& entry) {
    if (!entry.is_object()) return std::unexpected(std::string("the entry isn't an object"));
    std::string bad;
    const auto kind = text(entry, "type", bad);
    const bool http = kind && (*kind == "http" || *kind == "streamable-http" || *kind == "streamableHttp");
    if (kind == "sse") return std::unexpected(std::string("SSE servers aren't supported, only streamable HTTP"));
    if (kind && *kind != "stdio" && !http) return std::unexpected("transport `" + *kind + "` isn't supported");
    if (get(entry, "envFile")) return std::unexpected(std::string("`envFile` isn't supported"));
    if (auto var = text(entry, "bearer_token_env_var", bad))
        return std::unexpected("the bearer token comes from the environment variable `" + *var + "`, which isn't supported");
    if (!map(entry, "env_http_headers", bad).empty())
        return std::unexpected(std::string("headers taken from environment variables (`env_http_headers`) aren't supported"));
    auto command = text(entry, "command", bad);
    auto url = text(entry, "url", bad);
    Transport transport;
    if (command && !http) {
        auto cwd = text(entry, "cwd", bad);
        transport = StdioSpec{std::move(*command), strings(entry, "args", bad), map(entry, "env", bad),
                              cwd ? std::optional<std::filesystem::path>(*cwd) : std::nullopt};
    } else if (url) {
        auto headers = map(entry, "headers", bad);
        for (auto& [k, v] : map(entry, "http_headers", bad)) headers.insert_or_assign(k, std::move(v));
        if (auto token = text(entry, "bearer_token", bad)) headers.insert_or_assign("Authorization", "Bearer " + *token);
        transport = HttpSpec{std::move(*url), std::move(headers)};
    } else if (bad.empty()) {
        return std::unexpected(std::string("the entry needs a `command` or a `url`"));
    }
    if (!bad.empty()) return std::unexpected(bad);
    const auto flag = [&](std::string_view key) { return get(entry, key) && get(entry, key)->as_bool() ? *get(entry, key)->as_bool() : std::optional<bool>(); };
    ServerSpec spec{std::string(name), flag("enabled").value_or(true) && !flag("disabled").value_or(false), std::move(transport)};
    if (auto ok = spec.validate(); !ok) return std::unexpected(ok.error().msg);
    return spec;
}

Json to_json(const toml::node& n) {
    if (const auto* t = n.as_table()) {
        json::Object out;
        for (const auto& [k, item] : *t) out.emplace_back(std::string(k.str()), to_json(item));
        return out;
    }
    if (const auto* a = n.as_array()) {
        json::Array out;
        for (const auto& item : *a) out.push_back(to_json(item));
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

// The `mcpServers`-style tables of a file's text, outermost first.
Result<std::vector<Json>> server_tables(const Source& source, std::string_view text) {
    if (source.app == App::Codex) {
        auto root = parse_toml(text);
        if (!root) return std::unexpected(root.error());
        const auto* servers = root->get("mcp_servers");
        if (!servers) return std::vector<Json>{};
        return std::vector<Json>{to_json(*servers)};
    }
    auto root = json::parse(text);
    if (!root) return std::unexpected(root.error());
    std::vector<Json> out;
    if (const auto* servers = root->find("mcpServers")) out.push_back(*servers);
    if (const auto* projects = source.project ? root->find("projects") : nullptr)
        if (const auto* local = projects->find(source.project->string()); local && local->find("mcpServers"))
            out.push_back(*local->find("mcpServers"));
    return out;
}

} // namespace

Result<std::vector<Found>> Source::read() const {
    std::ifstream in(path, std::ios::binary);
    std::error_code ec;
    if (!in) {
        if (!std::filesystem::exists(path, ec) && !ec) return std::vector<Found>();
        return fail(Errc::io, "reading " + path.string());
    }
    std::ostringstream text;
    text << in.rdbuf();
    auto tables = server_tables(*this, text.str());
    if (!tables) return fail(tables.error().code, "parsing " + path.string() + ": " + tables.error().msg);
    std::vector<Found> out;
    for (const auto& table : *tables) {
        if (!table.as_object()) continue;
        const auto first = out.size();
        for (const auto& [name, entry] : *table.as_object()) out.push_back(Found{app, path, name, entry_spec(name, entry)});
        std::ranges::stable_sort(out.begin() + static_cast<std::ptrdiff_t>(first), out.end(), {}, &Found::name);
    }
    return out;
}

std::vector<Source> defaults(const std::filesystem::path& home, const std::optional<std::filesystem::path>& project) {
    std::vector<Source> files{{App::Claude, home / ".claude.json", project}};
    if (project) files.push_back({App::Claude, *project / ".mcp.json", {}});
    files.push_back({App::Cursor, home / ".cursor/mcp.json", {}});
    if (project) files.push_back({App::Cursor, *project / ".cursor/mcp.json", {}});
    files.push_back({App::Codex, home / ".codex/config.toml", {}});
    return files;
}

std::vector<ServerSpec> Report::imported() const {
    std::vector<ServerSpec> out;
    for (const auto& entry : entries)
        if (entry.outcome == Outcome::imported) out.push_back(*entry.found.spec);
    return out;
}

Report scan(std::span<const Source> files) {
    Report report;
    for (const auto& file : files) {
        auto found = file.read();
        if (!found) report.file_errors.emplace_back(file.path, found.error().msg);
        else
            for (auto& item : *found) {
                const auto outcome = item.spec ? Outcome::imported : Outcome::unsupported;
                auto detail = item.spec ? std::string() : item.spec.error();
                report.entries.push_back({std::move(item), outcome, std::move(detail)});
            }
    }
    return report;
}

Report plan(std::span<const ServerSpec> existing, std::vector<Found> found) {
    std::vector<ServerSpec> known(existing.begin(), existing.end());
    Report report;
    for (auto& item : found) {
        Entry entry{std::move(item), Outcome::unsupported, {}};
        if (!entry.found.spec) {
            entry.detail = entry.found.spec.error();
        } else if (auto other = std::ranges::find_if(known, [&](const ServerSpec& o) {
                       return o.same_server(*entry.found.spec) || o.name == entry.found.spec->name;
                   });
                   other != known.end()) {
            entry.outcome = Outcome::duplicate;
            entry.detail = other->name;
        } else {
            entry.outcome = Outcome::imported;
            known.push_back(*entry.found.spec);
        }
        report.entries.push_back(std::move(entry));
    }
    return report;
}

} // namespace import

} // namespace loa::mcp
