#include "loa/harness/account_support/configdoc.hpp"

#include <algorithm>
#include <cctype>
#include <format>
#include <vector>

#include "../kit/json_util.hpp"

namespace loa::harness::account_support {

namespace json = loa::runtime::json;
namespace toml = loa::settings::app::toml;
using kit::jx::member;

namespace {

// Rust `{:?}` of a key.
std::string debug(std::string_view key) { return std::format("\"{}\"", key); }
Error empty_path() { return Error::invalid("path", "empty key path"); }

} // namespace

Result<JsonDoc> JsonDoc::parse(std::string_view text, std::string_view what) {
    if (std::ranges::all_of(text, [](unsigned char c) { return std::isspace(c); })) return JsonDoc(json::Object{}, std::string(what));
    auto value = json::parse(text);
    if (!value) return std::unexpected(Error::parse(std::string(what), value.error().message()));
    auto* root = value->as_object();
    if (!root) return std::unexpected(Error::unsupported(std::string(what), "its root is not an object"));
    return JsonDoc(std::move(*root), std::string(what));
}

std::optional<std::string> JsonDoc::get(KeyPath path) const {
    if (path.empty()) return std::nullopt;
    const json::Value* item = member(root_, path.front());
    for (auto key : path.subspan(1)) item = item && item->as_object() ? member(*item->as_object(), key) : nullptr;
    if (!item || !item->as_string()) return std::nullopt;
    return *item->as_string();
}

Result<> JsonDoc::set(KeyPath path, std::optional<std::string_view> value) {
    if (path.empty()) return std::unexpected(empty_path());
    json::Object* map = &root_;
    for (auto parent : path.first(path.size() - 1)) {
        json::Value* item = member(*map, parent);
        if (!item) {
            if (!value) return {};
            map->emplace_back(std::string(parent), json::Object{});
            item = &map->back().second;
        }
        if (!value && !item->is_object()) return {};
        map = item->as_object();
        if (!map) return std::unexpected(Error::unsupported(what_, debug(parent) + " is not an object"));
    }
    if (value) kit::jx::set_key(*map, path.back(), json::Value(std::string(*value)));
    else std::erase_if(*map, [&](const auto& kv) { return kv.first == path.back(); });
    return {};
}

std::string JsonDoc::render() const { return json::dump_pretty(json::Value(root_)) + "\n"; }

Result<TomlDoc> TomlDoc::parse(std::string_view text, std::string_view what) {
    auto table = toml::parse(text);
    if (!table) return std::unexpected(Error::parse(std::string(what), table.error()));
    return TomlDoc(std::string(text), std::string(what), std::move(*table));
}

namespace {

using Path = std::vector<std::string>;

// One line-level item of a TOML document, as byte offsets into its text.
struct Item {
    bool header = false, array = false; // `[x]` / `[[x]]`
    Path path;                          // header: the table path; key/value: section path + dotted key
    std::size_t decor_start = 0;        // where the comments and blank lines before it start
    std::size_t value_start = 0, value_end = 0;
    std::size_t end = 0;                // after the line's newline (or the end of the text)
};

class Scanner {
  public:
    explicit Scanner(std::string_view text) : s_(text) {}

    std::vector<Item> items() {
        std::vector<Item> out;
        Path section;
        std::size_t decor = 0;
        while (p_ < s_.size()) {
            skip_blank();
            if (p_ >= s_.size()) break;
            const char c = s_[p_];
            if (c == '\n' || c == '\r' || c == '#') {
                to_line_end();
                continue;
            }
            Item item{.decor_start = decor};
            if (c == '[') {
                item.header = true;
                item.array = s_.substr(p_).starts_with("[[");
                p_ += item.array ? 2 : 1;
                item.path = key_path();
                p_ += item.array ? 2 : 1;
                section = item.path;
            } else {
                Path key = key_path();
                item.path = section;
                item.path.insert(item.path.end(), key.begin(), key.end());
                ++p_; // =
                skip_blank();
                item.value_start = p_;
                value();
                item.value_end = p_;
            }
            to_line_end();
            item.end = decor = p_;
            out.push_back(std::move(item));
        }
        return out;
    }

  private:
    [[nodiscard]] bool peek(char c) const { return p_ < s_.size() && s_[p_] == c; }
    void skip_blank() { while (peek(' ') || peek('\t')) ++p_; }
    // Past the rest of the line, its comment and its newline.
    void to_line_end() { p_ = std::min(s_.find('\n', p_), s_.size() - 1) + 1; }

