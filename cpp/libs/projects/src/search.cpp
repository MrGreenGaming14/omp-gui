#include <algorithm>
#include <asio/awaitable.hpp>
#include <charconv>
#include <cmath>
#include <initializer_list>
#include <map>

#include "loa/contracts/schema.hpp"
#include "loa/projects/projects.hpp"

namespace loa::projects {

namespace attr = core::attr;
namespace json = runtime::json;
namespace s = contracts::schema;
using contracts::Json;
using core::ElementKind;
using core::Node;
using core::Value;
using runtime::text::clip;

namespace {

// Bytes of context kept before and after a match.
constexpr std::size_t BEFORE = 60;
constexpr std::size_t AFTER = 120;

// A string value, then any string list items.
std::vector<std::string_view> strings(const Value& value) {
    std::vector<std::string_view> out;
    if (auto s = value.as_str()) out.push_back(*s);
    for (auto s : value.str_items()) out.push_back(s);
    return out;
}

// An attribute value as `project_read` and snippets show it.
std::string render_value(const Value& value) {
    return std::visit(
        [](const auto& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>) {
                return v ? "true" : "false";
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                return std::to_string(v);
            } else if constexpr (std::is_same_v<T, double>) {
                if (std::isnan(v)) return "NaN";
                if (std::isinf(v)) return v > 0 ? "inf" : "-inf";
                char buf[400];
                auto [end, ec] = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::fixed);
                return ec == std::errc{} ? std::string(buf, end) : std::to_string(v);
            } else if constexpr (std::is_same_v<T, std::string>) {
                bool ws = v.empty();
                for (std::size_t i = 0; !ws && i < v.size();) ws = text::is_whitespace(text::decode(v, i));
                return ws ? text::debug_str(v) : v;
            } else if constexpr (std::is_same_v<T, Value::Bytes>) {
                return "<" + std::to_string(v.size()) + " bytes>";
            } else {
                std::string out = "[";
                for (std::size_t i = 0; i < v.size(); ++i) out += (i ? ", " : "") + render_value(v[i]);
                return out + "]";
            }
        },
        value.variant());
}

// Lowercased text that maps each byte back to its offset in the original.
struct Folded {
    std::string lower;
    std::vector<std::size_t> origin;

    explicit Folded(std::string_view s) {
        for (std::size_t i = 0; i < s.size();) {
            const std::size_t at = i;
            (void)text::decode(s, i);
            lower += text::to_lowercase(s.substr(at, i - at));
            origin.resize(lower.size(), at);
        }
        origin.push_back(s.size());
    }

    [[nodiscard]] std::size_t at(std::size_t i) const { return origin[std::min(i, origin.size() - 1)]; }
};

// `s[start..end]` with context around it, on one line.
std::string window(std::string_view s, std::size_t start, std::size_t end) {
    const auto from = runtime::text::floor_boundary(s, start > BEFORE ? start - BEFORE : 0);
    const auto to = runtime::text::ceil_boundary(s, end + AFTER < end ? s.size() : end + AFTER);
    return (from > 0 ? "…" : "") + text::one_line(s.substr(from, to - from)) + (to < s.size() ? "…" : "");
}

// A short label for a node in a hit path.
std::string label(const Node& node) {
    std::optional<std::string_view> detail;
    switch (node.kind) {
        case ElementKind::Session: detail = node.str_attr(attr::TITLE).or_else([&] { return node.str_attr(attr::ID); }); break;
        case ElementKind::Message: detail = node.str_attr(attr::ROLE); break;
        case ElementKind::Call: detail = node.str_attr(attr::TOOL); break;
        case ElementKind::Decision:
        case ElementKind::Job: detail = node.str_attr(attr::KIND); break;
        default: break;
    }
    const std::string kind(core::as_str(node.kind));
    return kind + (detail ? " " + text::one_line(clip(*detail, 60)) : "") + " #" + core::to_string(node.id);
}

struct Matcher {
    std::vector<std::string> needles;
    std::optional<ElementKind> kind;
    std::vector<std::pair<std::string, std::optional<std::string>>> attrs;

