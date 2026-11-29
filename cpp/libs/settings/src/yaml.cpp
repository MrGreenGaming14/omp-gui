// `YamlDoc`: yaml-cpp parses into JSON values; edits rewrite only the touched lines of the
// text and are checked by parsing the result.

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>

#include <yaml-cpp/yaml.h>

#include "loa/settings/models.hpp"

namespace loa::settings::omp {
namespace {

std::optional<std::int64_t> parse_int(std::string_view s) {
    int base = 10;
    bool neg = false;
    if (!s.empty() && (s[0] == '+' || s[0] == '-')) neg = s[0] == '-', s.remove_prefix(1);
    if (s.starts_with("0x")) base = 16, s.remove_prefix(2);
    else if (s.starts_with("0o")) base = 8, s.remove_prefix(2);
    std::int64_t v = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, base);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return neg ? -v : v;
}

std::optional<double> parse_float(std::string_view s) {
    std::string_view t = s.starts_with('+') || s.starts_with('-') ? s.substr(1) : s;
    const double sign = s.starts_with('-') ? -1 : 1;
    if (t == ".inf" || t == ".Inf" || t == ".INF") return sign * std::numeric_limits<double>::infinity();
    if (s == ".nan" || s == ".NaN" || s == ".NAN") return std::numeric_limits<double>::quiet_NaN();
    if (t.empty() || !std::ranges::any_of(t, [](char c) { return c >= '0' && c <= '9'; })) return std::nullopt;
    if (!std::ranges::all_of(t, [](char c) { return (c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-'; }))
        return std::nullopt;
    double v = 0;
    auto [end, ec] = std::from_chars(t.data(), t.data() + t.size(), v);
    if (ec != std::errc{} || end != t.data() + t.size()) return std::nullopt;
    return sign * v;
}

// How a plain scalar resolves (YAML 1.2 core schema).
json::Value resolve(const std::string& v) {
    if (v.empty() || v == "~" || v == "null" || v == "Null" || v == "NULL") return {};
    if (v == "true" || v == "True" || v == "TRUE") return true;
    if (v == "false" || v == "False" || v == "FALSE") return false;
    if (auto i = parse_int(v)) return *i;
    if (auto d = parse_float(v)) return *d;
    return v;
}

json::Value convert(const YAML::Node& n) {
    switch (n.Type()) {
    case YAML::NodeType::Map: {
        json::Object o;
        for (const auto& kv : n) {
            auto key = kv.first.Scalar();
            if (std::ranges::any_of(o, [&](const auto& e) { return e.first == key; })) throw YAML::Exception(kv.first.Mark(), "duplicated key " + key);
            o.emplace_back(std::move(key), convert(kv.second));
        }
        return o;
    }
    case YAML::NodeType::Sequence: {
        json::Array a;
        for (const auto& e : n) a.push_back(convert(e));
        return a;
    }
    case YAML::NodeType::Scalar: return n.Tag() == "?" ? resolve(n.Scalar()) : json::Value(n.Scalar());
    default: return {};
    }
}

Result<json::Value> load(std::string_view text, const std::string& what) {
    std::vector<YAML::Node> docs;
    try {
        docs = YAML::LoadAll(std::string(text));
    } catch (const YAML::Exception& e) {
        return fail(Errc::parse, what + ": " + e.what());
    }
    if (docs.size() > 1) return fail(Errc::unsupported, what + ": it holds several YAML documents");
    if (docs.empty() || docs[0].IsNull()) return json::Value(json::Object{});
    if (!docs[0].IsMap()) return fail(Errc::unsupported, what + ": its root is not a mapping");
    if (docs[0].Style() == YAML::EmitterStyle::Flow) return fail(Errc::unsupported, what + ": its root is a flow mapping");
    try {
        return convert(docs[0]);
    } catch (const YAML::Exception& e) {
        return fail(Errc::parse, what + ": " + e.what());
    }
}

json::Value* child(json::Value& v, std::string_view key) {
    auto* o = v.as_object();
    if (!o) return nullptr;
    auto it = std::ranges::find_if(*o, [&](const auto& e) { return e.first == key; });
    return it == o->end() ? nullptr : &it->second;
}

// Removes `path` from `v` and prunes parents left empty; returns the outermost removed depth.
std::optional<std::size_t> prune(json::Value& v, Path path, std::size_t depth) {
    auto* o = v.as_object();
    if (!o) return std::nullopt;
    auto it = std::ranges::find_if(*o, [&](const auto& e) { return e.first == path[depth]; });
    if (it == o->end()) return std::nullopt;
    if (depth + 1 == path.size()) return o->erase(it), depth;
    auto removed = prune(it->second, path, depth + 1);
    if (!removed) return std::nullopt;
    if (auto* inner = it->second.as_object(); inner && inner->empty()) return o->erase(it), depth;
    return removed;
}

// ---- rendering ----

bool plain_safe(const std::string& s) {
    constexpr std::string_view ok = "_-./@+$~:() *,";
    auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    if (s.empty() || !(alnum(s[0]) || std::string_view("_./$~").find(s[0]) != std::string_view::npos)) return false;
    if (s.ends_with(':') || s.ends_with(' ') || s.find(": ") != s.npos || s.find(" #") != s.npos) return false;
    if (!std::ranges::all_of(s, [&](char c) { return alnum(c) || ok.find(c) != ok.npos; })) return false;
    std::string lower = s;
    std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (std::string_view w : {"y", "n", "yes", "no", "on", "off"})
        if (lower == w) return false;
    return resolve(s) == json::Value(s);
}

std::optional<std::string> inline_form(const json::Value& v) {
    if (auto* s = v.as_string()) return plain_safe(*s) ? *s : json::dump(v);
    if (auto* a = v.as_array()) return a->empty() ? std::optional<std::string>("[]") : std::nullopt;
    if (auto* o = v.as_object()) return o->empty() ? std::optional<std::string>("{}") : std::nullopt;
    if (v.is_null()) return "null";
    if (auto* d = std::get_if<double>(&v.storage())) {
        if (std::isnan(*d)) return ".nan";
        if (std::isinf(*d)) return *d > 0 ? ".inf" : "-.inf";
        std::string out = json::dump(v);
        return out.find_first_of(".eE") == out.npos ? out + ".0" : out;
    }
    return json::dump(v);
}

void render(const json::Value& v, std::size_t indent, std::size_t unit, std::vector<std::string>& out);

void render_entry(std::string head, const json::Value& v, std::size_t indent, std::size_t unit, std::vector<std::string>& out,
                  std::string_view comment = {}) {
    if (auto s = inline_form(v)) return out.push_back(head + " " + *s + std::string(comment)), void();
    out.push_back(head + std::string(comment));
    render(v, indent + unit, unit, out);
}

void render(const json::Value& v, std::size_t indent, std::size_t unit, std::vector<std::string>& out) {
    const std::string pad(indent, ' ');
    if (auto* o = v.as_object()) {
        for (const auto& [k, e] : *o) render_entry(pad + *inline_form(json::Value(k)) + ":", e, indent, unit, out);
    } else if (auto* a = v.as_array()) {
        for (const auto& e : *a) {
            if (auto s = inline_form(e)) {
                out.push_back(pad + "- " + *s);
                continue;
            }
            std::vector<std::string> inner;
            render(e, indent + 2, unit, inner);
            for (std::size_t i = 0; i < inner.size(); ++i) out.push_back(i == 0 ? pad + "- " + inner[0].substr(indent + 2) : inner[i]);
        }
    }
}

// ---- locating keys in the text ----

std::size_t indent_of(std::string_view l) { return std::min(l.find_first_not_of(' '), l.size()); }
bool content(std::string_view l) {
    auto t = l.substr(indent_of(l));
    while (!t.empty() && (t.back() == '\r' || t.back() == ' ' || t.back() == '\t')) t.remove_suffix(1);
    return !t.empty() && t[0] != '#' && t != "---" && t != "...";
}
bool seq_item(std::string_view l) {
    auto t = l.substr(indent_of(l));
    return t == "-" || t.starts_with("- ");
}

// The decoded key at the start of `rest` and the length through the colon.
std::optional<std::pair<std::string, std::size_t>> key_of(std::string_view rest) {
    if (rest.empty()) return std::nullopt;
    if (rest[0] == '"' || rest[0] == '\'') {
        std::size_t i = 1;
        while (i < rest.size() && (rest[i] != rest[0] || (rest[0] == '"' && rest[i - 1] == '\\') ||
                                   (rest[0] == '\'' && i + 1 < rest.size() && rest[i + 1] == '\'' && ++i))) ++i;
        if (i >= rest.size() || i + 1 >= rest.size() || rest[i + 1] != ':') return std::nullopt;
        auto parsed = load("k: " + std::string(rest.substr(0, i + 1)), "key");
        if (!parsed || !parsed->find("k") || !parsed->find("k")->as_string()) return std::nullopt;
        return std::pair{*parsed->find("k")->as_string(), i + 2};
    }
    for (std::size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == '#' && i > 0 && rest[i - 1] == ' ') return std::nullopt;
        if (rest[i] == ':' && (i + 1 == rest.size() || rest[i + 1] == ' ' || rest[i + 1] == '\t' || rest[i + 1] == '\r')) {
            auto key = rest.substr(0, i);
            while (!key.empty() && key.back() == ' ') key.remove_suffix(1);
            if (key.empty()) return std::nullopt;
            return std::pair{std::string(key), i + 1};
        }
    }
    return std::nullopt;
}

struct Entry {
    std::size_t line, indent, head; // head: bytes through the colon
    bool block;                     // the value sits on the following lines
    std::string comment;            // ` # ...` on the key line
    std::size_t end;                // one past the value's last content line
};

struct Lines {
    std::vector<std::string> v;
    explicit Lines(std::string_view text) {
        std::size_t pos = 0;
        while (pos < text.size()) {
            auto nl = text.find('\n', pos);
            v.emplace_back(text.substr(pos, nl == text.npos ? text.npos : nl - pos));
            pos = nl == text.npos ? text.size() : nl + 1;
        }
    }
    std::string join() const {
        std::string out;
        for (const auto& l : v) out += l + "\n";
        return out;
    }
    // The indent of the first content line in [b, e), or none.
    std::optional<std::size_t> first_indent(std::size_t b, std::size_t e) const {
        for (std::size_t i = b; i < e; ++i)
            if (content(v[i])) return indent_of(v[i]);
        return std::nullopt;
    }
    std::optional<Entry> find(std::size_t b, std::size_t e, std::size_t indent, std::string_view key) const {
        for (std::size_t i = b; i < e; ++i) {
            if (!content(v[i]) || indent_of(v[i]) != indent || seq_item(v[i])) continue;
            auto k = key_of(std::string_view(v[i]).substr(indent));
            if (!k || k->first != key) continue;
            Entry en{i, indent, indent + k->second, false, {}, i + 1};
            std::string_view rest = std::string_view(v[i]).substr(en.head);
            if (auto hash = rest.find(" #"); hash != rest.npos) en.comment = rest.substr(hash), rest = rest.substr(0, hash);
            en.block = rest.find_first_not_of(" \t\r") == rest.npos;
            for (std::size_t j = i + 1; j < e; ++j) {
                if (!content(v[j])) continue;
                if (indent_of(v[j]) < indent || (indent_of(v[j]) == indent && !seq_item(v[j]))) break;
                en.end = j + 1;
            }
            return en;
        }
        return std::nullopt;
    }
    // One past the last content line of [b, e).
    std::size_t last(std::size_t b, std::size_t e) const {
        std::size_t at = b;
        for (std::size_t i = b; i < e; ++i)
            if (content(v[i])) at = i + 1;
        return at;
    }
};

std::size_t unit_of(const Lines& lines) {
    std::size_t unit = 0;
    for (const auto& l : lines.v)
        if (content(l) && indent_of(l) > 0 && (unit == 0 || indent_of(l) < unit)) unit = indent_of(l);
    return unit == 0 ? 2 : unit;
}

const json::Value* at(const json::Value& root, Path path) {
    const json::Value* v = &root;
    for (auto k : path)
        if (!(v = v->find(k))) return nullptr;
    return v;
}

// A mapping holding `value` under the keys `path`.
json::Value nest(Path path, json::Value value) {
    for (auto it = path.rbegin(); it != path.rend(); ++it) value = json::Value(json::Object{{std::string(*it), std::move(value)}});
    return value;
}

// Rewrites `lines` so the subtree at `path` reads as in `expected`; `remove` drops the key.
void edit(Lines& lines, const json::Value& expected, Path path, bool remove) {
    const std::size_t unit = unit_of(lines);
    std::size_t b = 0, e = lines.v.size(), indent = lines.first_indent(0, e).value_or(0);
    std::optional<Entry> parent;
    for (std::size_t d = 0; d < path.size(); ++d) {
        auto en = lines.find(b, e, indent, path[d]);
        if (!en) { // insert the missing key at the end of this mapping
            std::vector<std::string> out;
            render(json::Object{{std::string(path[d]), *at(expected, path.first(d + 1))}}, indent, unit, out);
            const std::size_t pos = parent ? lines.last(b, e) : lines.v.size();
            lines.v.insert(lines.v.begin() + static_cast<std::ptrdiff_t>(pos), out.begin(), out.end());
            return;
        }
        const bool last = d + 1 == path.size();
        if (last || !en->block) {
            std::vector<std::string> out;
            const json::Value* now = at(expected, path.first(d + 1));
            if (!(last && remove) && now)
                render_entry(lines.v[en->line].substr(0, en->head), *now, en->indent, unit, out, en->comment);
            lines.v.erase(lines.v.begin() + static_cast<std::ptrdiff_t>(en->line), lines.v.begin() + static_cast<std::ptrdiff_t>(en->end));
            lines.v.insert(lines.v.begin() + static_cast<std::ptrdiff_t>(en->line), out.begin(), out.end());
            return;
        }
        parent = en;
        b = en->line + 1;
        e = en->end;
        indent = lines.first_indent(b, e).value_or(en->indent + unit);
    }
}

} // namespace

Result<YamlDoc> YamlDoc::parse(std::string_view text, std::string what) {
    auto root = load(text, what);
    if (!root) return std::unexpected(std::move(root.error()));
    return YamlDoc(std::string(text), std::move(*root), std::move(what));
}

const json::Value* YamlDoc::get(Path path) const { return at(root_, path); }

Result<> YamlDoc::commit(std::string text, json::Value expected, Path path) {
    auto reread = load(text, what_);
    if (!reread || *reread != expected) {
        std::string dotted;
        for (auto k : path) dotted += (dotted.empty() ? "" : ".") + std::string(k);
        return fail(Errc::unsupported, what_ + ": cannot edit `" + dotted + "` in place");
    }
    text_ = std::move(text);
    root_ = std::move(expected);
    return {};
}

Result<> YamlDoc::set(Path path, json::Value value) {
    if (path.empty()) return fail(Errc::invalid_argument, "empty YAML path");
    json::Value expected = root_;
    json::Value* node = &expected;
    for (std::size_t d = 0; d + 1 < path.size(); ++d) {
        if (node->is_null()) *node = json::Object{};
        if (!node->as_object()) return fail(Errc::unsupported, what_ + ": a parent of `" + std::string(path.back()) + "` is not a mapping");
        if (!child(*node, path[d])) node->set(path[d], json::Object{});
        node = child(*node, path[d]);
    }
    if (node->is_null()) *node = json::Object{};
    if (!node->as_object()) return fail(Errc::unsupported, what_ + ": the parent of `" + std::string(path.back()) + "` is not a mapping");
    node->set(path.back(), std::move(value));
    Lines lines(text_);
    edit(lines, expected, path, false);
    return commit(lines.join(), std::move(expected), path);
}

Result<bool> YamlDoc::remove(Path path) {
    json::Value expected = root_;
    auto depth = path.empty() ? std::nullopt : prune(expected, path, 0);
    if (!depth) return false;
    Lines lines(text_);
    edit(lines, expected, path.first(*depth + 1), true);
    if (auto ok = commit(lines.join(), std::move(expected), path); !ok) return std::unexpected(std::move(ok.error()));
    return true;
}

} // namespace loa::settings::omp
