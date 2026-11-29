#include <algorithm>
#include <array>
#include <asio/awaitable.hpp>
#include <cmath>
#include <limits>
#include <unordered_map>

#include "loa/projects/projects.hpp"
#include "loa/runtime/log.hpp"

namespace loa::projects {

namespace attr = core::attr;
namespace json = runtime::json;
using K = core::ElementKind;
using core::Node;
using core::Value;
using runtime::text::clip;
using runtime::text::clip_marked;
using settings::DigestContent;
using settings::FileNote;

namespace {

const Node* digest_node(const core::Dom& dom) {
    const auto* root = dom.root();
    if (!root) return nullptr;
    auto digests = dom.children_of_kind(root->id, K::Digest);
    return digests.empty() ? nullptr : digests.back();
}

std::uint64_t uint(const Node& node, std::string_view name) {
    return static_cast<std::uint64_t>(std::max<std::int64_t>(node.int_attr(name).value_or(0), 0));
}

bool is_stale(const core::Dom& dom, const Node& node) {
    if (node.bool_attr(attr::STALE) == true) return true;
    const auto seq = uint(node, attr::SOURCE_SEQ), own = uint(node, OWN_PATCHES);
    constexpr auto MAX = std::numeric_limits<std::uint64_t>::max();
    return dom.seq() > (seq > MAX - own ? MAX : seq + own);
}

Value int_value(std::uint64_t n) {
    return Value(static_cast<std::int64_t>(std::min<std::uint64_t>(n, std::numeric_limits<std::int64_t>::max())));
}

Value strings(const std::vector<std::string>& items) { return Value(Value::List(items.begin(), items.end())); }

std::string join(const std::vector<std::string>& items, std::string_view sep) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) out += (i ? std::string(sep) : "") + items[i];
    return out;
}

} // namespace

std::optional<Digest> digest_of(const core::Dom& dom) {
    const auto* node = digest_node(dom);
    if (!node) return std::nullopt;
    const auto list = [&](std::string_view name) {
        std::vector<std::string> out;
        if (const auto* v = node->attr(name))
            for (auto s : v->str_items()) out.emplace_back(s);
        return out;
    };
    DigestContent content{node->text, list(attr::DECISIONS), {}, list(attr::OPEN_ITEMS), {}};
    for (const auto& f : list(attr::FILES)) content.files.push_back(FileNote::parse(f));
    if (const auto* v = node->attr(attr::POINTERS))
        if (auto items = v->as_list())
            for (const auto& item : *items)
                if (auto id = item.as_int()) content.pointers.push_back(core::NodeId{static_cast<std::uint64_t>(std::max<std::int64_t>(*id, 0))});
    std::optional<std::string> model;
    if (auto m = node->str_attr(attr::MODEL)) model = std::string(*m);
    return Digest{node->id, std::move(content), uint(*node, attr::SOURCE_SEQ), is_stale(dom, *node), std::move(model)};
}

settings::DigestState digest_state(const core::Dom& dom) {
    const auto* node = digest_node(dom);
    if (!node) return settings::DigestState::Missing;
    return is_stale(dom, *node) ? settings::DigestState::Stale : settings::DigestState::Fresh;
}

std::vector<core::Draft> write_drafts(const core::Dom& dom, const DigestContent& content, std::uint64_t source_seq,
                                      std::optional<std::string_view> model, std::int64_t created) {
    const auto* root = dom.root();
    if (!root) return {};
    std::vector<core::Draft> drafts;
    for (const auto* d : dom.children_of_kind(root->id, K::Digest)) drafts.push_back(core::Draft::remove(d->id));
    std::vector<std::string> files;
    for (const auto& f : content.files) files.push_back(f.encode());
    Value::List pointers;
    for (const auto& p : content.pointers) pointers.push_back(int_value(p.value));
    core::Attrs attrs;
    const auto set = [&](std::string_view name, Value value) { attrs.insert_or_assign(std::string(name), std::move(value)); };
    set(attr::SOURCE_SEQ, int_value(source_seq));
    set(OWN_PATCHES, int_value(drafts.size() + 1));
    set(attr::DECISIONS, strings(content.decisions));
    set(attr::FILES, strings(files));
    set(attr::OPEN_ITEMS, strings(content.open_items));
    set(attr::POINTERS, Value(std::move(pointers)));
    set(attr::CREATED, Value(created));
    if (model) set(attr::MODEL, Value(*model));
    drafts.push_back(core::Draft::insert(root->id, K::Digest, std::move(attrs), content.summary));
    return drafts;
}