    // The snippet when `node` matches.
    [[nodiscard]] std::optional<std::string> matches(const core::Dom& dom, const Node& node) const {
        if (kind && *kind != node.kind) return std::nullopt;
        std::string prefix;
        for (const auto& [name, want] : attrs) {
            const auto* value = node.attr(name);
            if (!value) return std::nullopt;
            if (want && std::ranges::none_of(strings(*value), [&](std::string_view v) {
                    return text::to_lowercase(v).find(*want) != std::string::npos;
                }))
                return std::nullopt;
            prefix += name + "=" + render_value(*value) + " ";
        }
        if (needles.empty()) {
            auto shown = text::trim(node.text);
            if (shown.empty()) shown = node.str_attr(attr::TITLE).value_or("");
            const auto snippet = prefix + text::one_line(clip(shown, BEFORE + AFTER));
            const auto trimmed = text::trim(snippet);
            return trimmed.empty() ? std::string() : snippet.substr(0, trimmed.data() - snippet.data() + trimmed.size());
        }
        // An element filter widens the text scope to the subtree.
        std::vector<const Node*> scope;
        if (kind)
            for (const auto& n : dom.descendants(node.id)) scope.push_back(&n);
        else
            scope.push_back(&node);
        std::vector<bool> found(needles.size(), false);
        std::optional<std::string> snippet;
        const auto check = [&](std::string_view field) {
            const Folded folded(field);
            for (std::size_t i = 0; i < needles.size(); ++i) {
                const auto at = folded.lower.find(needles[i]);
                if (at == std::string::npos) continue;
                found[i] = true;
                if (!snippet) snippet = window(field, folded.at(at), folded.at(at + needles[i].size()));
            }
            return std::ranges::all_of(found, std::identity{});
        };
        for (const auto* n : scope) {
            if (check(n->text)) return prefix + snippet.value_or("");
            for (const auto& [_, value] : n->attrs)
                for (auto s : strings(value))
                    if (check(s)) return prefix + snippet.value_or("");
        }
        return std::nullopt;
    }
};

} // namespace

Result<SearchPage> search(const SessionSource& source, const Access& access, std::string_view project, const SearchQuery& query) {
    Matcher matcher{{}, query.kind, {}};
    if (const auto txt = query.text ? text::trim(*query.text) : std::string_view{}; !txt.empty()) {
        if (query.mode == TextMode::Phrase) matcher.needles.push_back(text::to_lowercase(txt));
        else
            for (auto w : text::split_whitespace(txt)) matcher.needles.push_back(text::to_lowercase(w));
    }
    if (matcher.needles.empty() && !query.kind && query.attrs.empty())
        return std::unexpected(Error::arguments("give a text query, an element type or an attribute"));
    for (const auto& a : query.attrs)
        matcher.attrs.emplace_back(a.name, a.value ? std::optional(text::to_lowercase(*a.value)) : std::nullopt);
    std::size_t skip = 0;
    if (query.cursor) {
        auto n = text::parse_usize(*query.cursor);
        if (!n) return std::unexpected(Error::arguments("bad cursor `" + *query.cursor + "`"));
        skip = *n;
    }
    const auto limit = search_pages::PAGES.size(query.limit);
    SearchPage page;
    auto visible = visible_sessions(source, access, project);
    if (!visible) return std::unexpected(visible.error());
    for (const auto& info : *visible) {
        const bool wanted = !query.sessions || std::ranges::find(*query.sessions, info.id) != query.sessions->end();
        if (!wanted || query.skip_session == info.id) continue;
        auto dom = source.load(info.id);
        if (!dom) return std::unexpected(dom.error());
        if (!*dom || (!query.include_excluded && is_excluded(**dom))) continue;
        for (const auto& node : (*dom)->iter()) {
            auto snippet = matcher.matches(**dom, node);
            if (!snippet || ++page.total <= skip || page.hits.size() >= limit) continue;
            auto ancestors = (*dom)->ancestors(node.id);
            std::string path;
            for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) path += (path.empty() ? "" : " > ") + label(**it);
            page.hits.push_back(SearchHit{info.id, info.title, node.id, node.kind, std::move(*snippet), std::move(path)});
        }
    }
    if (const auto shown = skip + page.hits.size(); shown < page.total) page.next_cursor = std::to_string(shown);
    return page;
}

