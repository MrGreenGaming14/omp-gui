// Digests: the `<digest>` element, the debounced rebuild worker, the summarizer prompt and
// answer, BM25 + recency ranking and the Markdown context for new chats.

#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "internal.hpp"
#include "loa/core/schema.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/util.hpp"

namespace loa::projects {
namespace attr = core::attr;
using K = core::ElementKind;
using runtime::text::clip;
using runtime::text::clip_marked;

namespace {
constexpr std::string_view OWN_PATCHES = "x-own_patches"; // patches the digest's own write committed

const core::Node* digest_node(const core::Dom& dom) {
    auto digests = dom.root() ? dom.children_of_kind(dom.root()->id, K::Digest) : std::vector<const core::Node*>{};
    return digests.empty() ? nullptr : digests.back();
}
std::uint64_t uint(const core::Node& n, std::string_view name) { return static_cast<std::uint64_t>(std::max<std::int64_t>(n.int_attr(name).value_or(0), 0)); }
bool stale(const core::Dom& dom, const core::Node& n) {
    return n.bool_attr(attr::STALE) == true || dom.seq() > uint(n, attr::SOURCE_SEQ) + uint(n, OWN_PATCHES);
}
std::vector<std::string> list(const core::Node& n, std::string_view name) {
    std::vector<std::string> out;
    if (const auto* v = n.attr(name))
        for (auto s : v->str_items()) out.emplace_back(s);
    return out;
}
std::string join(const std::vector<std::string>& items, std::string_view sep) {
    std::string out;
    for (const auto& i : items) out += (out.empty() ? "" : std::string(sep)) + i;
    return out;
}
} // namespace

std::optional<Digest> digest_of(const core::Dom& dom) {
    const auto* n = digest_node(dom);
    if (!n) return std::nullopt;
    DigestContent c{n->text, list(*n, attr::DECISIONS), {}, list(*n, attr::OPEN_ITEMS), {}};
    for (const auto& f : list(*n, attr::FILES)) {
        auto at = f.find(": ");
        c.files.push_back(at == std::string::npos ? FileNote{f, {}} : FileNote{f.substr(0, at), f.substr(at + 2)});
    }
    if (const auto* p = n->attr(attr::POINTERS))
        if (const auto items = p->as_list())
            for (const auto& item : *items)
                if (auto id = item.as_int()) c.pointers.push_back(core::NodeId{static_cast<std::uint64_t>(std::max<std::int64_t>(*id, 0))});
    auto model = n->str_attr(attr::MODEL);
    return Digest{n->id, std::move(c), uint(*n, attr::SOURCE_SEQ), stale(dom, *n), model ? std::optional<std::string>(*model) : std::nullopt};
}

DigestState digest_state(const core::Dom& dom) {
    const auto* n = digest_node(dom);
    return !n ? DigestState::Missing : stale(dom, *n) ? DigestState::Stale : DigestState::Fresh;
}

std::int64_t last_active(const core::Dom& dom) {
    if (!dom.root()) return 0;
    auto latest = dom.root()->int_attr(attr::CREATED).value_or(0);
    for (const auto* t : dom.children_of_kind(dom.root()->id, K::Turn))
        for (auto name : {attr::STARTED, attr::ENDED}) latest = std::max(latest, t->int_attr(name).value_or(latest));
    return latest;
}

// ---- the prompt ----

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

template <class E>
std::optional<E> parsed(const core::Node& n, std::string_view name) {
    auto v = n.str_attr(name);
    return v ? core::parse<E>(*v) : std::nullopt;
}

std::string render_decision(const core::Node& d, std::size_t max) {
    const auto what = d.str_attr(attr::TITLE).value_or(std::string_view(d.text));
    auto answer = list(d, attr::ANSWER);
    return "Decision (" + std::string(d.str_attr(attr::KIND).value_or("decision")) + "): " + std::string(clip(text::trim(what), max)) + " -> " +
           (answer.empty() ? "unanswered" : join(answer, ", ")) + "\n";
}

std::string render_turn(const core::Dom& dom, const core::Node& turn, std::size_t label, bool full, const ServiceConfig& c) {
    std::string out = "\n### T" + std::to_string(label) + (full ? "" : " (abbreviated)") + "\n";
    const auto chars = full ? c.message_chars : c.brief_chars;
    std::vector<std::string> tools;
    for (const auto* n : dom.children(turn.id)) {
        if (n->kind == K::Message && parsed<core::MessageKind>(*n, attr::KIND) != core::MessageKind::Thinking) {
            const auto role = parsed<core::Role>(*n, attr::ROLE);
            out += std::string(role == core::Role::User ? "User" : role == core::Role::Assistant ? "Assistant" : "System") + ": " +
                   clip_marked(text::trim(n->text), chars) + "\n";
        } else if (n->kind == K::Decision) {
            out += render_decision(*n, chars);
        } else if (n->kind == K::Call && !full) {
            auto title = n->str_attr(attr::TITLE);
            tools.push_back(std::string(n->str_attr(attr::TOOL).value_or("tool")) + (title ? " (" + std::string(clip(*title, 80)) + ")" : ""));
        } else if (n->kind == K::Call) {
            auto title = n->str_attr(attr::TITLE);
            out += "Tool " + std::string(n->str_attr(attr::TOOL).value_or("tool")) + (title ? " (" + std::string(clip(*title, 120)) + ")" : "") +
                   (parsed<core::CallStatus>(*n, attr::STATUS) == core::CallStatus::Error ? " [error]" : "") + "\n";
            for (const auto* ch : dom.children(n->id)) {
                if (ch->kind == K::Decision) out += render_decision(*ch, c.tool_chars);
                if (ch->kind == K::Input || ch->kind == K::Result)
                    out += std::string(ch->kind == K::Input ? "  input: " : "  result: ") + clip_marked(text::trim(ch->text), c.tool_chars) + "\n";
            }
        }
    }
    if (!tools.empty()) out += "Tools: " + join(tools, ", ") + "\n";
    return out;
}

struct Prompt {
    std::string text;
    std::vector<core::NodeId> labels; // T1.. -> turn ids
};

Result<Prompt> build_prompt(const core::Dom& dom, const ServiceConfig& c) {
    const auto* root = dom.root();
    const auto turns = root ? dom.children_of_kind(root->id, K::Turn) : std::vector<const core::Node*>{};
    if (turns.empty()) return fail(Errc::invalid_argument, "nothing to digest");
    std::string out = "\n# Session\n";
    if (auto title = root->str_attr(attr::TITLE)) out += "Title: " + std::string(clip(*title, c.brief_chars)) + "\n";
    std::string open;
    for (const auto& n : dom.descendants(root->id)) {
        auto state = n.kind == K::Todo ? parsed<core::TodoState>(n, attr::STATE) : std::nullopt;
        if (n.kind == K::Todo && (!state || *state == core::TodoState::Pending || *state == core::TodoState::InProgress))
            open += "- todo: " + std::string(clip(n.text, c.brief_chars)) + "\n";
        else if (n.kind == K::Decision && parsed<core::DecisionStatus>(n, attr::STATUS) == core::DecisionStatus::Waiting)
            open += "- waiting for an answer: " + std::string(clip(n.str_attr(attr::TITLE).value_or(std::string_view(n.text)), c.brief_chars)) + "\n";
    }
    if (!open.empty()) out += "\n## Open\n" + open;
    if (auto compactions = dom.children_of_kind(root->id, K::Compaction); !compactions.empty())
        out += "\n## Earlier summary\n" + clip_marked(compactions.back()->text, c.message_chars) + "\n";
    std::vector<std::string> sections; // newest first
    for (std::size_t age = 0, used = 0; age < turns.size(); ++age) {
        const std::size_t i = turns.size() - 1 - age;
        auto section = render_turn(dom, *turns[i], i + 1, age < c.full_turns, c);
        const auto room = c.max_prompt_chars > used ? c.max_prompt_chars - used : 0;
        if (section.size() > room) {
            if (sections.empty()) sections.push_back(clip_marked(section, room));
            break;
        }
        used += section.size();
        sections.push_back(std::move(section));
    }
    out += "\n## Turns\n";
    if (turns.size() > sections.size()) out += "[" + std::to_string(turns.size() - sections.size()) + " earlier turns omitted]\n";
    for (auto it = sections.rbegin(); it != sections.rend(); ++it) out += *it;
    Prompt p{std::move(out), {}};
    for (const auto* t : turns) p.labels.push_back(t->id);
    return p;
}

struct AnswerFile {
    std::string path, note;
};
LOA_FIELDS(AnswerFile) {
    f("path", s.path, settings::Required);
    f("note", s.note);
}
struct Answer {
    std::string summary;
    std::vector<std::string> decisions, open_items, pointers;
    std::vector<AnswerFile> files;
};
LOA_FIELDS(Answer) {
    f("summary", s.summary, settings::Required);
    f("decisions", s.decisions, settings::Required);
    f("files", s.files, settings::Required);
    f("open_items", s.open_items, settings::Required);
    f("pointers", s.pointers, settings::Required);
}

// The answer's JSON object (text around it ignored), validated against the prompt's labels.
Result<DigestContent> parse_answer(std::string_view text, const Prompt& prompt) {
    auto bad = [](std::string why) { return fail(Errc::protocol, "invalid digest answer: " + why); };
    const auto start = text.find('{'), end = text.rfind('}');
    if (start == text.npos || end == text.npos || start >= end) return bad("no JSON object in the answer");
    auto value = runtime::json::parse(text.substr(start, end - start + 1));
    auto a = value ? settings::from_json<Answer>(*value) : std::unexpected(value.error());
    if (!a) return bad(a.error().msg);
    auto lines = [](const std::vector<std::string>& in) {
        std::vector<std::string> out;
        for (const auto& s : in)
            if (!text::trim(s).empty()) out.emplace_back(text::trim(s));
        return out;
    };
    DigestContent c{std::string(text::trim(a->summary)), lines(a->decisions), {}, lines(a->open_items), {}};
    if (c.summary.empty()) return bad("empty summary");
    for (const auto& f : a->files) {
        if (text::trim(f.path).empty()) return bad("a file entry has an empty path");
        c.files.push_back({std::string(text::trim(f.path)), std::string(text::trim(f.note))});
    }
    for (const auto& raw : a->pointers) {
        const auto label = text::trim(raw);
        std::size_t n = 0;
        const bool ok = label.size() > 1 && (label[0] == 'T' || label[0] == 't') &&
                        std::from_chars(label.data() + 1 + (label[1] == '+'), label.data() + label.size(), n).ptr == label.data() + label.size() &&
                        n >= 1 && n <= prompt.labels.size();
        if (!ok) return bad("pointer `" + std::string(label) + "` names no turn");
        if (std::ranges::find(c.pointers, prompt.labels[n - 1]) == c.pointers.end()) c.pointers.push_back(prompt.labels[n - 1]);
    }
    return c;
}

// The drafts replacing the digest; committed back to back.
std::vector<core::Draft> write_drafts(const core::Dom& dom, const DigestContent& c, std::uint64_t seq, const std::optional<std::string>& model) {
    std::vector<core::Draft> drafts;
    for (const auto* d : dom.children_of_kind(dom.root()->id, K::Digest)) drafts.push_back(core::Draft::remove(d->id));
    auto ints = [](std::uint64_t n) { return core::Value(static_cast<std::int64_t>(std::min<std::uint64_t>(n, INT64_MAX))); };
    auto strs = [](const std::vector<std::string>& v) { return core::Value(core::Value::List(v.begin(), v.end())); };
    std::vector<std::string> files;
    for (const auto& f : c.files) files.push_back(f.note.empty() ? f.path : f.path + ": " + f.note);
    core::Value::List pointers;
    for (const auto& p : c.pointers) pointers.push_back(ints(p.value));
    core::Attrs a{{std::string(attr::SOURCE_SEQ), ints(seq)}, {std::string(OWN_PATCHES), ints(drafts.size() + 1)},
                  {std::string(attr::DECISIONS), strs(c.decisions)}, {std::string(attr::FILES), strs(files)},
                  {std::string(attr::OPEN_ITEMS), strs(c.open_items)}, {std::string(attr::POINTERS), core::Value(std::move(pointers))},
                  {std::string(attr::CREATED), core::Value(core::now_ms())}};
    if (model) a.insert_or_assign(std::string(attr::MODEL), core::Value(*model));
    drafts.push_back(core::Draft::insert(dom.root()->id, K::Digest, std::move(a), c.summary));
    return drafts;
}
} // namespace

