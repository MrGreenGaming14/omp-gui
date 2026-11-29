#include "account.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <format>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

#include "../kit.hpp"
#include "loa/runtime/fs.hpp"

namespace loa::harness::account {

namespace json = runtime::json;

namespace {
std::string toml_string(std::string_view s) {
    std::ostringstream out;
    out << ::toml::value<std::string>(std::string(s));
    return out.str();
}
} // namespace
using kit::jx::member;
namespace login = contracts::login;

Result<runtime::ProcOutput> run_cli(const std::filesystem::path& program, std::vector<std::string> args,
                                    std::vector<std::pair<std::string, std::string>> env) {
    return runtime::run({.program = program, .args = std::move(args), .env = std::move(env)}, {}, std::chrono::seconds(30));
}

Result<> open_url(std::string_view url) {
    if (!(url.starts_with("https://") || url.starts_with("http://")))
        return fail(Errc::invalid_argument, "refusing to open a non-web URL: " + std::string(url));
#if defined(__APPLE__)
    runtime::ProcSpec spec{.program = "open", .args = {std::string(url)}};
#elif defined(_WIN32)
    runtime::ProcSpec spec{.program = "rundll32.exe", .args = {"url.dll,FileProtocolHandler", std::string(url)}};
#else
    runtime::ProcSpec spec{.program = "xdg-open", .args = {std::string(url)}};
#endif
    spec.out = spec.err = runtime::Stdio::null;
    auto proc = runtime::Process::spawn(spec);
    if (!proc) return fail(proc.error().code, "cannot start the browser opener: " + proc.error().msg);
    // Reaped in the background so the browser never blocks the caller.
    std::thread([p = std::move(*proc)]() mutable { (void)p.wait(); }).detach();
    return {};
}

Result<> validate_model_name(std::string_view field, std::string_view name) {
    if (name.empty()) return fail(Errc::invalid_argument, std::string(field) + ": model name is empty");
    if (std::ranges::any_of(name, [](unsigned char c) { return c <= 0x20 || c == 0x7f; }))
        return fail(Errc::invalid_argument, std::string(field) + ": model name contains whitespace or control characters");
    return {};
}

Result<std::string> read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::string();
    std::ostringstream text;
    text << in.rdbuf();
    return std::move(text).str();
}

Result<> write_text(const std::filesystem::path& path, std::string_view text) {
    return runtime::fs::write_atomic(path, text);
}

namespace cli {

std::optional<std::string_view> first_url(std::string_view text) {
    auto start = text.find("https://");
    if (start == std::string_view::npos) start = text.find("http://");
    if (start == std::string_view::npos) return std::nullopt;
    std::string_view url = text.substr(start);
    url = url.substr(0, std::min(url.size(), url.find_first_of(" \t\r\n\"'<>)]")));
    while (!url.empty() && (url.back() == '.' || url.back() == ',' || url.back() == ';')) url.remove_suffix(1);
    return url;
}

std::string clean(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == 0x1B && i + 1 < text.size()) {
            if (text[i + 1] == '[') { // CSI: up to a final letter or `~`
                for (i += 2; i < text.size() && !std::isalpha(static_cast<unsigned char>(text[i])) && text[i] != '~'; ++i) {}
            } else if (text[i + 1] == ']') { // OSC: up to BEL or `ESC \`
                for (i += 2; i < text.size() && text[i] != 0x07 && !(text[i] == 0x1B && i + 1 < text.size() && text[i + 1] == '\\'); ++i) {}
                if (i < text.size() && text[i] == 0x1B) ++i;
            } else {
                ++i;
            }
            continue;
        }
        if (c == '\r' || ((c < 0x20 || c == 0x7f) && c != '\t' && c != '\n')) continue;
        out.push_back(static_cast<char>(c));
    }
    return std::string(kit::trim(out));
}

std::vector<Line> LineSplitter::push(std::string_view chunk) {
    partial_.append(chunk);
    std::vector<Line> out;
    for (auto end = partial_.find('\n'); end != std::string::npos; end = partial_.find('\n')) {
        std::string line = clean(std::string_view(partial_).substr(0, end + 1));
        partial_.erase(0, end + 1);
        if (!line.empty()) out.emplace_back(Text{std::move(line)});
    }
    std::string pending = clean(partial_);
    if (!pending.empty() && (pending.back() == ':' || pending.back() == '?' || pending.back() == '>')) {
        partial_.clear();
        out.emplace_back(Prompt{std::move(pending)});
    }
    return out;
}