std::optional<core::Draft> mark_stale_draft(const core::Dom& dom) {
    const auto* node = digest_node(dom);
    if (!node || node->bool_attr(attr::STALE) == true) return std::nullopt;
    return core::Draft::set(node->id, std::string(attr::STALE), true);
}

// ---- digest prompt and answer

namespace {

constexpr std::string_view INSTRUCTIONS =
    R"(You write the digest of one coding session, so other sessions in the same project know what it did.
Answer with exactly one JSON object and nothing else, in this shape:
{"summary": "two or three sentences on what the session did",
 "decisions": ["each decision that was made, one short line"],
 "files": [{"path": "a file the session read or changed", "note": "one line on what happened to it"}],
 "open_items": ["unfinished todos and unanswered questions"],
 "pointers": ["labels like T3 of the turns the digest is based on"]}
Every key is required; use [] when there is nothing. Pointers must be labels that appear below.
)";

template <typename E>
std::optional<E> parsed_attr(const Node& node, std::string_view name) {
    auto value = node.str_attr(name);
    return value ? core::parse<E>(*value) : std::nullopt;
}

void render_open_items(const core::Dom& dom, const Node& root, const PromptLimits& limits, std::string& out) {
    std::vector<const Node*> todos, waiting;
    for (const auto& n : dom.descendants(root.id)) {
        if (n.kind == K::Todo) {
            auto state = parsed_attr<core::TodoState>(n, attr::STATE);
            if (!state || *state == core::TodoState::Pending || *state == core::TodoState::InProgress) todos.push_back(&n);
        } else if (n.kind == K::Decision && parsed_attr<core::DecisionStatus>(n, attr::STATUS) == core::DecisionStatus::Waiting) {
            waiting.push_back(&n);
        }
    }
    if (!todos.empty() || !waiting.empty()) out += "\n## Open\n";
    for (const auto* n : todos) out += "- todo: " + std::string(clip(n->text, limits.brief_chars)) + "\n";
    for (const auto* n : waiting)
        out += "- waiting for an answer: " +
               std::string(clip(n->str_attr(attr::TITLE).value_or(std::string_view(n->text)), limits.brief_chars)) + "\n";
}

void render_decision(const Node& decision, std::size_t max, std::string& out) {
    std::vector<std::string> answer;
    if (const auto* a = decision.attr(attr::ANSWER))
        for (auto s : a->str_items()) answer.emplace_back(s);
    const auto what = decision.str_attr(attr::TITLE).value_or(std::string_view(decision.text));
    out += "Decision (" + std::string(decision.str_attr(attr::KIND).value_or("decision")) + "): " +
           std::string(clip(text::trim(what), max)) + " -> " + (answer.empty() ? "unanswered" : join(answer, ", ")) + "\n";
}

void render_call(const core::Dom& dom, const Node& call, const PromptLimits& limits, std::string& out) {
    out += "Tool " + std::string(call.str_attr(attr::TOOL).value_or("tool"));
    if (auto title = call.str_attr(attr::TITLE)) out += " (" + std::string(clip(*title, 120)) + ")";
    if (parsed_attr<core::CallStatus>(call, attr::STATUS) == core::CallStatus::Error) out += " [error]";
    out.push_back('\n');
    for (const auto* child : dom.children(call.id)) {
        if (child->kind == K::Decision) render_decision(*child, limits.tool_chars, out);
        if (child->kind != K::Input && child->kind != K::Result) continue;
        out += std::string(child->kind == K::Input ? "  input: " : "  result: ") +
               clip_marked(text::trim(child->text), limits.tool_chars) + "\n";
    }
}

std::string render_turn(const core::Dom& dom, const Node& turn, std::size_t label, bool full, const PromptLimits& limits) {
    std::string out = "\n### T" + std::to_string(label) + (full ? "" : " (abbreviated)") + "\n";
    const auto message_chars = full ? limits.message_chars : limits.brief_chars;
    std::vector<std::string> tools;
    for (const auto* node : dom.children(turn.id)) {
        if (node->kind == K::Message) {
            if (parsed_attr<core::MessageKind>(*node, attr::KIND) == core::MessageKind::Thinking) continue;
            const auto role = parsed_attr<core::Role>(*node, attr::ROLE);
            const char* who = role == core::Role::User ? "User" : role == core::Role::Assistant ? "Assistant" : "System";
            out += std::string(who) + ": " + clip_marked(text::trim(node->text), message_chars) + "\n";
        } else if (node->kind == K::Call && full) {
            render_call(dom, *node, limits, out);
        } else if (node->kind == K::Call) {
            const auto tool = std::string(node->str_attr(attr::TOOL).value_or("tool"));
            auto title = node->str_attr(attr::TITLE);
            tools.push_back(title ? tool + " (" + std::string(clip(*title, 80)) + ")" : tool);
        } else if (node->kind == K::Decision) {
            render_decision(*node, message_chars, out);
        }
    }
    if (!tools.empty()) out += "Tools: " + join(tools, ", ") + "\n";
    return out;
}

