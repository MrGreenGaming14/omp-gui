// `project_search` / `project_read`: matching nodes across a project's sessions and paged subtree reads.

#include <algorithm>
#include <asio/awaitable.hpp>
#include <ranges>
#include <charconv>
#include <cmath>

#include "internal.hpp"
#include "loa/core/schema.hpp"
#include "loa/runtime/text.hpp"

namespace loa::projects {
namespace attr = core::attr;
namespace json = runtime::json;
using core::ElementKind;
using runtime::text::clip;

namespace {
constexpr std::size_t BEFORE = 60, AFTER = 120;

std::vector<std::string_view> strings(const core::Value& v) {
    std::vector<std::string_view> out;
    if (auto s = v.as_str()) out.push_back(*s);
    for (auto s : v.str_items()) out.push_back(s);
    return out;
}

std::string render_value(const core::Value& value) {
    return std::visit(
        [](const auto& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>) return v ? "true" : "false";
            else if constexpr (std::is_same_v<T, std::int64_t>) return std::to_string(v);
            else if constexpr (std::is_same_v<T, double>) return json::dump(json::Value(v));
            else if constexpr (std::is_same_v<T, std::string>) return v.empty() || v.find_first_of(" \t\r\n") != std::string::npos ? json::dump(json::Value(v)) : v;
            else if constexpr (std::is_same_v<T, core::Value::Bytes>) return "<" + std::to_string(v.size()) + " bytes>";
            else {
                std::string out = "[";
                for (std::size_t i = 0; i < v.size(); ++i) out += (i ? ", " : "") + render_value(v[i]);
                return out + "]";
            }
        },
        value.variant());
}

std::string label(const core::Node& n) {
    std::optional<std::string_view> detail;
    if (n.kind == ElementKind::Session) detail = n.str_attr(attr::TITLE).or_else([&] { return n.str_attr(attr::ID); });
    else if (n.kind == ElementKind::Message) detail = n.str_attr(attr::ROLE);
    else if (n.kind == ElementKind::Call) detail = n.str_attr(attr::TOOL);
    else if (n.kind == ElementKind::Decision || n.kind == ElementKind::Job) detail = n.str_attr(attr::KIND);
    return std::string(core::as_str(n.kind)) + (detail ? " " + text::one_line(clip(*detail, 60)) : "") + " #" + core::to_string(n.id);
}

// A snippet around the first needle found in `field`, when every needle was found by now.
struct Matcher {
    std::vector<std::string> needles;
    const SearchQuery& q;