    std::string simple_key() {
        std::string key;
        if (peek('"')) {
            for (++p_; p_ < s_.size() && s_[p_] != '"'; ++p_) {
                if (s_[p_] != '\\' || p_ + 1 >= s_.size()) { key += s_[p_]; continue; }
                const char e = s_[++p_];
                key += e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e == 'b' ? '\b' : e == 'f' ? '\f' : e;
            }
            ++p_;
        } else if (peek('\'')) {
            const auto close = s_.find('\'', p_ + 1);
            key = std::string(s_.substr(p_ + 1, close - p_ - 1));
            p_ = close + 1;
        } else {
            while (p_ < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[p_])) || s_[p_] == '_' || s_[p_] == '-'))
                key += s_[p_++];
        }
        return key;
    }

    Path key_path() {
        Path path;
        do {
            if (!path.empty()) ++p_; // .
            skip_blank();
            path.push_back(simple_key());
            skip_blank();
        } while (peek('.'));
        return path;
    }

    void string() {
        if (s_.substr(p_).starts_with("\"\"\"") || s_.substr(p_).starts_with("'''")) {
            const std::string_view delim = s_.substr(p_, 3);
            for (p_ += 3; p_ < s_.size();) {
                if (delim[0] == '"' && s_[p_] == '\\') { p_ += 2; continue; }
                if (!s_.substr(p_).starts_with(delim)) { ++p_; continue; }
                // Up to two more quotes belong to the content.
                for (p_ += 3; peek(delim[0]);) ++p_;
                return;
            }
            return;
        }
        const char q = s_[p_++];
        while (p_ < s_.size() && s_[p_] != q) p_ += q == '"' && s_[p_] == '\\' ? 2 : 1;
        ++p_;
    }

    void value() {
        if (peek('"') || peek('\'')) return string();
        if (!peek('[') && !peek('{')) {
            while (p_ < s_.size() && !std::string_view(" \t\r\n#,]}").contains(s_[p_])) ++p_;
            return;
        }
        for (int depth = 0; p_ < s_.size();) {
            const char c = s_[p_];
            if (c == '"' || c == '\'') {
                string();
            } else if (c == '#') {
                p_ = std::min(s_.find('\n', p_), s_.size());
            } else {
                ++p_;
                if (c == '[' || c == '{') ++depth;
                else if ((c == ']' || c == '}') && --depth == 0) return;
            }
        }
    }

    std::string_view s_;
    std::size_t p_ = 0;
};

std::string encode_key(std::string_view key) {
    const bool bare = !key.empty() && std::ranges::all_of(key, [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-';
    });
    return bare ? std::string(key) : toml::write_value(toml::Value(std::string(key)));
}

std::string dotted(std::span<const std::string_view> path) {
    std::string out;
    for (auto key : path) out += (out.empty() ? "" : ".") + encode_key(key);
    return out;
}

bool same(const Path& a, std::span<const std::string_view> b) { return std::ranges::equal(a, b); }

// Where `line` goes for an existing parent table `parents`: after its section's last item.
void insert_in_section(std::string& text, const std::vector<Item>& items, KeyPath parents, std::string line) {
    std::optional<std::size_t> at;
    bool in_section = parents.empty();
    for (const Item& i : items) {
        if (i.header) {
            if (in_section && !parents.empty()) break;
            in_section = !i.array && same(i.path, parents);
            if (in_section) at = i.end;
            else if (parents.empty()) break;
        } else if (in_section) {
            at = i.end;
        }
    }
    if (!at && !parents.empty()) {
        // An implicit table (only `[a.b]` exists for `a`): give it its own header.
        if (!text.empty() && text.back() != '\n') text += '\n';
        line = (text.empty() ? "[" : "\n[") + dotted(parents) + "]\n" + line;
        at = text.size();
    }
    const std::size_t pos = at.value_or(0);
    if (pos > 0 && text[pos - 1] != '\n') line.insert(0, "\n");
    text.insert(pos, line);
}

} // namespace

std::optional<std::string> TomlDoc::get(KeyPath path) const {
    if (path.empty()) return std::nullopt;
    const toml::Table* table = &table_;
    const toml::Value* item = nullptr;
    for (auto key : path) {
        if (!table) return std::nullopt;
        auto it = table->find(key);
        if (it == table->end()) return std::nullopt;
        item = &it->second;
        table = item->as_table();
    }
    if (const auto* s = item->as_string()) return *s;
    return std::nullopt;
}

Result<> TomlDoc::set(KeyPath path, std::optional<std::string_view> value) {
    if (path.empty()) return std::unexpected(empty_path());
    const KeyPath parents = path.first(path.size() - 1);
    // How many leading parents exist as tables.
    std::size_t existing = 0;
    const toml::Table* table = &table_;
    for (auto parent : parents) {
        auto it = table->find(parent);
        if (it == table->end()) break;
        table = it->second.as_table();
        if (!table) {
            if (!value) return {};
            return std::unexpected(Error::unsupported(what_, debug(parent) + " is not a table"));
        }
        ++existing;
    }
    if (existing < parents.size() && !value) return {};

    const std::vector<Item> items = Scanner(text_).items();
    auto found = std::ranges::find_if(items, [&](const Item& i) { return !i.header && same(i.path, path); });
    std::string text = text_;
    if (!value) {
        if (found == items.end()) {
            if (table->contains(path.back()))
                return std::unexpected(Error::unsupported(what_, debug(path.back()) + " is not on a line of its own"));
            return {};
        }
        text.erase(found->decor_start, found->end - found->decor_start);
    } else {
        const std::string encoded = toml::write_value(toml::Value(std::string(*value)));
        const std::string line = encode_key(path.back()) + " = " + encoded + "\n";
        if (found != items.end()) {
            text.replace(found->value_start, found->value_end - found->value_start, encoded);
        } else if (existing == parents.size() && table->contains(path.back())) {
            return std::unexpected(Error::unsupported(what_, debug(path.back()) + " is not a string setting on its own line"));
        } else if (existing == parents.size()) {
            insert_in_section(text, items, parents, line);
        } else {
            if (!text.empty() && text.back() != '\n') text += '\n';
            for (std::size_t level = existing; level < parents.size(); ++level)
                text += (text.empty() ? "[" : "\n[") + dotted(parents.first(level + 1)) + "]\n";
            text += line;
        }
    }
    auto reparsed = toml::parse(text);
    if (!reparsed) return std::unexpected(Error::edit_check(what_));
    TomlDoc next(std::move(text), what_, std::move(*reparsed));
    if (next.get(path) != (value ? std::optional<std::string>(std::string(*value)) : std::nullopt))
        return std::unexpected(Error::edit_check(what_));
    *this = std::move(next);
    return {};
}

} // namespace loa::harness::account_support