// serde's name for an unexpected JSON value.
std::string json_type(const json::Value& v) {
    if (v.is_null()) return "null";
    if (v.is_bool()) return "boolean";
    if (v.is_number()) return "number";
    if (v.is_string()) return "string";
    return v.is_array() ? "sequence" : "map";
}

std::unexpected<std::string> invalid(const json::Value& v, std::string_view expected) {
    return std::unexpected("invalid type: " + json_type(v) + ", expected " + std::string(expected));
}

std::expected<std::string, std::string> need_string(const json::Value& obj, std::string_view key) {
    const auto* v = obj.find(key);
    if (!v) return std::unexpected("missing field `" + std::string(key) + "`");
    if (const auto* s = v->as_string()) return *s;
    return invalid(*v, "a string");
}

// The array's trimmed, non-blank strings when `lines`.
std::expected<std::vector<std::string>, std::string> need_strings(const json::Value& obj, std::string_view key, bool lines) {
    const auto* v = obj.find(key);
    if (!v) return std::unexpected("missing field `" + std::string(key) + "`");
    if (!v->as_array()) return invalid(*v, "a sequence");
    std::vector<std::string> out;
    for (const auto& item : *v->as_array()) {
        if (!item.as_string()) return invalid(item, "a string");
        if (!lines) out.push_back(*item.as_string());
        else if (auto t = text::trim(*item.as_string()); !t.empty()) out.emplace_back(t);
    }
    return out;
}

// The answer's file notes, still untrimmed.
std::expected<std::vector<FileNote>, std::string> need_files(const json::Value& v) {
    const auto* files = v.find("files");
    if (!files) return std::unexpected("missing field `files`");
    if (!files->is_array()) return invalid(*files, "a sequence");
    std::vector<FileNote> notes;
    for (const auto& f : *files->as_array()) {
        if (!f.is_object()) return invalid(f, "struct FileNote");
        auto path = need_string(f, "path");
        if (!path) return std::unexpected(path.error());
        std::string note;
        if (const auto* n = f.find("note")) {
            if (!n->as_string()) return invalid(*n, "a string");
            note = *n->as_string();
        }
        notes.push_back(FileNote{std::move(*path), std::move(note)});
    }
    return notes;
}

} // namespace

Result<DigestPrompt> build_prompt(const core::Dom& dom, const PromptLimits& limits) {
    const auto* root = dom.root();
    const auto turns = root ? dom.children_of_kind(root->id, K::Turn) : std::vector<const Node*>{};
    if (turns.empty()) return std::unexpected(Error::nothing_to_digest());
    std::string out = "\n# Session\n";
    if (auto title = root->str_attr(attr::TITLE)) out += "Title: " + std::string(clip(*title, limits.brief_chars)) + "\n";
    render_open_items(dom, *root, limits, out);
    if (auto compactions = dom.children_of_kind(root->id, K::Compaction); !compactions.empty())
        out += "\n## Earlier summary\n" + clip_marked(compactions.back()->text, limits.message_chars) + "\n";
    // Newest first until the budget runs out, then emitted oldest first.
    std::vector<std::string> sections;
    std::size_t used = 0;
    for (std::size_t age = 0; age < turns.size(); ++age) {
        const std::size_t i = turns.size() - 1 - age;
        auto section = render_turn(dom, *turns[i], i + 1, age < limits.full_turns, limits);
        const auto room = limits.max_chars > used ? limits.max_chars - used : 0;
        if (section.size() > room) {
            if (sections.empty()) sections.push_back(clip_marked(section, room));
            break;
        }
        used += section.size();
        sections.push_back(std::move(section));
    }
    out += "\n## Turns\n";
    if (const auto omitted = turns.size() - sections.size(); omitted > 0)
        out += "[" + std::to_string(omitted) + " earlier turns omitted]\n";
    for (auto it = sections.rbegin(); it != sections.rend(); ++it) out += *it;
    DigestPrompt prompt{std::move(out), {}, dom.seq()};
    for (const auto* t : turns) prompt.labels.push_back(t->id);
    return prompt;
}