    std::optional<std::string> matches(const core::Dom& dom, const core::Node& node) const {
        if (q.kind && *q.kind != node.kind) return std::nullopt;
        std::string prefix;
        for (const auto& [name, want] : q.attrs) {
            const auto* value = node.attr(name);
            if (!value || (want && std::ranges::none_of(strings(*value), [&](auto v) { return text::lower(v).find(text::lower(*want)) != std::string::npos; })))
                return std::nullopt;
            prefix += name + "=" + render_value(*value) + " ";
        }
        if (needles.empty()) {
            auto shown = text::trim(node.text).empty() ? node.str_attr(attr::TITLE).value_or("") : text::trim(node.text);
            auto snippet = prefix + text::one_line(clip(shown, BEFORE + AFTER));
            return text::trim(snippet).empty() ? std::string() : std::string(snippet.substr(0, snippet.find_last_not_of(' ') + 1));
        }
        std::vector<bool> found(needles.size());
        std::optional<std::string> snippet;
        auto check = [&](std::string_view field) {
            std::string folded;
            std::vector<std::size_t> origin; // byte in `field` of each folded byte
            for (std::size_t i = 0; i < field.size();) {
                const std::size_t at = i;
                text::decode(field, i);
                folded += text::lower(field.substr(at, i - at));
                origin.resize(folded.size(), at);
            }
            origin.push_back(field.size());
            for (std::size_t k = 0; k < needles.size(); ++k) {
                const auto at = folded.find(needles[k]);
                if (at == std::string::npos) continue;
                found[k] = true;
                if (snippet) continue;
                const auto s = origin[at], e = origin[std::min(at + needles[k].size(), origin.size() - 1)];
                const auto from = runtime::text::floor_boundary(field, s > BEFORE ? s - BEFORE : 0), to = runtime::text::ceil_boundary(field, std::min(e + AFTER, field.size()));
                snippet = (from > 0 ? "…" : "") + text::one_line(field.substr(from, to - from)) + (to < field.size() ? "…" : "");
            }
            return std::ranges::all_of(found, std::identity{});
        };
        std::vector<const core::Node*> scope{&node};
        if (q.kind)
            for (const auto& n : dom.descendants(node.id)) scope.push_back(&n);
        for (const auto* n : scope) {
            if (check(n->text)) return prefix + snippet.value_or("");
            for (const auto& [_, value] : n->attrs)
                for (auto s : strings(value))
                    if (check(s)) return prefix + snippet.value_or("");
        }
        return std::nullopt;
    }
};

std::string render_subtree(const core::Dom& dom, core::NodeId node) {
    std::string out;
    const auto base = dom.ancestors(node).size();
    for (const auto& n : dom.descendants(node)) {
        const std::string indent(2 * (dom.ancestors(n.id).size() - base), ' ');
        out += indent + std::string(core::as_str(n.kind)) + " #" + core::to_string(n.id);
        for (const auto& [name, value] : n.attrs) out += " " + name + "=" + render_value(value);
        out += "\n";
        for (std::size_t at = 0; at < n.text.size();) {
            auto nl = std::min(n.text.find('\n', at), n.text.size());
            auto line = std::string_view(n.text).substr(at, nl - at);
            out += indent + "  " + std::string(line.ends_with('\r') ? line.substr(0, line.size() - 1) : line) + "\n";
            at = nl + 1;
        }
    }
    return out;
}
} // namespace

Result<SearchPage> Service::search(std::string_view project, const SearchQuery& q) const {
    Matcher m{{}, q};
    if (auto t = q.text ? text::trim(*q.text) : std::string_view(); !t.empty()) {
        if (q.mode == TextMode::Phrase) m.needles.push_back(text::lower(t));
        else
            for (std::size_t i = 0; (i = t.find_first_not_of(" \t\r\n", i)) != t.npos;) {
                auto e = std::min(t.find_first_of(" \t\r\n", i), t.size());
                m.needles.push_back(text::lower(t.substr(i, e - i)));
                i = e;
            }
    }
    if (m.needles.empty() && !q.kind && q.attrs.empty()) return fail(Errc::invalid_argument, "give a text query, an element type or an attribute");
    std::size_t skip = 0;
    if (q.cursor && std::from_chars(q.cursor->data(), q.cursor->data() + q.cursor->size(), skip).ptr != q.cursor->data() + q.cursor->size())
        return fail(Errc::invalid_argument, "bad cursor `" + *q.cursor + "`");
    const std::size_t limit = q.limit == 0 ? 20 : std::min<std::size_t>(q.limit, 100);
    auto sessions = inner_->sessions_of(project);
    if (!sessions) return std::unexpected(sessions.error());
    SearchPage page;
    for (const auto& [info, dom] : *sessions) {
        if ((q.sessions && std::ranges::find(*q.sessions, info.id) == q.sessions->end()) || q.skip_session == info.id) continue;
        if (!q.include_excluded && is_excluded(*dom)) continue;
        for (const auto& node : dom->iter()) {
            auto snippet = m.matches(*dom, node);
            if (!snippet || ++page.total <= skip || page.hits.size() >= limit) continue;
            std::string path;
            for (const auto* a : std::views::reverse(dom->ancestors(node.id))) path += (path.empty() ? "" : " > ") + label(*a);
            page.hits.push_back({info.id, info.title, node.id, node.kind, std::move(*snippet), std::move(path)});
        }
    }
    if (skip + page.hits.size() < page.total) page.next_cursor = std::to_string(skip + page.hits.size());
    return page;
}