std::vector<Line> LineSplitter::finish() {
    std::string rest = clean(std::exchange(partial_, {}));
    if (rest.empty()) return {};
    return {Text{std::move(rest)}};
}

} // namespace cli

namespace {

// Output chunks of both pipes, read on their own threads; `nullopt` marks one stream's end.
struct Chunks {
    std::mutex mutex;
    std::deque<std::optional<std::string>> items;
    void push(std::optional<std::string> c) {
        std::scoped_lock lock(mutex);
        items.push_back(std::move(c));
    }
};

} // namespace

Result<> cli_login(const std::filesystem::path& program, std::span<const CliLoginArgs> table, contracts::LoginKind kind,
                   std::string_view refusal, contracts::LoginChannel& channel) {
    auto row = std::ranges::find(table, kind, &CliLoginArgs::kind);
    if (row == table.end()) return fail(Errc::invalid_argument, "login kind: " + std::string(refusal));
    std::vector<std::string> args;
    for (std::size_t at = 0; at < row->args.size();) {
        const auto space = std::min(row->args.find(' ', at), row->args.size());
        args.emplace_back(row->args.substr(at, space - at));
        at = space + 1;
    }
    auto proc = runtime::Process::spawn({.program = program, .args = std::move(args), .in = runtime::Stdio::pipe});
    if (!proc) {
        channel.update(login::Failed{proc.error().msg});
        return std::unexpected(proc.error());
    }
    Chunks chunks;
    auto pump = [&](bool err) {
        char buf[4096];
        for (;;) {
            auto n = err ? proc->read_err(buf) : proc->read_out(buf);
            if (!n || *n == 0) break;
            chunks.push(kit::utf8_lossy(std::string_view(buf, *n)));
        }
        chunks.push(std::nullopt);
    };
    std::jthread out([&] { pump(false); }), err([&] { pump(true); });
    cli::LineSplitter lines;
    bool url_sent = false;
    std::optional<std::string> last;
    auto publish = [&](cli::Line line) {
        if (auto* text = std::get_if<cli::Text>(&line)) {
            if (auto url = cli::first_url(text->text); url && !std::exchange(url_sent, true))
                return channel.update(login::Url{std::string(*url), std::nullopt, std::nullopt});
            last = text->text;
            return channel.update(login::Progress{std::move(text->text)});
        }
        channel.update(login::Prompt{std::move(std::get<cli::Prompt>(line).message), std::nullopt});
    };
    for (int streams = 2; streams > 0;) {
        std::deque<std::optional<std::string>> ready;
        {
            std::scoped_lock lock(chunks.mutex);
            ready.swap(chunks.items);
        }
        for (auto& chunk : ready) {
            if (!chunk) --streams;
            else for (auto& line : lines.push(*chunk)) publish(std::move(line));
        }
        if (streams == 0) break;
        auto control = channel.next(std::chrono::milliseconds(50));
        if (!control) continue;
        if (auto* input = std::get_if<contracts::SubmitInput>(&*control)) {
            std::string_view typed = input->text;
            while (!typed.empty() && (typed.back() == '\r' || typed.back() == '\n')) typed.remove_suffix(1);
            (void)proc->write(std::string(typed) + "\n");
        } else {
            proc->kill_tree();
            channel.update(login::Cancelled{});
            return fail(Errc::cancelled, "login cancelled");
        }
    }
    for (auto& line : lines.finish()) publish(std::move(line));
    proc->close_in();
    auto exit = proc->wait(std::chrono::seconds(10));
    if (exit && exit->ok()) {
        channel.update(login::Succeeded{std::nullopt});
        return {};
    }
    std::string why = !exit ? exit.error().msg
                     : last ? std::format("login exited with {}: {}", exit->to_string(), *last)
                            : std::format("login exited with {}", exit->to_string());
    channel.update(login::Failed{why});
    return fail(Errc::auth, why);
}