// ---- the worker ----

RebuildOutcome Service::Inner::rebuild(const std::string& session) const {
    RebuildOutcome out{session};
    auto dom = load(session);
    if (dom && !*dom) dom = fail(Errc::not_found, "no session " + session);
    if (!dom) return out.error = dom.error().msg, out;
    const auto& d = **dom;
    if (!d.root() || is_excluded(d) || d.children_of_kind(d.root()->id, K::Turn).empty() || digest_state(d) == DigestState::Fresh)
        return out.skipped = true, out;
    auto work = [&]() -> Result<std::uint64_t> {
        std::optional<std::string> model;
        if (auto project = project_of(d)) {
            auto s = load_settings(*project);
            if (!s) return std::unexpected(s.error());
            model = s->digest_model;
        }
        auto prompt = build_prompt(d, config);
        auto answer = prompt ? summarize(model, std::string(INSTRUCTIONS), prompt->text) : std::unexpected(prompt.error());
        auto content = answer ? parse_answer(answer->first, *prompt) : std::unexpected(answer.error());
        if (!content) return std::unexpected(content.error());
        for (auto& draft : write_drafts(d, *content, d.seq(), answer->second))
            if (auto r = commit(session, std::move(draft)); !r) return std::unexpected(r.error());
        return d.seq();
    };
    if (auto seq = work()) return out.source_seq = *seq, out;
    else out.error = seq.error().msg;
    if (const auto* n = digest_node(d); n && n->bool_attr(attr::STALE) != true) // keep the old digest, flagged stale
        if (auto r = commit(session, core::Draft::set(n->id, std::string(attr::STALE), true)); !r)
            out.error += "; flagging the old digest stale failed: " + r.error().msg;
    runtime::log::warn("loa_projects", "digest rebuild failed: session=" + session + " error=" + out.error);
    return out;
}