Result<ReadPage> Service::read(std::string_view project, std::string_view session, std::optional<core::NodeId> node, std::size_t offset,
                               std::size_t max_bytes) const {
    auto sessions = inner_->sessions_of(project);
    if (!sessions) return std::unexpected(sessions.error());
    auto it = std::ranges::find_if(*sessions, [&](const auto& s) { return s.first.id == session; });
    // Missing and in another project are not told apart.
    if (it == sessions->end() || !it->second->root()) return fail(Errc::not_found, "no session " + std::string(session) + " in this project");
    const auto& dom = *it->second;
    const auto id = node.value_or(dom.root()->id);
    if (!dom.contains(id)) return fail(Errc::not_found, "session " + std::string(session) + " has no node " + core::to_string(id));
    const auto text = render_subtree(dom, id);
    const auto page = runtime::text::Paginator{8'000, 32'000}.bytes(text, offset, max_bytes);
    return ReadPage{std::string(session), id, text.substr(page.range.start, page.range.size()), page.range.start, page.next, text.size()};
}

// ---- tools ----

namespace {
struct SearchArgs {
    std::optional<std::string> query, element, cursor;
    std::string mode = "phrase";
    std::map<std::string, std::optional<std::string>> attributes;
    std::optional<std::vector<std::string>> sessions;
    bool include_excluded = false;
    std::optional<std::uint64_t> limit;
};
LOA_FIELDS(SearchArgs) {
    f("query", s.query);
    f("mode", s.mode);
    f("element", s.element);
    f("attributes", s.attributes);
    f("sessions", s.sessions);
    f("include_excluded", s.include_excluded);
    f("limit", s.limit);
    f("cursor", s.cursor);
}
struct ReadArgs {
    std::string session;
    std::optional<std::uint64_t> node, max_bytes;
    std::uint64_t offset = 0;
};
LOA_FIELDS(ReadArgs) {
    f("session", s.session, settings::Required);
    f("node", s.node);
    f("offset", s.offset);
    f("max_bytes", s.max_bytes);
}

constexpr std::string_view SEARCH_SCHEMA = R"({"type":"object","additionalProperties":false,"properties":{
"query":{"type":["string","null"],"description":"Text to find, case insensitive."},
"mode":{"enum":["phrase","all_words"],"description":"phrase: the whole query as written. all_words: every word, anywhere."},
"element":{"type":["string","null"],"description":"Only elements of this type (message, call, decision, todo, ...). The query then matches anywhere inside the element, e.g. element=call with a file path finds every call that touched it."},
"attributes":{"type":"object","additionalProperties":{"type":["string","null"]},"description":"Attributes the element must have. A string matches part of the value; null only requires the attribute, e.g. {\"answer\": null} on decisions."},
"sessions":{"type":["array","null"],"items":{"type":"string"},"description":"Only these session ids. List this chat's own id to search it too."},
"include_excluded":{"type":"boolean","description":"Also search sessions excluded from project context."},
"limit":{"type":["integer","null"],"minimum":1,"maximum":100},
"cursor":{"type":["string","null"],"description":"next_cursor of the previous page."}}})";
constexpr std::string_view READ_SCHEMA = R"({"type":"object","additionalProperties":false,"required":["session"],"properties":{
"session":{"type":"string","description":"Session id from a search hit or digest."},
"node":{"type":["integer","null"],"minimum":1,"description":"Node id from a search hit or digest pointer. Omit for the whole session."},
"offset":{"type":"integer","minimum":0,"description":"next_offset of the previous page."},
"max_bytes":{"type":["integer","null"],"minimum":1,"maximum":32000}}})";

// A tool whose JSON arguments go to `run` with the caller's project.
class ProjectTool final : public contracts::DynTool {
  public:
    using Run = std::function<Result<std::string>(const std::string& caller, const std::string& project, const json::Value& args)>;
    ProjectTool(const Service::Inner* inner, contracts::HostToolSpec spec, Run run) : inner_(inner), spec_(std::move(spec)), run_(std::move(run)) {}
    contracts::HostToolSpec spec() const override { return spec_; }
    contracts::Awaitable<contracts::ToolResult> call(const contracts::CallCtx& ctx, json::Value args) const override {
        auto dom = inner_->load(ctx.session_id);
        auto project = dom && *dom ? project_of(**dom) : std::nullopt;
        if (!project) return contracts::ready(std::unexpected(std::string("this session is not in a project")));
        auto out = run_(ctx.session_id, *project, args);
        return contracts::ready(out ? contracts::ToolResult(contracts::ToolOutput::text(std::move(*out))) : std::unexpected(out.error().msg));
    }