namespace {

// Rust `{:?}` of a key.
std::string debug(std::string_view key) { return std::format("\"{}\"", key); }
std::unexpected<Error> empty_path() { return fail(Errc::invalid_argument, "empty key path"); }

} // namespace

Result<JsonDoc> JsonDoc::parse(std::string_view text, std::string_view what) {
    if (std::ranges::all_of(text, [](unsigned char c) { return std::isspace(c); })) return JsonDoc(json::Object{}, std::string(what));
    auto value = json::parse(text);
    if (!value) return fail(Errc::parse, std::string(what) + ": " + value.error().msg);
    auto* root = value->as_object();
    if (!root) return fail(Errc::unsupported, std::string(what) + ": " + "its root is not an object");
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
    if (path.empty()) return empty_path();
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
        if (!map) return fail(Errc::unsupported, what_ + ": " + debug(parent) + " is not an object");
    }
    if (value) kit::jx::set_key(*map, path.back(), json::Value(std::string(*value)));
    else std::erase_if(*map, [&](const auto& kv) { return kv.first == path.back(); });
    return {};
}

std::string JsonDoc::render() const { return json::dump_pretty(json::Value(root_)) + "\n"; }

Result<TomlDoc> TomlDoc::parse(std::string_view text, std::string_view what) {
#if TOML_EXCEPTIONS
    try {
        return TomlDoc(std::string(text), std::string(what), ::toml::parse(text));
    } catch (const ::toml::parse_error& e) {
        return fail(Errc::parse, std::string(what) + ": " + std::string(e.description()));
    }
#else
    auto r = ::toml::parse(text);
    if (!r) return fail(Errc::parse, std::string(what) + ": " + std::string(r.error().description()));
    return TomlDoc(std::string(text), std::string(what), std::move(r).table());
#endif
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
    return bare ? std::string(key) : toml_string(key);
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
    const ::toml::table* table = &table_;
    const ::toml::node* item = nullptr;
    for (auto key : path) {
        if (!table) return std::nullopt;
        item = table->get(key);
        if (!item) return std::nullopt;
        table = item->as_table();
    }
    if (const auto* s = item->as_string()) return s->get();
    return std::nullopt;
}

Result<> TomlDoc::set(KeyPath path, std::optional<std::string_view> value) {
    if (path.empty()) return empty_path();
    const KeyPath parents = path.first(path.size() - 1);
    // How many leading parents exist as tables.
    std::size_t existing = 0;
    const ::toml::table* table = &table_;
    for (auto parent : parents) {
        const ::toml::node* node = table->get(parent);
        if (!node) break;
        table = node->as_table();
        if (!table) {
            if (!value) return {};
            return fail(Errc::unsupported, what_ + ": " + debug(parent) + " is not a table");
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
                return fail(Errc::unsupported, what_ + ": " + debug(path.back()) + " is not on a line of its own");
            return {};
        }
        text.erase(found->decor_start, found->end - found->decor_start);
    } else {
        const std::string encoded = toml_string(*value);
        const std::string line = encode_key(path.back()) + " = " + encoded + "\n";
        if (found != items.end()) {
            text.replace(found->value_start, found->value_end - found->value_start, encoded);
        } else if (existing == parents.size() && table->contains(path.back())) {
            return fail(Errc::unsupported, what_ + ": " + debug(path.back()) + " is not a string setting on its own line");
        } else if (existing == parents.size()) {
            insert_in_section(text, items, parents, line);
        } else {
            if (!text.empty() && text.back() != '\n') text += '\n';
            for (std::size_t level = existing; level < parents.size(); ++level)
                text += (text.empty() ? "[" : "\n[") + dotted(parents.first(level + 1)) + "]\n";
            text += line;
        }
    }
    auto reparsed = parse(text, what_);
    if (!reparsed) return fail(Errc::internal, "the edit of " + what_ + " didn\'t check out");
    TomlDoc next = std::move(*reparsed);
    if (next.get(path) != (value ? std::optional<std::string>(std::string(*value)) : std::nullopt))
        return fail(Errc::internal, "the edit of " + what_ + " didn\'t check out");
    *this = std::move(next);
    return {};
}

} // namespace loa::harness::account

