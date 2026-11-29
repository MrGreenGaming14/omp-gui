#include "loa/mcp/spec.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <memory>

namespace loa::mcp {

namespace json = loa::runtime::json;

namespace {

// Headers the streamable HTTP client sets itself.
constexpr std::array<std::string_view, 4> RESERVED_HEADERS = {"accept", "mcp-session-id", "last-event-id", "mcp-protocol-version"};

bool any_of(std::string_view set, unsigned char c) { return set.find(static_cast<char>(c)) != std::string_view::npos; }

std::string lower(std::string s) {
    std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(std::string_view s) {
    constexpr std::string_view ws = " \t\r\n\f\v";
    const auto first = s.find_first_not_of(ws);
    if (first == std::string_view::npos) return {};
    return std::string(s.substr(first, s.find_last_not_of(ws) - first + 1));
}

// `shlex::split`: POSIX words with `'…'`, `"…"` (backslash escapes `$`, backquote, `"`, `\` and
// newline), backslash escapes outside quotes, `#` comments at word starts. None on an unclosed
// quote or a trailing backslash.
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

// `shlex::try_quote`: the word as is when it needs no quoting, else single quoted.
std::optional<std::string> shell_quote(std::string_view word) {
    if (word.find('\0') != std::string_view::npos) return std::nullopt;
    if (word.empty()) return "''";
    if (std::ranges::all_of(word, [](unsigned char c) { return std::isalnum(c) || any_of("+-./:@]_,=%^", c); })) return std::string(word);
    std::string out = "'";
    for (char c : word) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return out + "'";
}

// `http::HeaderName::from_bytes`: a non-empty token.
bool header_name(std::string_view name) {
    return !name.empty() && std::ranges::all_of(name, [](unsigned char c) { return std::isalnum(c) || any_of("!#$%&'*+-.^_`|~", c); });
}

// `http::HeaderValue::from_str`: visible bytes, spaces and tabs.
bool header_value(std::string_view value) {
    return std::ranges::all_of(value, [](unsigned char c) { return c == '\t' || (c >= 32 && c != 127); });
}

struct ParsedUrl {
    std::string scheme, host, normalized;
};

std::expected<ParsedUrl, std::string> parse_url(std::string_view text) {
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), &curl_url_cleanup);
    if (!url) return std::unexpected(std::string("out of memory"));
    if (const auto rc = curl_url_set(url.get(), CURLUPART_URL, std::string(text).c_str(), CURLU_NON_SUPPORT_SCHEME); rc != CURLUE_OK)
        return std::unexpected(std::string(curl_url_strerror(rc)));
    auto part = [&](CURLUPart which, unsigned flags = 0) {
        char* out = nullptr;
        if (curl_url_get(url.get(), which, &out, flags) != CURLUE_OK || !out) return std::string();
        std::string s(out);
        curl_free(out);
        return s;
    };
    ParsedUrl parsed{part(CURLUPART_SCHEME), part(CURLUPART_HOST), {}};
    // WHATWG parsing lowercases the host; curl keeps it as written.
    if (!parsed.host.empty()) curl_url_set(url.get(), CURLUPART_HOST, lower(parsed.host).c_str(), 0);
    parsed.normalized = part(CURLUPART_URL, CURLU_NO_DEFAULT_PORT);
    return parsed;
}

} // namespace

Result<> validate_name(std::string_view name) {
    if (!name.empty() && std::ranges::all_of(name, [](unsigned char c) { return (c < 128 && std::isalnum(c)) || any_of("-_.", c); }))
        return {};
    return std::unexpected(Error::invalid_name(std::string(name)));
}

bool same_url(std::string_view a, std::string_view b) {
    auto pa = parse_url(a), pb = parse_url(b);
    return pa && pb ? pa->normalized == pb->normalized : a == b;
}