Result<DigestContent> parse_answer(std::string_view answer_text, const DigestPrompt& prompt) {
    const auto bad = [](std::string why) { return std::unexpected(Error::invalid_answer(std::move(why))); };
    const auto start = answer_text.find('{');
    const auto end = answer_text.rfind('}');
    if (start == std::string_view::npos || end == std::string_view::npos || start >= end)
        return bad("no JSON object in the answer");
    auto parsed = json::parse(answer_text.substr(start, end - start + 1));
    if (!parsed) return bad(parsed.error().message());
    const auto& v = *parsed;
    if (!v.is_object()) return bad(invalid(v, "struct Answer").error());
    auto summary = need_string(v, "summary");
    if (!summary) return bad(summary.error());
    auto decisions = need_strings(v, "decisions", true);
    if (!decisions) return bad(decisions.error());
    auto files = need_files(v);
    if (!files) return bad(files.error());
    auto open_items = need_strings(v, "open_items", true);
    if (!open_items) return bad(open_items.error());
    auto pointers = need_strings(v, "pointers", false);
    if (!pointers) return bad(pointers.error());

    DigestContent content{std::string(text::trim(*summary)), std::move(*decisions), {}, std::move(*open_items), {}};
    if (content.summary.empty()) return bad("empty summary");
    for (auto& f : *files) {
        const auto path = text::trim(f.path);
        if (path.empty()) return bad("a file entry has an empty path");
        content.files.push_back(FileNote{std::string(path), std::string(text::trim(f.note))});
    }
    for (const auto& raw : *pointers) {
        const auto label = text::trim(raw);
        std::optional<core::NodeId> id;
        if (!label.empty() && (label[0] == 'T' || label[0] == 't'))
            if (auto n = text::parse_usize(label.substr(1)); n && *n >= 1 && *n <= prompt.labels.size()) id = prompt.labels[*n - 1];
        if (!id) return bad("pointer `" + std::string(label) + "` names no turn");
        if (std::ranges::find(content.pointers, *id) == content.pointers.end()) content.pointers.push_back(*id);
    }
    return content;
}

contracts::Awaitable<Result<BuiltDigest>> Digester::digest(const core::Dom& dom, std::optional<std::string> model) const {
    auto prompt = build_prompt(dom, limits_);
    if (!prompt) co_return std::unexpected(prompt.error());
    auto [summarizer, recorded] = summarizers_->on(model ? std::optional<std::string_view>(*model) : std::nullopt);
    auto answer = co_await summarizer->summarize(std::string(INSTRUCTIONS), prompt->text);
    if (!answer) co_return std::unexpected(Error::summarizer(answer.error()));
    auto content = parse_answer(*answer, *prompt);
    if (!content) co_return std::unexpected(content.error());
    co_return BuiltDigest{std::move(*content), prompt->source_seq, std::move(recorded)};
}

// ---- ranking and context

std::optional<Candidate> Candidate::from_dom(const core::Dom& dom) {
    const auto* root = dom.root();
    auto id = root ? root->str_attr(attr::ID) : std::nullopt;
    auto digest = id ? digest_of(dom) : std::nullopt;
    if (!digest) return std::nullopt;
    std::optional<std::string> title;
    if (auto t = root->str_attr(attr::TITLE)) title = std::string(*t);
    return Candidate{std::string(*id), std::move(title), std::move(*digest), projects::last_active(dom), is_excluded(dom)};
}

std::int64_t last_active(const core::Dom& dom) {
    const auto* root = dom.root();
    if (!root) return 0;
    auto latest = root->int_attr(attr::CREATED).value_or(0);
    for (const auto* t : dom.children_of_kind(root->id, K::Turn))
        for (auto name : {attr::STARTED, attr::ENDED}) latest = std::max(latest, t->int_attr(name).value_or(latest));
    return latest;
}