Result<ReadPage> read_subtree(const SessionSource& source, const Access& access, std::string_view project,
                              const ReadRequest& request) {
    auto dom = open_visible(source, access, project, request.session);
    if (!dom) return std::unexpected(dom.error());
    std::optional<core::NodeId> node = request.node;
    if (!node && (*dom)->root()) node = (*dom)->root()->id;
    if (!node) return std::unexpected(Error::session_not_found(request.session));
    if (!(*dom)->contains(*node)) return std::unexpected(Error::node_not_found(request.session, node->value));
    const auto rendered = render_subtree(**dom, *node);
    const auto page = read_pages::PAGES.bytes(rendered, request.offset, request.max_bytes);
    return ReadPage{request.session, *node, rendered.substr(page.range.start, page.range.size()), page.range.start, page.next,
                    rendered.size()};
}

std::string render_subtree(const core::Dom& dom, core::NodeId node) {
    std::string out;
    const auto base = dom.ancestors(node).size();
    for (const auto& n : dom.descendants(node)) {
        const std::string indent(2 * (dom.ancestors(n.id).size() - base), ' ');
        out += indent + std::string(core::as_str(n.kind)) + " #" + core::to_string(n.id);
        for (const auto& [name, value] : n.attrs) out += " " + name + "=" + render_value(value);
        out.push_back('\n');
        for (auto line : text::lines(n.text)) out += indent + "  " + std::string(line) + "\n";
    }
    return out;
}

// ---- tools

namespace {

std::string type_name(const Json& v) {
    if (v.is_null()) return "null";
    if (const auto* b = v.as_bool()) return std::string("boolean `") + (*b ? "true" : "false") + "`";
    if (const auto* str = v.as_string()) return "string \"" + *str + "\"";
    if (auto i = v.as_i64()) return "integer `" + std::to_string(*i) + "`";
    if (v.is_number()) return "floating point";
    return v.is_array() ? "sequence" : "map";
}

std::unexpected<std::string> invalid(const Json& v, std::string_view expected) {
    return std::unexpected("invalid type: " + type_name(v) + ", expected " + std::string(expected));
}

// serde's `deny_unknown_fields` check for a struct with `fields`.
std::expected<void, std::string> known_fields(const Json& json, std::string_view what, std::initializer_list<std::string_view> fields) {
    if (auto ok = contracts::args::object(json, what); !ok) return ok;
    for (const auto& [key, _] : *json.as_object()) {
        if (std::ranges::find(fields, key) != fields.end()) continue;
        std::string expected;
        for (auto f : fields) expected += (expected.empty() ? "`" : ", `") + std::string(f) + "`";
        return std::unexpected("unknown field `" + key + "`, expected one of " + expected);
    }
    return {};
}

// Assigns `field` from a parsed optional argument, or fails with its error.
#define LOA_ARG(field, parsed)                                    \
    if (auto v = (parsed); !v) return std::unexpected(v.error()); \
    else field = std::move(*v)

struct SearchArgs {
    std::optional<std::string> query;
    TextMode mode = TextMode::Phrase;
    std::optional<std::string> element;
    std::map<std::string, std::optional<std::string>> attributes;
    std::optional<std::vector<std::string>> sessions;
    std::optional<bool> include_excluded;
    std::optional<std::uint64_t> limit;
    std::optional<std::string> cursor;

    static std::string schema() {
        auto attributes = json::Object{{"type", "object"}, {"additionalProperties", s::nullable(s::string())}};
        auto object =
            s::Object()
                .description("Search arguments.")
                .property("query", s::describe(s::nullable(s::string()), "Text to find, case insensitive."), false)
                .property("mode", s::describe(s::ref("TextMode"), "phrase: the whole query as written. all_words: every word, anywhere."), false)
                .property("element",
                          s::describe(s::nullable(s::string()),
                                      "Only elements of this type (message, call, decision, todo, ...). The query then matches anywhere\n"
                                      "inside the element, e.g. element=call with a file path finds every call that touched it."),
                          false)
                .property("attributes",
                          s::describe(s::with_default(std::move(attributes), json::Object{}),
                                      "Attributes the element must have. A string matches part of the value; null only requires the\n"
                                      "attribute, e.g. {\"answer\": null} on decisions."),
                          false)
                .property("sessions",
                          s::describe(s::nullable(s::array(s::string())), "Only these session ids. List this chat's own id to search it too."),
                          false)
                .property("include_excluded",
                          s::describe(s::with_default(s::boolean(), false), "Also search sessions excluded from project context."), false)
                .property("limit", s::range(s::nullable(s::unsigned_integer("uint")), 1, 100), false)
                .property("cursor", s::describe(s::nullable(s::string()), "next_cursor of the previous page."), false)
                .deny_unknown_fields();
        auto mode = s::one_of({s::describe(s::constant("phrase"), "The whole query as one substring."),
                               s::describe(s::constant("all_words"), "Every whitespace separated word, anywhere.")},
                              "How a text query matches.");
        return s::Root("SearchArgs", std::move(object)).define("TextMode", std::move(mode)).dump();
    }