Result<StdioSpec> StdioSpec::parse(std::string_view line) {
    auto words = shell_split(line);
    if (!words) return std::unexpected(Error::unclosed_quote());
    StdioSpec spec;
    auto word = words->begin();
    for (; word != words->end(); ++word) {
        // `NAME=value` with a shell variable name.
        const auto eq = word->find('=');
        if (eq == std::string::npos || eq == 0 || std::isdigit(static_cast<unsigned char>((*word)[0])) ||
            !std::ranges::all_of(word->substr(0, eq), [](unsigned char c) { return (c < 128 && std::isalnum(c)) || c == '_'; }))
            break;
        spec.env.insert_or_assign(word->substr(0, eq), word->substr(eq + 1));
    }
    if (word == words->end()) return std::unexpected(Error::empty_command());
    spec.command = std::move(*word++);
    spec.args.assign(std::make_move_iterator(word), std::make_move_iterator(words->end()));
    return spec;
}

std::optional<std::string> StdioSpec::command_line() const {
    std::string line;
    for (const auto& [name, value] : env) {
        auto quoted = shell_quote(value);
        if (!quoted) return std::nullopt;
        line += name + "=" + *quoted + " ";
    }
    auto command_word = shell_quote(command);
    if (!command_word) return std::nullopt;
    line += *command_word;
    for (const auto& arg : args) {
        auto quoted = shell_quote(arg);
        if (!quoted) return std::nullopt;
        line += " " + *quoted;
    }
    return line;
}

Result<HttpSpec> HttpSpec::make(std::string_view url, std::map<std::string, std::string> headers) {
    HttpSpec spec{trim(url), std::move(headers)};
    if (auto ok = spec.validate(); !ok) return std::unexpected(std::move(ok.error()));
    return spec;
}

Result<> HttpSpec::validate() const {
    auto parsed = parse_url(url);
    if (!parsed) return std::unexpected(Error::bad_url(url, parsed.error()));
    if (parsed->scheme != "http" && parsed->scheme != "https") return std::unexpected(Error::bad_url(url, "the scheme must be http or https"));
    if (parsed->host.empty()) return std::unexpected(Error::bad_url(url, "there is no host"));
    for (const auto& [name, value] : headers) {
        if (!header_name(name)) return std::unexpected(Error::header(name));
        if (std::ranges::find(RESERVED_HEADERS, lower(name)) != RESERVED_HEADERS.end()) return std::unexpected(Error::reserved_header(name));
        if (!header_value(value)) return std::unexpected(Error::header(name + ": " + value));
    }
    return {};
}

Result<std::pair<std::string, std::string>> parse_header(std::string_view line) {
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) return std::unexpected(Error::header(std::string(line)));
    auto name = trim(line.substr(0, colon));
    auto value = trim(line.substr(colon + 1));
    if (!header_name(name) || !header_value(value)) return std::unexpected(Error::header(std::string(line)));
    return std::pair{std::move(name), std::move(value)};
}

Result<ServerSpec> ServerSpec::make(std::string name, Transport transport) {
    ServerSpec spec{std::move(name), true, std::move(transport)};
    if (auto ok = spec.validate(); !ok) return std::unexpected(std::move(ok.error()));
    return spec;
}

Result<> ServerSpec::validate() const {
    if (auto ok = validate_name(name); !ok) return ok;
    if (const auto* stdio = std::get_if<StdioSpec>(&transport))
        return trim(stdio->command).empty() ? Result<>(std::unexpected(Error::empty_command())) : Result<>();
    return std::get<HttpSpec>(transport).validate();
}

bool ServerSpec::same_server(const ServerSpec& other) const {
    const auto *a = std::get_if<StdioSpec>(&transport), *b = std::get_if<StdioSpec>(&other.transport);
    if (a && b) return a->command == b->command && a->args == b->args && a->cwd == b->cwd;
    const auto *ha = std::get_if<HttpSpec>(&transport), *hb = std::get_if<HttpSpec>(&other.transport);
    return ha && hb && same_url(ha->url, hb->url);
}