namespace {

// Lowercase alphanumeric runs of two or more chars, minus English stop words.
std::vector<std::string> words(std::string_view s) {
    static constexpr std::array<std::string_view, 24> STOP = {
        "a", "an", "and", "are", "as", "at", "be", "by", "for", "from", "in", "into", "is", "it", "of", "on", "or", "that",
        "the", "this", "to", "was", "were", "with",
    };
    std::vector<std::string> out;
    std::size_t start = 0, chars = 0;
    for (std::size_t i = 0; i <= s.size();) {
        const std::size_t at = i;
        if (i < s.size() && text::is_alphanumeric(text::decode(s, i))) {
            ++chars;
            continue;
        }
        if (chars >= 2)
            if (auto w = text::to_lowercase(s.substr(start, at - start)); std::ranges::find(STOP, w) == STOP.end()) out.push_back(std::move(w));
        if (at == s.size()) break;
        start = i;
        chars = 0;
    }
    return out;
}

// BM25 (k1 1.2, b 0.75) fitted on the candidates, each divided by the best candidate's score.
std::vector<double> bm25(const std::vector<Candidate>& candidates, const std::vector<std::string>& query) {
    using Counts = std::unordered_map<std::string, std::size_t>;
    std::unordered_map<std::string, Counts> docs;
    for (const auto& c : candidates) {
        Counts counts;
        const auto& d = c.digest.content;
        std::vector<std::string_view> fields{d.summary};
        if (c.title) fields.insert(fields.begin(), *c.title);
        fields.insert(fields.end(), d.decisions.begin(), d.decisions.end());
        fields.insert(fields.end(), d.open_items.begin(), d.open_items.end());
        for (const auto& f : d.files) fields.insert(fields.end(), {f.path, f.note});
        for (auto field : fields)
            for (auto& w : words(field)) ++counts[std::move(w)];
        docs.insert_or_assign(c.session, std::move(counts));
    }
    std::size_t total = 0;
    std::unordered_map<std::string, std::size_t> frequencies;
    for (const auto& [_, doc] : docs)
        for (const auto& [word, n] : doc) {
            total += n;
            ++frequencies[word];
        }
    const auto n = static_cast<double>(docs.size());
    const double avg_len = static_cast<double>(total) / static_cast<double>(std::max<std::size_t>(docs.size(), 1));
    const auto raw = [&](const std::string& session) {
        const auto& doc = docs.at(session);
        double len = 0.0, sum = 0.0;
        for (const auto& [_, count] : doc) len += static_cast<double>(count);
        for (const auto& t : query) {
            auto f = doc.find(t);
            const double tf = f == doc.end() ? 0.0 : static_cast<double>(f->second);
            auto df = frequencies.find(t);
            const double d = df == frequencies.end() ? 0.0 : static_cast<double>(df->second);
            const double idf = df == frequencies.end() ? 0.0 : std::log(1.0 + (n - d + 0.5) / (d + 0.5));
            sum += idf * tf * (1.2 + 1.0) / (tf + 1.2 * (1.0 - 0.75 + 0.75 * len / std::max(avg_len, 1.0)));
        }
        return sum;
    };
    std::vector<double> scores;
    for (const auto& c : candidates) scores.push_back(raw(c.session));
    double best = 0.0;
    for (double s : scores) best = std::max(best, s);
    for (auto& s : scores) s = best > 0.0 ? s / best : 0.0;
    return scores;
}

std::size_t estimate_tokens(std::string_view s) noexcept { return (s.size() + 3) / 4; }

std::string render_digest_section(const Candidate& candidate) {
    const auto& d = candidate.digest.content;
    std::string out = "\n### " + candidate.title.value_or("Untitled session") + " (session `" + candidate.session + "`)\n\n";
    if (candidate.digest.stale) out += "_This digest may be out of date._\n\n";
    out += std::string(text::trim(d.summary)) + "\n";
    std::vector<std::string> files;
    for (const auto& f : d.files) files.push_back("`" + f.path + "`" + (f.note.empty() ? "" : ": " + f.note));
    const std::pair<std::string_view, const std::vector<std::string>*> lists[] = {
        {"Decisions", &d.decisions}, {"Files", &files}, {"Open items", &d.open_items}};
    for (const auto& [heading, items] : lists) {
        if (!items->empty()) out += "\n" + std::string(heading) + ":\n";
        for (const auto& item : *items) out += "- " + item + "\n";
    }
    std::vector<std::string> turns;
    for (const auto& p : d.pointers) turns.push_back(core::to_string(p));
    if (!turns.empty()) out += "\nTurns: " + join(turns, ", ") + "\n";
    return out;
}

std::string render_header(std::string_view project, const settings::ProjectSettings& settings,
                          const std::optional<std::string>& ideas, bool with_digests) {
    std::string out = "# Project context: " + std::string(project) + "\n";
    if (const auto instructions = text::trim(settings.instructions); !instructions.empty())
        out += "\n## Shared instructions\n\n" + std::string(instructions) + "\n";
    if (ideas)
        out += "\n## Ideas and notes\n\nThe user's own development ideas and notes for this project.\n\n" +
               std::string(text::trim(*ideas)) + "\n";
    if (!settings.pinned.empty()) out += "\n## Pinned files\n\n";
    for (const auto& file : settings.pinned) {
        const auto note = file.note ? text::trim(*file.note) : std::string_view{};
        out += "- `" + file.path + "`" + (note.empty() ? "" : ": " + std::string(note)) + "\n";
    }
    if (with_digests)
        out += "\n## Other sessions in this project\n\nDigests of other sessions. Call `project_search` to search "
               "them, and `project_read` with a session id (and a node id from the turns listed) to read the full record.\n";
    return out;
}

} // namespace