void Service::Inner::run(std::stop_token) {
    std::unique_lock lock(mutex);
    while (true) {
        if (stopping && due.empty()) return;
        auto next = std::ranges::min_element(due, {}, [](const auto& e) { return e.second; });
        if (!stopping && next != due.end() && next->second > std::chrono::steady_clock::now()) wake.wait_until(lock, next->second);
        else if (!stopping && next == due.end()) wake.wait(lock);
        else { // due now, or pending at shutdown: run right away
            const std::string session = next->first;
            due.erase(next);
            lock.unlock();
            auto outcome = rebuild(session);
            if (on_rebuilt) on_rebuilt(outcome);
            lock.lock();
        }
    }
}

// ---- ranking and context ----

namespace {
struct Candidate {
    std::string session;
    std::optional<std::string> title;
    Digest digest;
    std::int64_t last_active = 0;
    std::string section;
    double score = 0;
};

std::vector<std::string> words(std::string_view s) {
    static constexpr std::string_view STOP[] = {"a", "an", "and", "are", "as", "at", "be", "by", "for", "from", "in", "into",
                                                "is", "it", "of", "on", "or", "that", "the", "this", "to", "was", "were", "with"};
    std::vector<std::string> out;
    std::size_t start = 0, chars = 0;
    for (std::size_t i = 0; i <= s.size();) {
        const std::size_t at = i;
        if (i < s.size() && text::alnum(text::decode(s, i))) {
            ++chars;
            continue;
        }
        if (auto w = text::lower(s.substr(start, at - start)); chars >= 2 && std::ranges::find(STOP, w) == std::end(STOP)) out.push_back(std::move(w));
        if (at == s.size()) break;
        start = i, chars = 0;
    }
    return out;
}

// BM25 relevance of each candidate's digest to `query`, scaled to the best one.
std::vector<double> bm25(const std::vector<Candidate>& cands, const std::vector<std::string>& query) {
    std::vector<std::unordered_map<std::string, double>> docs;
    std::unordered_map<std::string, double> df;
    double total = 0;
    for (const auto& c : cands) {
        auto& doc = docs.emplace_back();
        const auto& d = c.digest.content;
        std::vector<std::string_view> fields{d.summary};
        if (c.title) fields.push_back(*c.title);
        fields.insert(fields.end(), d.decisions.begin(), d.decisions.end());
        fields.insert(fields.end(), d.open_items.begin(), d.open_items.end());
        for (const auto& f : d.files) fields.insert(fields.end(), {f.path, f.note});
        for (auto field : fields)
            for (auto& w : words(field)) doc[w] += 1, total += 1;
        for (const auto& [w, _] : doc) df[w] += 1;
    }
    const double n = static_cast<double>(docs.size()), avg = std::max(total / std::max(n, 1.0), 1.0);
    std::vector<double> scores;
    for (const auto& doc : docs) {
        double len = 0, sum = 0;
        for (const auto& [_, count] : doc) len += count;
        for (const auto& t : query) {
            auto f = doc.find(t);
            auto d = df.find(t);
            const double tf = f == doc.end() ? 0 : f->second, dfv = d == df.end() ? 0 : d->second;
            if (d != df.end()) sum += std::log(1 + (n - dfv + 0.5) / (dfv + 0.5)) * tf * 2.2 / (tf + 1.2 * (0.25 + 0.75 * len / avg));
        }
        scores.push_back(sum);
    }
    const double best = scores.empty() ? 0 : *std::ranges::max_element(scores);
    for (auto& s : scores) s = best > 0 ? s / best : 0;
    return scores;
}

std::string render_section(const Candidate& c) {
    const auto& d = c.digest.content;
    std::string out = "\n### " + c.title.value_or("Untitled session") + " (session `" + c.session + "`)\n\n";
    if (c.digest.stale) out += "_This digest may be out of date._\n\n";
    out += std::string(text::trim(d.summary)) + "\n";
    std::vector<std::string> files, turns;
    for (const auto& f : d.files) files.push_back("`" + f.path + "`" + (f.note.empty() ? "" : ": " + f.note));
    using Item = std::pair<const char*, const std::vector<std::string>*>;
    for (const auto& [heading, items] : {Item{"Decisions", &d.decisions}, Item{"Files", &files}, Item{"Open items", &d.open_items}}) {
        if (!items->empty()) out += "\n" + std::string(heading) + ":\n";
        for (const auto& item : *items) out += "- " + item + "\n";
    }
    for (const auto& p : d.pointers) turns.push_back(core::to_string(p));
    if (!turns.empty()) out += "\nTurns: " + join(turns, ", ") + "\n";
    return out;
}

std::string render_header(std::string_view project, const ProjectSettings& s, const std::optional<std::string>& ideas, bool digests) {
    std::string out = "# Project context: " + std::string(project) + "\n";
    if (auto i = text::trim(s.instructions); !i.empty()) out += "\n## Shared instructions\n\n" + std::string(i) + "\n";
    if (ideas) out += "\n## Ideas and notes\n\nThe user's own development ideas and notes for this project.\n\n" + std::string(text::trim(*ideas)) + "\n";
    if (!s.pinned.empty()) out += "\n## Pinned files\n\n";
    for (const auto& f : s.pinned) {
        const auto note = f.note ? text::trim(*f.note) : std::string_view();
        out += "- `" + f.path + "`" + (note.empty() ? "" : ": " + std::string(note)) + "\n";
    }
    if (digests)
        out += "\n## Other sessions in this project\n\nDigests of other sessions. Call `project_search` to search them, and `project_read` "
               "with a session id (and a node id from the turns listed) to read the full record.\n";
    return out;
}
} // namespace