    static std::expected<SearchArgs, std::string> from_json(const Json& json) {
        if (auto ok = known_fields(json, "struct SearchArgs",
                                   {"query", "mode", "element", "attributes", "sessions", "include_excluded", "limit", "cursor"});
            !ok)
            return std::unexpected(ok.error());
        SearchArgs a;
        LOA_ARG(a.query, contracts::args::optional_string(json, "query"));
        if (const auto* mode = json.find("mode")) {
            const auto* str = mode->as_string();
            if (!str) return invalid(*mode, "enum TextMode");
            if (*str != "phrase" && *str != "all_words")
                return std::unexpected("unknown variant `" + *str + "`, expected `phrase` or `all_words`");
            a.mode = *str == "phrase" ? TextMode::Phrase : TextMode::AllWords;
        }
        LOA_ARG(a.element, contracts::args::optional_string(json, "element"));
        if (const auto* attrs = json.find("attributes")) {
            if (!attrs->as_object()) return invalid(*attrs, "a map");
            for (const auto& [key, value] : *attrs->as_object()) {
                if (!value.is_null() && !value.as_string()) return invalid(value, "a string");
                a.attributes.insert_or_assign(key, value.is_null() ? std::nullopt : std::optional(*value.as_string()));
            }
        }
        if (const auto* v = json.find("sessions"); v && !v->is_null()) {
            if (!v->as_array()) return invalid(*v, "a sequence");
            a.sessions.emplace();
            for (const auto& item : *v->as_array()) {
                if (!item.as_string()) return invalid(item, "a string");
                a.sessions->push_back(*item.as_string());
            }
        }
        LOA_ARG(a.include_excluded, contracts::args::optional_bool(json, "include_excluded"));
        LOA_ARG(a.limit, contracts::args::optional_u64(json, "limit"));
        LOA_ARG(a.cursor, contracts::args::optional_string(json, "cursor"));
        return a;
    }
};

struct ReadArgs {
    std::string session;
    std::optional<std::uint64_t> node;
    std::size_t offset = 0;
    std::optional<std::uint64_t> max_bytes;

    static std::string schema() {
        auto object =
            s::Object()
                .description("Read arguments.")
                .property("session", s::describe(s::string(), "Session id from a search hit or digest."))
                .property("node",
                          s::describe(s::range(s::nullable(s::unsigned_integer("uint64")), 1),
                                      "Node id from a search hit or digest pointer. Omit for the whole session."),
                          false)
                .property("offset", s::describe(s::with_default(s::unsigned_integer("uint"), 0), "next_offset of the previous page."), false)
                .property("max_bytes", s::range(s::nullable(s::unsigned_integer("uint")), 1, 32000), false)
                .deny_unknown_fields();
        return s::Root("ReadArgs", std::move(object)).dump();
    }

    static std::expected<ReadArgs, std::string> from_json(const Json& json) {
        if (auto ok = known_fields(json, "struct ReadArgs", {"session", "node", "offset", "max_bytes"}); !ok)
            return std::unexpected(ok.error());
        ReadArgs a;
        LOA_ARG(a.session, contracts::args::string(json, "session"));
        LOA_ARG(a.node, contracts::args::optional_u64(json, "node"));
        if (const auto* offset = json.find("offset")) {
            auto n = offset->as_u64();
            if (!n) return invalid(*offset, "usize");
            a.offset = static_cast<std::size_t>(*n);
        }
        LOA_ARG(a.max_bytes, contracts::args::optional_u64(json, "max_bytes"));
        return a;
    }
};

#undef LOA_ARG

struct Scope {
    std::shared_ptr<const SessionSource> source;
    std::shared_ptr<const Access> access;