std::vector<Ranked> rank_and_pack(std::vector<Candidate> candidates, std::string_view query, const RankParams& params) {
    std::erase_if(candidates, [](const Candidate& c) { return c.excluded; });
    auto q = words(query);
    std::ranges::sort(q);
    q.erase(std::unique(q.begin(), q.end()), q.end());
    const auto relevance = bm25(candidates, q);
    std::vector<Ranked> ranked;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        auto& c = candidates[i];
        // `saturating_sub`, then at least 0.
        std::int64_t age = 0;
        if (__builtin_sub_overflow(params.now, c.last_active, &age))
            age = c.last_active > 0 ? std::numeric_limits<std::int64_t>::min() : std::numeric_limits<std::int64_t>::max();
        const double recency =
            std::pow(0.5, static_cast<double>(std::max<std::int64_t>(age, 0)) / static_cast<double>(std::max<std::int64_t>(params.half_life_ms, 1)));
        const double score = params.relevance_weight * relevance[i] + (1.0 - params.relevance_weight) * recency;
        auto section = render_digest_section(c);
        ranked.push_back(Ranked{std::move(c), score, std::move(section)});
    }
    std::ranges::stable_sort(ranked, [](const Ranked& a, const Ranked& b) {
        if (auto o = std::strong_order(b.score, a.score); o != 0) return o < 0;
        if (a.candidate.last_active != b.candidate.last_active) return a.candidate.last_active > b.candidate.last_active;
        return a.candidate.session < b.candidate.session;
    });
    std::size_t left = params.budget_tokens;
    std::erase_if(ranked, [&](const Ranked& r) {
        const auto tokens = estimate_tokens(r.section);
        if (tokens > left) return true;
        left -= tokens;
        return false;
    });
    return ranked;
}

Result<PackedContext> build_context(const SessionSource& source, const Access& access, const FileSettingsStore& store,
                                    const ContextRequest& request) {
    auto settings = store.load(request.project);
    if (!settings) return std::unexpected(settings.error());
    std::optional<std::string> ideas;
    if (settings->ideas_in_context) {
        auto loaded = store.load_ideas(request.project);
        if (!loaded)
            runtime::log::warn("loa_projects", "leaving unreadable ideas notes out of the project context: project=" +
                                                   std::string(request.project) + " error=" + loaded.error().to_string());
        else if (!text::trim(loaded->text).empty())
            ideas = std::move(loaded->text);
    }
    auto visible = visible_sessions(source, access, request.project);
    if (!visible) return std::unexpected(visible.error());
    std::vector<Candidate> candidates;
    for (const auto& info : *visible) {
        if (request.session == info.id) continue;
        auto dom = source.load(info.id);
        if (!dom) return std::unexpected(dom.error());
        if (*dom)
            if (auto c = Candidate::from_dom(**dom)) candidates.push_back(std::move(*c));
    }
    const auto header = estimate_tokens(render_header(request.project, *settings, ideas, true));
    const auto budget = request.budget_tokens > header ? request.budget_tokens - header : 0;
    auto digests = rank_and_pack(std::move(candidates), request.query, RankParams::make(request.now, budget));
    return PackedContext{std::string(request.project), std::move(*settings), std::move(ideas), std::move(digests)};
}

std::string render_markdown(const PackedContext& context) {
    auto out = render_header(context.project, context.settings, context.ideas, !context.digests.empty());
    for (const auto& d : context.digests) out += d.section;
    return out;
}

} // namespace loa::projects