namespace {

json::Value string_map(const std::map<std::string, std::string>& map) { return json::Object(map.begin(), map.end()); }

// serde's errors for the field `key` of `object`, read as `T`.
template <typename T>
std::expected<std::optional<T>, std::string> field(const json::Value& object, std::string_view key, std::string_view expected) {
    const auto* value = object.find(key);
    if (!value) return std::nullopt;
    auto bad = [&](std::string_view sub, std::string_view what) {
        return std::unexpected("invalid type for `" + std::string(key) + std::string(sub) + "`, expected " + std::string(what));
    };
    if constexpr (std::is_same_v<T, std::string>) {
        if (const auto* text = value->as_string()) return *text;
        return bad("", expected);
    } else if constexpr (std::is_same_v<T, bool>) {
        if (const auto* flag = value->as_bool()) return *flag;
        return bad("", expected);
    } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
        const auto* items = value->as_array();
        if (!items) return bad("", expected);
        T out;
        for (const auto& item : *items) {
            if (!item.as_string()) return bad("", "a string");
            out.push_back(*item.as_string());
        }
        return out;
    } else {
        const auto* items = value->as_object();
        if (!items) return bad("", expected);
        T out;
        for (const auto& [k, v] : *items) {
            if (!v.as_string()) return bad("." + k, "a string");
            out.insert_or_assign(k, *v.as_string());
        }
        return out;
    }
}

} // namespace

json::Value ServerSpec::to_json() const {
    json::Object out{{"name", name}, {"enabled", enabled}};
    if (const auto* stdio = std::get_if<StdioSpec>(&transport)) {
        out.emplace_back("type", "stdio");
        out.emplace_back("command", stdio->command);
        if (!stdio->args.empty()) out.emplace_back("args", json::Array(stdio->args.begin(), stdio->args.end()));
        if (!stdio->env.empty()) out.emplace_back("env", string_map(stdio->env));
        if (stdio->cwd) out.emplace_back("cwd", stdio->cwd->string());
    } else {
        const auto& http = std::get<HttpSpec>(transport);
        out.emplace_back("type", "http");
        out.emplace_back("url", http.url);
        if (!http.headers.empty()) out.emplace_back("headers", string_map(http.headers));
    }
    return out;
}

#define LOA_FIELD(var, T, key, what)                                         \
    auto var = field<T>(value, key, what);                                   \
    if (!var) return std::unexpected(std::move(var.error()))
#define LOA_REQUIRED(var, key)                                               \
    LOA_FIELD(var, std::string, key, "a string");                            \
    if (!*var) return std::unexpected("missing field `" + std::string(key) + "`")

std::expected<ServerSpec, std::string> ServerSpec::from_json(const json::Value& value) {
    if (!value.is_object()) return std::unexpected(std::string("invalid type, expected a server spec map"));
    using Map = std::map<std::string, std::string>;
    LOA_REQUIRED(name, "name");
    LOA_FIELD(enabled, bool, "enabled", "a boolean");
    LOA_REQUIRED(kind, "type");
    ServerSpec spec{std::move(**name), enabled->value_or(true), {}};
    if (**kind == "stdio") {
        LOA_REQUIRED(command, "command");
        LOA_FIELD(args, std::vector<std::string>, "args", "a sequence");
        LOA_FIELD(env, Map, "env", "a map");
        StdioSpec stdio{std::move(**command), args->value_or(std::vector<std::string>{}), env->value_or(Map{}), std::nullopt};
        if (const auto* cwd = value.find("cwd"); cwd && !cwd->is_null()) {
            if (!cwd->as_string()) return std::unexpected(std::string("invalid type for `cwd`, expected a path"));
            stdio.cwd = std::filesystem::path(*cwd->as_string());
        }
        spec.transport = std::move(stdio);
    } else if (**kind == "http") {
        LOA_REQUIRED(url, "url");
        LOA_FIELD(headers, Map, "headers", "a map");
        spec.transport = HttpSpec{std::move(**url), headers->value_or(Map{})};
    } else {
        return std::unexpected("unknown variant `" + **kind + "`, expected `stdio` or `http`");
    }
    return spec;
}

#undef LOA_REQUIRED
#undef LOA_FIELD

} // namespace loa::mcp