Result<std::string> Service::Inner::context(std::string_view project, std::optional<std::string_view> session, std::string_view query) const {
    auto s = load_settings(project);
    if (!s) return std::unexpected(s.error());
    std::optional<std::string> ideas;
    if (s->ideas_in_context) {
        auto loaded = load_ideas(project);
        if (!loaded) runtime::log::warn("loa_projects", "leaving unreadable ideas notes out of the project context: " + loaded.error().msg);
        else if (!text::trim(loaded->text).empty()) ideas = std::move(loaded->text);
    }
    auto sessions = sessions_of(project);
    if (!sessions) return std::unexpected(sessions.error());
    std::vector<Candidate> cands;
    for (const auto& [info, dom] : *sessions)
        if (info.id != session && !is_excluded(*dom))
            if (auto d = digest_of(*dom)) cands.push_back({info.id, info.title, std::move(*d), last_active(*dom)});
    auto q = words(query);
    std::ranges::sort(q);
    q.erase(std::unique(q.begin(), q.end()), q.end());
    const auto relevance = bm25(cands, q);
    const auto now = core::now_ms();
    constexpr double WEIGHT = 0.7, HALF_LIFE_MS = 7.0 * 24 * 3600 * 1000; // relevance share; recency halves weekly
    for (std::size_t i = 0; i < cands.size(); ++i) {
        const double age = std::max<double>(static_cast<double>(now) - static_cast<double>(cands[i].last_active), 0);
        cands[i].score = WEIGHT * relevance[i] + (1 - WEIGHT) * std::pow(0.5, age / HALF_LIFE_MS);
        cands[i].section = render_section(cands[i]);
    }
    std::ranges::stable_sort(cands, [](const auto& a, const auto& b) {
        return std::tuple(b.score, b.last_active, a.session) < std::tuple(a.score, a.last_active, b.session);
    });
    const auto header = (render_header(project, *s, ideas, true).size() + 3) / 4; // a token is four bytes
    std::size_t left = config.context_budget > header ? config.context_budget - header : 0;
    std::erase_if(cands, [&](const Candidate& c) {
        const auto tokens = (c.section.size() + 3) / 4;
        return tokens > left ? true : (left -= tokens, false);
    });
    if (cands.empty() && text::trim(s->instructions).empty() && s->pinned.empty() && !ideas) return std::string();
    auto out = render_header(project, *s, ideas, !cands.empty());
    for (const auto& c : cands) out += c.section;
    return out;
}

} // namespace loa::projects