  private:
    const Service::Inner* inner_;
    contracts::HostToolSpec spec_;
    Run run_;
};
} // namespace

std::shared_ptr<contracts::ToolSet> Service::tools() const {
    auto set = std::make_shared<contracts::ToolSet>();
    set->add(std::make_shared<ProjectTool>(
        inner_.get(),
        contracts::HostToolSpec{std::string(PROJECT_SEARCH),
                                "Search the other sessions of this project by text or element type (decisions, calls, messages, todos, ...). Returns "
                                "hits with session id, node id, a snippet and where the node sits. Read a hit with project_read.",
                                std::string(SEARCH_SCHEMA)},
        [this](const std::string& caller, const std::string& project, const json::Value& j) -> Result<std::string> {
            auto a = settings::from_json<SearchArgs>(j);
            if (!a) return fail(Errc::invalid_argument, "invalid arguments for `project_search`: " + a.error().msg);
            auto kind = a->element ? core::parse<ElementKind>(*a->element) : std::nullopt;
            if (a->element && !kind) return fail(Errc::invalid_argument, "unknown element `" + *a->element + "`");
            if (a->mode != "phrase" && a->mode != "all_words") return fail(Errc::invalid_argument, "unknown mode `" + a->mode + "`");
            const bool listed = a->sessions && std::ranges::find(*a->sessions, caller) != a->sessions->end();
            SearchQuery q{a->query, a->mode == "phrase" ? TextMode::Phrase : TextMode::AllWords, kind, {a->attributes.begin(), a->attributes.end()},
                          a->sessions, listed ? std::nullopt : std::optional(caller), a->include_excluded, static_cast<std::size_t>(a->limit.value_or(0)), a->cursor};
            auto page = search(project, q);
            if (!page) return std::unexpected(page.error());
            json::Array hits;
            for (const auto& h : page->hits)
                hits.emplace_back(json::Object{{"session", h.session}, {"session_title", h.session_title ? json::Value(*h.session_title) : json::Value()},
                                               {"node", h.node.value}, {"element", core::as_str(h.kind)}, {"snippet", h.snippet}, {"path", h.path}});
            return json::dump(json::Object{{"total", static_cast<std::uint64_t>(page->total)}, {"hits", std::move(hits)},
                                           {"next_cursor", page->next_cursor ? json::Value(*page->next_cursor) : json::Value()}});
        }));
    set->add(std::make_shared<ProjectTool>(
        inner_.get(),
        contracts::HostToolSpec{std::string(PROJECT_READ),
                                "Read the full record behind a project_search hit or a digest pointer: the element and everything inside it, in pages.",
                                std::string(READ_SCHEMA)},
        [this](const std::string&, const std::string& project, const json::Value& j) -> Result<std::string> {
            auto a = settings::from_json<ReadArgs>(j);
            if (!a) return fail(Errc::invalid_argument, "invalid arguments for `project_read`: " + a.error().msg);
            auto page = read(project, a->session, a->node ? std::optional(core::NodeId{*a->node}) : std::nullopt, a->offset, a->max_bytes.value_or(0));
            if (!page) return std::unexpected(page.error());
            std::string out = "session " + page->session + " node " + core::to_string(page->node) + " (bytes " + std::to_string(page->offset) + ".." +
                              std::to_string(page->offset + page->text.size()) + " of " + std::to_string(page->total_bytes) + ")\n" + page->text;
            if (page->next_offset) out += "\n[more: call project_read with offset=" + std::to_string(*page->next_offset) + "]\n";
            return out;
        }));
    return set;
}

} // namespace loa::projects