    Result<std::string> project_of(std::string_view session) const {
        auto dom = source->load(session);
        if (!dom) return std::unexpected(dom.error());
        if (!*dom) return std::unexpected(Error::session_not_found(std::string(session)));
        auto project = session_project(**dom);
        if (!project) return std::unexpected(Error::arguments("this session is not in a project"));
        return std::move(*project);
    }
};

Json opt(const std::optional<std::string>& v) { return v ? Json(*v) : Json(nullptr); }

class ProjectSearch final : public contracts::Tool<SearchArgs> {
  public:
    explicit ProjectSearch(Scope scope) : scope_(std::move(scope)) {}
    [[nodiscard]] std::string_view name() const override { return PROJECT_SEARCH; }
    [[nodiscard]] std::string_view description() const override {
        return "Search the other sessions of this project by text or element type (decisions, calls, messages, todos, ...). "
               "Returns hits with session id, node id, a snippet and where the node sits. Read a hit with project_read.";
    }

    [[nodiscard]] contracts::Awaitable<contracts::ToolResult> run(const contracts::CallCtx& ctx, SearchArgs args) const override {
        auto page = execute(ctx.session_id, std::move(args));
        if (!page) co_return std::unexpected(page.error().to_string());
        json::Array hits;
        for (const auto& h : page->hits)
            hits.emplace_back(json::Object{{"session", h.session},
                                           {"session_title", opt(h.session_title)},
                                           {"node", h.node.value},
                                           {"element", core::as_str(h.kind)},
                                           {"snippet", h.snippet},
                                           {"path", h.path}});
        const json::Object out{{"total", static_cast<std::uint64_t>(page->total)}, {"hits", std::move(hits)}, {"next_cursor", opt(page->next_cursor)}};
        co_return contracts::ToolOutput::text(json::dump(out));
    }

  private:
    Result<SearchPage> execute(const std::string& caller, SearchArgs args) const {
        auto project = scope_.project_of(caller);
        if (!project) return std::unexpected(project.error());
        std::optional<ElementKind> kind;
        if (args.element) {
            kind = core::parse<ElementKind>(*args.element);
            if (!kind) return std::unexpected(Error::arguments("unknown element `" + *args.element + "`"));
        }
        // The caller's own session is left out unless `sessions` names it.
        const bool listed = args.sessions && std::ranges::find(*args.sessions, caller) != args.sessions->end();
        SearchQuery query{std::move(args.query), args.mode, kind, {}, std::move(args.sessions),
                          listed ? std::nullopt : std::optional(caller), args.include_excluded.value_or(false),
                          static_cast<std::size_t>(args.limit.value_or(0)), std::move(args.cursor)};
        for (auto& [name, value] : args.attributes) query.attrs.push_back(AttrFilter{name, value});
        return search(*scope_.source, *scope_.access, *project, query);
    }

    Scope scope_;
};

class ProjectRead final : public contracts::Tool<ReadArgs> {
  public:
    explicit ProjectRead(Scope scope) : scope_(std::move(scope)) {}
    [[nodiscard]] std::string_view name() const override { return PROJECT_READ; }
    [[nodiscard]] std::string_view description() const override {
        return "Read the full record behind a project_search hit or a digest pointer: the element and everything inside it, in pages.";
    }

    [[nodiscard]] contracts::Awaitable<contracts::ToolResult> run(const contracts::CallCtx& ctx, ReadArgs args) const override {
        ReadRequest request{std::move(args.session), args.node ? std::optional(core::NodeId{*args.node}) : std::nullopt, args.offset,
                            static_cast<std::size_t>(args.max_bytes.value_or(0))};
        auto project = scope_.project_of(ctx.session_id);
        if (!project) co_return std::unexpected(project.error().to_string());
        auto page = read_subtree(*scope_.source, *scope_.access, *project, request);
        if (!page) co_return std::unexpected(page.error().to_string());
        std::string out = "session " + page->session + " node " + core::to_string(page->node) + " (bytes " +
                          std::to_string(page->offset) + ".." + std::to_string(page->offset + page->text.size()) + " of " +
                          std::to_string(page->total_bytes) + ")\n" + page->text;
        if (page->next_offset) out += "\n[more: call project_read with offset=" + std::to_string(*page->next_offset) + "]\n";
        co_return contracts::ToolOutput::text(std::move(out));
    }

  private:
    Scope scope_;
};

} // namespace

std::shared_ptr<contracts::ToolSet> tool_set(std::shared_ptr<const SessionSource> source, std::shared_ptr<const Access> access) {
    const Scope scope{std::move(source), std::move(access)};
    auto set = std::make_shared<contracts::ToolSet>();
    set->add(std::make_shared<ProjectSearch>(scope));
    set->add(std::make_shared<ProjectRead>(scope));
    return set;
}

} // namespace loa::projects
