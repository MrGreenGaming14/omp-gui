#include "mapper.hpp"

#include <algorithm>
#include <limits>
#include <sstream>
#include <type_traits>
#include <utility>

#include "loa/core/schema.hpp"
#include "native.hpp"

namespace loa::harness::omp {
using loa::Result;
namespace {
using namespace loa::core;
using namespace loa::contracts;
using J = Json;
using Object = loa::runtime::json::Object;
using Array = loa::runtime::json::Array;
const J* field(const J& j, std::string_view key) { return j.find(key); }
const std::string* str(const J* j) { return j ? j->as_string() : nullptr; }
std::string text(const J& j) { return j.as_string() ? *j.as_string() : loa::runtime::json::dump(j); }
std::string result_text(const J& j) { return field(j, "content") ? native::content_text(field(j, "content")) : text(j); }
std::string json(const J& j) { return loa::runtime::json::dump(j); }
J obj(Object entries) { return J(std::move(entries)); }
J nullable(const std::optional<std::string>& s) { return s ? J(*s) : J(); }
void sort_json(J& j) {
    if (auto* o = j.as_object()) { for (auto& [_, v] : *o) sort_json(v); std::sort(o->begin(), o->end(), [](const auto& a, const auto& b) { return a.first < b.first; }); }
    if (auto* a = j.as_array()) for (auto& v : *a) sort_json(v);
}
bool blank(std::string_view s) { return s.find_first_not_of(" \t\r\n") == std::string_view::npos; }
std::string join(const std::vector<std::string>& parts, std::string_view sep) {
    std::string out;
    for (const auto& s : parts) { if (!out.empty()) out += sep; out += s; }
    return out;
}
std::optional<std::string> opt(const J& j, std::string_view key) { auto* s = str(field(j, key)); return s ? std::optional(*s) : std::nullopt; }
bool flag(const J& j, std::string_view key) { auto* v = field(j, key); return v && v->as_bool() && *v->as_bool(); }
std::optional<std::uint64_t> count(const J& j, std::string_view key) { auto* v = field(j, key); return v ? v->as_u64() : std::nullopt; }
const Array& items(const J& j, std::string_view key) {
    static const Array none;
    auto* v = field(j, key);
    return v && v->as_array() ? *v->as_array() : none;
}
std::vector<std::string> strings(const J& j, std::string_view key) {
    std::vector<std::string> out;
    for (const auto& v : items(j, key)) if (auto* s = v.as_string()) out.push_back(*s);
    return out;
}
// An `ask` question.
struct Question {
    std::string id, question;
    std::optional<std::string> header;
    std::vector<std::string> labels;
    bool multi = false;
    std::optional<std::uint64_t> recommended;
};
std::vector<Question> questions(const J& request) {
    std::vector<Question> out;
    for (const auto& q : items(request, "questions")) {
        Question x{opt(q, "id").value_or(""), opt(q, "question").value_or(""), opt(q, "header"), {}, flag(q, "multi"), count(q, "recommended")};
        for (const auto& o : items(q, "options")) if (auto l = opt(o, "label")) x.labels.push_back(*l);
        out.push_back(std::move(x));
    }
    return out;
}
J form_fields(const std::vector<Question>& qs) {
    Object properties;
    Array required;
    for (const auto& q : qs) {
        J f = obj({{"title", q.question}});
        if (q.header) f.set("description", *q.header);
        Array options; for (const auto& name : q.labels) options.emplace_back(name);
        if (q.multi) { f.set("type", "array"); f.set("items", obj({{"type", "string"}, {"enum", J(std::move(options))}})); }
        else {
            f.set("type", "string");
            if (q.recommended && *q.recommended < q.labels.size()) f.set("default", q.labels[*q.recommended]);
            if (!q.labels.empty()) f.set("enum", J(std::move(options)));
        }
        properties.emplace_back(q.id, std::move(f)); required.emplace_back(q.id);
    }
    J schema = obj({{"type", "object"}, {"properties", J(std::move(properties))}, {"required", J(std::move(required))}});
    sort_json(schema); return schema;
}
J ask_answer(const std::string& id, const std::vector<std::string>& selected, const std::optional<std::string>& custom) {
    Array options; for (const auto& s : selected) options.emplace_back(s);
    J a = obj({{"id", id}, {"selectedOptions", J(std::move(options))}});
    if (custom) a.set("customInput", *custom);
    return a;
}
std::optional<Array> ask_answers(const std::vector<Question>& qs, const std::vector<std::string>& values) {
    const auto has = [](const Question& q, const std::string& v) { return std::ranges::find(q.labels, v) != q.labels.end(); };
    if (qs.size() == 1) {
        if (values.empty()) return std::nullopt;
        bool picked = std::ranges::all_of(values, [&](const auto& v) { return has(qs.front(), v); });
        return Array{ask_answer(qs.front().id, picked ? values : std::vector<std::string>{}, picked ? std::nullopt : std::optional(join(values, "\n")))};
    }
    if (values.size() != 1) return std::nullopt;
    auto parsed = loa::runtime::json::parse(values.front());
    if (!parsed || !parsed->is_object()) return std::nullopt;
    Array out;
    for (const auto& q : qs) {
        std::vector<std::string> selected;
        std::optional<std::string> custom;
        if (auto* v = parsed->find(q.id)) {
            if (auto* s = v->as_string()) { if (has(q, *s)) selected.push_back(*s); else custom = *s; }
            else for (const auto& item : items(*parsed, q.id)) if (auto* s = item.as_string()) selected.push_back(*s);
        }
        out.push_back(ask_answer(q.id, selected, custom));
    }
    return out;
}
// `extension_ui_response` frames.
J ui_response(const std::string& id, std::string_view key, J value) {
    return obj({{"type", "extension_ui_response"}, {"id", id}, {std::string(key), std::move(value)}});
}
J cancelled(const std::string& id) { return ui_response(id, "cancelled", true); }
bool is_dialog(std::string_view method) { return method == "select" || method == "confirm" || method == "input" || method == "editor" || method == "ask"; }
template <typename E> std::optional<E> named(const J& j, std::string_view key, std::initializer_list<std::string_view> names, std::initializer_list<E> values) {
    auto s = opt(j, key);
    for (std::size_t i = 0; s && i < names.size(); ++i) if (names.begin()[i] == *s) return values.begin()[i];
    return std::nullopt;
}
struct Approval {
    std::string_view once, session, deny;
    const std::vector<std::string>* options;
    static std::optional<Approval> of(const std::vector<std::string>& options) {
        if (options.empty() || options.back() != "Deny") return std::nullopt;
        Approval a{{}, {}, options.back(), &options};
        for (const auto& o : options) {
            if (o == "Approve Once" || (o == "Approve" && a.once.empty())) a.once = o;
            if (o.starts_with("Approve ") && o.ends_with(" for this session")) a.session = o;
        }
        if (a.once.empty()) return std::nullopt;
        return a;
    }
    std::vector<std::string> answers() const {
        std::vector<std::string> out{std::string(answer::ALLOW_ONCE)};
        if (!session.empty()) out.emplace_back(answer::ALLOW_SESSION);
        out.emplace_back(answer::DENY); return out;
    }
    std::optional<std::string> label(std::string_view value) const {
        if (value == answer::ALLOW_ONCE) return std::string(once);
        if (value == answer::ALLOW_SESSION && !session.empty()) return std::string(session);
        if (value == answer::DENY) return std::string(deny);
        for (const auto& o : *options) if (o == value) return o;
        return std::nullopt;
    }
};
constexpr std::string_view OTHER = "Other (type your own)";
} // namespace

Mapper::Mapper(NodeId session) : ledger_(session) {}
Mapper& Mapper::titled(bool value) { titled_ = value; return *this; }
std::optional<NodeId> Mapper::turn() const { return ledger_.turn() ? std::optional<NodeId>(ledger_.turn()->node) : std::nullopt; }
SessionState Mapper::state() const { return ledger_.state() == SessionState::Idle && !queued_.empty() ? SessionState::Running : ledger_.state(); }
bool Mapper::take_rename() {
    bool due = rename_ == Rename::Due && !titled_ && state() == SessionState::Idle;
    if (due) rename_ = Rename::Sent;
    return due;
}
void Mapper::rename_failed() { if (rename_ == Rename::Sent) rename_ = Rename::Done; }
void Mapper::withdraw(std::string_view id) { std::erase_if(queued_, [&](const auto& q) { return q.first == id; }); }
Result<NodeId> Mapper::open_turn(const Writer& w) {
    LOA_CHECK(finish(w, TurnStatus::Done));
    std::optional<std::pair<std::string, Prompt>> p;
    if (!queued_.empty()) { p = std::move(queued_.front()); queued_.pop_front(); }
    auto t = ledger_.begin_with(w, p ? &p->second : nullptr);
    if (!t) return std::unexpected(::loa::Error(t.error()));
    LOA_CHECK_COMMIT(w.set(*t, attr::STARTED, w.now()));
    turns_.push_back(*t); open_.echo = p.has_value();
    open_.prompt = p ? std::optional<std::string>(std::move(p->first)) : std::nullopt;
    return *t;
}
Result<NodeId> Mapper::ensure_turn(const Writer& w) { return turn() ? loa::Result<NodeId>(*turn()) : open_turn(w); }
Mapper::Result Mapper::close(const Writer& w, NodeId node, Value status) { open_.closed.insert(node); LOA_CHECK_COMMIT(w.set(node, attr::STATUS, std::move(status))); return {}; }
Mapper::Result Mapper::finish(const Writer& w, TurnStatus status) {
    if (!turn()) return {};
    auto node = *turn();
    auto m = status == TurnStatus::Cancelled ? MessageStatus::Cancelled : status == TurnStatus::Error ? MessageStatus::Error : MessageStatus::Done;
    Open open = std::move(open_); open_ = {};
    for (const auto& [_, id] : open.messages) if (!open.closed.contains(id)) LOA_CHECK_COMMIT(w.set(id, attr::STATUS, m));
    if (status == TurnStatus::Cancelled) {
        for (const auto& [_, id] : open.calls) if (!open.closed.contains(id)) LOA_CHECK_COMMIT(w.set(id, attr::STATUS, CallStatus::Cancelled));
        for (const auto* jobs : {&open.jobs, &open.subagents}) for (const auto& [_, id] : *jobs)
            if (!open.closed.contains(id)) LOA_CHECK_COMMIT(w.set(id, attr::STATUS, JobStatus::Cancelled));
    }
    for (const auto& [id, _] : open.requests) LOA_CHECK_COMMIT(w.set(id, attr::STATUS, DecisionStatus::Cancelled));
    LOA_CHECK_COMMIT(w.close(node, status));
    ledger_ = kit::TurnLedger<std::string>(session());
    return {};
}
Mapper::Result Mapper::ext(const Writer& w, std::string_view kind, const J& raw) {
    J sorted = raw; sort_json(sorted);
    LOA_CHECK_COMMIT(w.ext(turn().value_or(session()), "omp", kind, json(sorted))); return {};
}
Mapper::Result Mapper::unknown(const Writer& w, const J& raw) {
    auto* kind = str(field(raw, "type")); if (!kind) return {};
    if (*kind == COMMANDS) {
        J cmds = field(raw, "commands") ? *field(raw, "commands") : J();
        if (commands_ != cmds) {
            commands_ = std::move(cmds);
            J sorted = raw; sort_json(sorted);
            LOA_CHECK_COMMIT(w.ext(session(), "omp", COMMANDS, json(sorted)));
        }
    } else if (*kind == "command_output") {
        std::string value = str(field(raw, "text")) ? *str(field(raw, "text")) : "";
        auto parent = turn(); if (!parent && !turns_.empty()) parent = turns_.back();
        if (parent) LOA_CHECK_COMMIT(w.insert(*parent, ElementKind::Message,
            Attrs{{std::string(attr::ROLE), Role::Assistant}, {std::string(attr::KIND), MessageKind::Text}, {std::string(attr::STATUS), MessageStatus::Done}}, value));
        else LOA_CHECK(ext(w, "command_output", raw));
    }
    return {};
}

Mapper::Result Mapper::todos(const Writer& w, const J& list) {
    std::size_t n = 0;
    static const Array none;
    for (const auto& item : list.as_array() ? *list.as_array() : none) {
        auto key = std::to_string(n++);
        auto state = named<TodoState>(item, "status", {"pending", "in_progress", "completed", "abandoned"},
                                      {TodoState::Pending, TodoState::InProgress, TodoState::Done, TodoState::Cancelled}).value_or(TodoState::Pending);
        auto content = opt(item, "content").value_or("");
        if (auto found = todos_.find(key); found != todos_.end()) {
            LOA_CHECK_COMMIT(w.set(found->second, attr::STATE, state)); LOA_CHECK_COMMIT(w.set_text(found->second, content));
        } else {
            LOA_COMMIT(node, w.insert(session(), ElementKind::Todo, Attrs{{std::string(attr::ID), key}, {std::string(attr::STATE), state}}, content));
            todos_.emplace(std::move(key), *node);
        }
    }
    for (const auto& [key, node] : todos_) if (std::stoull(key) >= n) LOA_CHECK_COMMIT(w.set(node, attr::STATE, TodoState::Cancelled));
    return {};
}

Mapper::Result Mapper::assistant(const Writer& w, const J& e, const std::optional<std::string>& id) {
    std::string prefix = id ? *id : current_message_.value_or("assistant");
    const auto type = opt(e, "type").value_or("");
    const auto index = static_cast<std::uint32_t>(count(e, "contentIndex").value_or(0));
    if (type == "text_start" || type == "thinking_start") {
        if (open_.blocks.contains(index)) return {};
        auto key = prefix + ":" + std::to_string(index);
        open_.blocks.emplace(index, key);
        auto t = ensure_turn(w); if (!t) return std::unexpected(t.error());
        LOA_COMMIT(node, w.insert(*t, ElementKind::Message, Attrs{{std::string(attr::ROLE), Role::Assistant},
            {std::string(attr::KIND), type == "text_start" ? MessageKind::Text : MessageKind::Thinking},
            {std::string(attr::STATUS), MessageStatus::Streaming}, {std::string(attr::ID), prefix}}));
        open_.messages.emplace(std::move(key), *node);
    } else if (type == "text_delta" || type == "thinking_delta") {
        if (auto block = open_.blocks.find(index); block != open_.blocks.end()) {
            const auto delta = opt(e, "delta").value_or("");
            open_.text[block->second] += delta;
            if (auto node = open_.messages.find(block->second); node != open_.messages.end()) LOA_CHECK_COMMIT(w.append(node->second, delta));
        }
    } else if (type == "text_end" || type == "thinking_end") {
        auto block = open_.blocks.find(index); if (block == open_.blocks.end()) return {};
        auto key = std::move(block->second); open_.blocks.erase(block);
        const auto content = opt(e, "content").value_or("");
        auto old = open_.text.find(key); bool changed = old == open_.text.end() || old->second != content;
        if (old != open_.text.end()) open_.text.erase(old);
        if (auto node = open_.messages.find(key); node != open_.messages.end()) {
            if (changed) LOA_CHECK_COMMIT(w.set_text(node->second, content));
            LOA_CHECK(close(w, node->second, MessageStatus::Done));
        }
    } else if (type == "toolcall_start") {
        const J* block = field(e, "block");
        if (block && block->is_null()) block = nullptr;
        if (!block) if (const J* partial = field(e, "partial")) {
            const auto& content = items(*partial, "content");
            if (index < content.size()) block = &content[index];
        }
        if (block) if (auto* key = str(field(*block, "id"))) open_.blocks[index] = *key;
    } else if (type == "toolcall_delta") {
        if (auto block = open_.blocks.find(index); block != open_.blocks.end())
            if (auto node = open_.inputs.find(block->second); node != open_.inputs.end()) LOA_CHECK_COMMIT(w.append(node->second, opt(e, "delta").value_or("")));
    } else if (type == "toolcall_end") {
        open_.blocks.erase(index);
        if (const J* call = field(e, "toolCall"))
            if (auto* key = str(field(*call, "id"))) if (auto node = open_.inputs.find(*key); node != open_.inputs.end())
                LOA_CHECK_COMMIT(w.set_text(node->second, field(*call, "arguments") ? text(*field(*call, "arguments")) : ""));
    } else if (type == "done" || type == "error") {
        open_.blocks.clear();
        for (const auto& [_, node] : open_.messages) if (!open_.closed.contains(node))
            LOA_CHECK(close(w, node, type == "error" ? MessageStatus::Error : MessageStatus::Done));
    }
    return {};
}

Mapper::Result Mapper::event(const Writer& w, const J& e) {
    const auto type = opt(e, "type").value_or("");
    if (rename_ == Rename::Sent && type == "command_output" && opt(e, "text").value_or("").starts_with("Session renamed to ")) {
        rename_ = Rename::Done; return {};
    }
    const bool required = type == "message_start" || type == "message_update" || type == "message_end" || type.starts_with("tool_execution_") ||
        type == "subagent_lifecycle" || (type == "command_output" && !queued_.empty());
    if (required || type == "agent_start" || type == "turn_start") { auto t = ensure_turn(w); if (!t) return std::unexpected(t.error()); }
    const auto call_id = opt(e, "toolCallId").value_or("");
    const auto message_id = opt(e, "messageId");
    const J* args = field(e, "args");
    if (args && args->is_null()) args = nullptr;
    if (type == "session_settled") { LOA_CHECK(finish(w, TurnStatus::Done)); }
    else if (type == "prompt_result") { LOA_CHECK(prompt_result(w, e)); }
    else if (type == "message_start") {
        current_message_ = message_id;
        static const J none;
        const J& m = field(e, "message") ? *field(e, "message") : none;
        if (opt(m, "role") == "user" && opt(m, "attribution").value_or("user") == "user") {
            if (open_.echo) open_.echo = false;
            else if (!queued_.empty()) { auto t = open_turn(w); if (!t) return std::unexpected(t.error()); open_.echo = false; }
        }
    } else if (type == "message_update") {
        const J* m = field(e, "message");
        if (m && opt(*m, "role") == "assistant" && field(e, "assistantMessageEvent"))
            LOA_CHECK(assistant(w, *field(e, "assistantMessageEvent"), message_id));
    } else if (type == "message_end") {
        static const J none;
        const J& m = field(e, "message") ? *field(e, "message") : none;
        auto prefix = message_id.value_or(current_message_.value_or("")) + ":";
        MessageStatus status = MessageStatus::Done;
        if (auto reason = opt(m, "stopReason")) {
            if (*reason == "aborted") status = MessageStatus::Cancelled;
            if (*reason == "error") status = MessageStatus::Error;
        }
        std::optional<NodeId> last;
        for (const auto& [key, node] : open_.messages) if (key.starts_with(prefix)) {
            if (!open_.closed.contains(node)) LOA_CHECK(close(w, node, status));
            if (!last || node > *last) last = node;
        }
        if (opt(m, "role") == "assistant") {
            current_message_.reset();
            if (const J* usage = field(m, "usage"); usage && usage->is_object()) {
                Attrs attrs;
                for (auto [attr_name, key] : {std::pair{attr::INPUT_TOKENS, "input"}, {attr::OUTPUT_TOKENS, "output"},
                     {attr::CACHE_READ_TOKENS, "cacheRead"}, {attr::CACHE_WRITE_TOKENS, "cacheWrite"}})
                    if (auto* v = field(*usage, key)) if (auto n = v->as_i64()) attrs.emplace(attr_name, *n);
                if (auto* cost = field(*usage, "cost")) if (auto* total = field(*cost, "total"))
                    if (auto number = total->as_f64()) attrs.emplace(attr::COST, *number);
                auto provider = opt(m, "provider"), model = opt(m, "model");
                if (provider && model) attrs.emplace(attr::MODEL, *provider + "/" + *model);
                else if (model || provider) attrs.emplace(attr::MODEL, model ? *model : *provider);
                if (auto target = last ? last : turn()) LOA_CHECK_COMMIT(w.insert(*target, ElementKind::Usage, std::move(attrs)));
            }
        }
    } else if (type == "tool_execution_start") {
        auto t = ensure_turn(w); if (!t) return std::unexpected(t.error());
        const auto tool = opt(e, "toolName").value_or("");
        Attrs attrs{{std::string(attr::TOOL), tool}, {std::string(attr::CALL_ID), call_id}, {std::string(attr::STATUS), CallStatus::Running}};
        if (auto intent = opt(e, "intent")) attrs.emplace(attr::TITLE, *intent);
        LOA_COMMIT(call, w.insert(*t, ElementKind::Call, std::move(attrs)));
        open_.calls[call_id] = *call;
        if (tool == "bash" || tool == "shell" || tool == "exec" || tool == "remote_bash") {
            Attrs job{{std::string(attr::KIND), JobKind::Shell}, {std::string(attr::STATUS), JobStatus::Running}, {std::string(attr::ID), call_id}};
            if (args) {
                auto* command = field(*args, "command"); if (!command) command = field(*args, "cmd");
                if (auto* s = str(command)) job.emplace(attr::COMMAND, *s);
            }
            LOA_COMMIT(j, w.insert(*t, ElementKind::Job, std::move(job)));
            open_.jobs[call_id] = *j;
        }
        if (args) {
            auto value = text(*args); open_.input_text[call_id] = value;
            LOA_COMMIT(input, w.insert(*call, ElementKind::Input, Attrs{{std::string(attr::FORMAT), "json"}}, value));
            open_.inputs[call_id] = *input;
        }
    } else if (type == "tool_execution_update") {
        if (args) if (auto node = open_.inputs.find(call_id); node != open_.inputs.end()) {
            auto value = json(*args); auto& old = open_.input_text[call_id];
            if (value.starts_with(old)) { if (value.size() != old.size()) LOA_CHECK_COMMIT(w.append(node->second, value.substr(old.size()))); }
            else LOA_CHECK_COMMIT(w.set_text(node->second, value));
            old = std::move(value);
        }
        if (const J* partial = field(e, "partialResult"); partial && !partial->is_null())
            if (auto node = open_.jobs.find(call_id); node != open_.jobs.end()) LOA_CHECK_COMMIT(w.set_text(node->second, result_text(*partial)));
    } else if (type == "tool_execution_end") {
        const bool is_error = flag(e, "isError");
        const J* result = field(e, "result");
        if (auto call = open_.calls.find(call_id); call != open_.calls.end()) {
            LOA_CHECK_COMMIT(w.insert(call->second, ElementKind::Result, Attrs{{std::string(attr::IS_ERROR), is_error}},
                result && !result->is_null() ? result_text(*result) : ""));
            LOA_CHECK(close(w, call->second, is_error ? CallStatus::Error : CallStatus::Done));
        }
        if (auto job = open_.jobs.find(call_id); job != open_.jobs.end()) LOA_CHECK(close(w, job->second, is_error ? JobStatus::Error : JobStatus::Done));
    } else if (type == "todo_reminder") { LOA_CHECK(todos(w, field(e, "todos") ? *field(e, "todos") : J())); }
    else if (type == "todo_auto_clear") {
        for (const auto& [_, id] : todos_) LOA_CHECK_COMMIT(w.set(id, attr::STATE, TodoState::Cancelled));
    } else if (type == "subagent_lifecycle") {
        static const J none;
        const J& p = field(e, "payload") ? *field(e, "payload") : none;
        const auto status = named<JobStatus>(p, "status", {"started", "completed", "failed", "aborted"},
                                             {JobStatus::Running, JobStatus::Done, JobStatus::Error, JobStatus::Cancelled});
        const auto id = opt(p, "id");
        if (!status || !id) return {};
        if (auto existing = open_.subagents.find(*id); existing != open_.subagents.end()) {
            if (*status == JobStatus::Running) LOA_CHECK_COMMIT(w.set(existing->second, attr::STATUS, *status));
            else LOA_CHECK(close(w, existing->second, *status));
        } else {
            Attrs attrs{{std::string(attr::KIND), JobKind::Subagent}, {std::string(attr::STATUS), *status},
                {std::string(attr::ID), *id}, {std::string(attr::AGENT), opt(p, "agent").value_or("")}};
            if (auto d = opt(p, "description")) attrs.emplace(attr::TITLE, *d);
            if (auto file = opt(p, "sessionFile"); file && !blank(*file)) attrs.emplace(attr::SESSION, *file);
            LOA_COMMIT(node, w.insert(turn().value_or(session()), ElementKind::Job, std::move(attrs)));
            if (*status != JobStatus::Running) open_.closed.insert(*node);
            open_.subagents[*id] = *node;
        }
    } else if (type == "subagent_progress") {
        static const J none;
        const J& p = field(e, "payload") ? *field(e, "payload") : none;
        const J& progress = field(p, "progress") ? *field(p, "progress") : none;
        const NodeId* node = nullptr;
        auto parent = opt(p, "parentToolCallId");
        auto index = field(p, "index") ? field(p, "index")->as_i64() : std::nullopt;
        if (auto* id = str(field(progress, "id")); id && !blank(*id)) {
            if (auto i = open_.subagents.find(*id); i != open_.subagents.end()) node = &i->second;
        } else if (parent && !blank(*parent) && index) {
            if (auto i = open_.subagents.find("agent:" + *parent + ":" + std::to_string(*index)); i != open_.subagents.end()) node = &i->second;
        }
        if (node) LOA_CHECK_COMMIT(w.append(*node, text(progress) + "\n"));
    } else if (type == "auto_compaction_end" || type == "manual_compaction_end") {
        const J* result = field(e, "result");
        if (result && result->is_object() && !flag(e, "aborted") && !flag(e, "skipped")) {
            Value::List covers; for (auto id : turns_) covers.emplace_back(id);
            Attrs attrs{{std::string(attr::COVERS), Value(std::move(covers))}};
            if (auto* before = field(*result, "tokensBefore")) if (auto n = before->as_i64()) attrs.emplace(attr::TOKENS_BEFORE, *n);
            LOA_CHECK_COMMIT(w.insert(session(), ElementKind::Compaction, std::move(attrs), opt(*result, "summary").value_or("")));
        }
    } else if (type == "config_update" || type == "thinking_level_changed") {
        if (const J* model = field(e, "model"); model && model->is_object())
            LOA_CHECK_COMMIT(w.set(session(), attr::MODEL, opt(*model, "provider").value_or("") + "/" + opt(*model, "id").value_or("")));
        if (auto level = opt(e, "thinkingLevel")) LOA_CHECK_COMMIT(w.set(session(), attr::EFFORT, *level));
    } else if (type == "session_info_update") {
        LOA_CHECK_COMMIT(w.set(session(), attr::NATIVE_ID, opt(e, "sessionId").value_or("")));
        if (auto title = opt(e, "title"); title && !blank(*title)) { titled_ = true; LOA_CHECK_COMMIT(w.set(session(), attr::TITLE, *title)); }
    } else if (type == "notice") {
        LOA_CHECK(ext(w, "notice", obj({{"level", opt(e, "level").value_or("")}, {"message", opt(e, "message").value_or("")}, {"source", nullable(opt(e, "source"))}})));
    } else if (type != "agent_start" && type != "turn_start") { LOA_CHECK(unknown(w, e)); }
    return {};
}

Mapper::Result Mapper::ui(const Writer& w, const J& r) {
    const auto method = opt(r, "method").value_or("");
    const auto id = opt(r, "id").value_or("");
    if (!is_dialog(method)) {
        if (method == "cancel") {
            if (auto d = open_.decisions.find(opt(r, "targetId").value_or("")); d != open_.decisions.end()) {
                open_.requests.erase(d->second); ledger_.answered(d->second);
                LOA_CHECK_COMMIT(w.set(d->second, attr::STATUS, DecisionStatus::Cancelled));
            }
        } else if (method == "notify") {
            LOA_CHECK(ext(w, "notice", obj({{"level", nullable(opt(r, "notifyType"))}, {"message", opt(r, "message").value_or("")}, {"source", "extension"}})));
        } else if (method == "setTitle") {
            titled_ = true; LOA_CHECK_COMMIT(w.set(session(), attr::TITLE, opt(r, "title").value_or("")));
        } else if (method == "open_url") {
            LOA_CHECK(ext(w, "open_url", obj({{"url", opt(r, "url").value_or("")}, {"launchUrl", nullable(opt(r, "launchUrl"))}, {"instructions", nullable(opt(r, "instructions"))}})));
        }
        return {};
    }
    auto t = ensure_turn(w); if (!t) return std::unexpected(t.error());
    DecisionKind kind = DecisionKind::Question;
    std::string title = opt(r, "title").value_or(""), body = title;
    std::vector<std::string> options;
    bool multi = false;
    std::optional<std::uint64_t> timeout = count(r, "timeout");
    std::optional<J> fields;
    if (method == "select") {
        options = strings(r, "options");
        if (auto approval = Approval::of(options)) { kind = DecisionKind::Approval; title = title.substr(0, title.find('\n')); options = approval->answers(); }
    } else if (method == "confirm") {
        kind = DecisionKind::Approval; body = opt(r, "message").value_or(""); options = {"yes", "no"};
    } else if (method == "editor") {
        kind = DecisionKind::Plan; body = opt(r, "prefill").value_or(""); timeout.reset();
    } else if (method == "ask") {
        auto qs = questions(r);
        if (qs.size() == 1) {
            const auto& q = qs.front(); title = q.header.value_or(q.question); body = q.question; options = q.labels; multi = q.multi;
        } else {
            kind = DecisionKind::Form; title = "Questions"; body.clear();
            for (const auto& q : qs) { if (!body.empty()) body += '\n'; body += q.question; }
            fields = form_fields(qs);
        }
    }
    Attrs attrs{{std::string(attr::KIND), kind}, {std::string(attr::STATUS), DecisionStatus::Waiting},
        {std::string(attr::REQUEST_ID), id}, {std::string(attr::TITLE), std::move(title)},
        {std::string(attr::OPTIONS), options}, {std::string(attr::MULTI), multi}};
    if (timeout) attrs.emplace(attr::TIMEOUT_MS, static_cast<std::int64_t>(*timeout));
    if (fields) attrs.emplace(attr::FIELDS, json(*fields));
    LOA_COMMIT(node, w.insert(*t, ElementKind::Decision, std::move(attrs), std::move(body)));
    open_.decisions[id] = *node;
    open_.requests.emplace(*node, r); ledger_.wait(*node);
    LOA_CHECK_COMMIT(w.set(*t, attr::STATUS, TurnStatus::Waiting)); return {};
}

Result<Reply> Mapper::reply(NodeId decision, const Answer& answer) const {
    auto it = open_.requests.find(decision);
    if (it == open_.requests.end()) return std::unexpected(::loa::Error(::loa::Errc::not_found, "unknown decision " + ::loa::core::to_string(decision)));
    const J& req = it->second;
    const auto method = opt(req, "method").value_or("");
    const auto id = opt(req, "id").value_or("");
    const std::string* first = answer.values.empty() ? nullptr : &answer.values.front();
    bool approval = false;
    J response = cancelled(id);
    if (method == "select") {
        const auto options = strings(req, "options");
        if (auto a = Approval::of(options)) {
            approval = true;
            if (first) {
                auto label = a->label(*first);
                if (!label) return std::unexpected(::loa::Error(::loa::Errc::protocol, "`" + *first + "` isn't an answer to this decision"));
                response = ui_response(id, "value", *label);
            }
        } else if (first) {
            const bool listed = std::ranges::find(options, *first) != options.end();
            response = ui_response(id, "value", !listed && std::ranges::find(options, OTHER) != options.end() ? std::string(OTHER) : *first);
        }
    } else if (method == "input" || method == "editor") {
        if (first) response = ui_response(id, "value", *first);
    } else if (method == "confirm") {
        approval = true;
        response = ui_response(id, "confirmed", first && (*first == answer::ALLOW_ONCE || *first == answer::ALLOW_SESSION ||
                                                          *first == answer::APPROVE || *first == "yes" || *first == "true"));
    } else if (method == "ask") {
        if (auto answers = ask_answers(questions(req), answer.values)) response = ui_response(id, "answers", J(std::move(*answers)));
    }
    std::optional<std::string> steer;
    if (approval && first && *first == answer::DENY && answer.reason && !blank(*answer.reason)) {
        auto reason = *answer.reason;
        auto start = reason.find_first_not_of(" \t\r\n"), end = reason.find_last_not_of(" \t\r\n");
        steer = "I denied that tool call: " + reason.substr(start, end - start + 1);
    }
    return Reply{std::move(response), std::move(steer)};
}
Mapper::Result Mapper::answered(const Writer& w, NodeId decision, const Answer& answer) {
    LOA_CHECK_COMMIT(w.set(decision, attr::ANSWER, Value(answer.values)));
    LOA_CHECK_COMMIT(w.set(decision, attr::BY, answer.by));
    LOA_CHECK_COMMIT(w.set(decision, attr::STATUS, DecisionStatus::Answered));
    if (answer.reason) LOA_CHECK_COMMIT(w.set(decision, attr::REASON, *answer.reason));
    ledger_.answered(decision);
    if (auto t = turn()) LOA_CHECK_COMMIT(w.set(*t, attr::STATUS, TurnStatus::Running));
    auto it = open_.requests.find(decision);
    if (it != open_.requests.end()) {
        const auto options = strings(it->second, "options");
        if (opt(it->second, "method") == "select" && !Approval::of(options) && !answer.values.empty() &&
            std::ranges::find(options, answer.values.front()) == options.end() && std::ranges::find(options, OTHER) != options.end())
            open_.typed = answer.values.front();
        open_.requests.erase(it);
    }
    return {};
}
std::optional<J> Mapper::auto_reply(const J& request) {
    const auto method = opt(request, "method").value_or("");
    if (!is_dialog(method)) return std::nullopt;
    auto typed = std::exchange(open_.typed, std::nullopt);
    if (typed && method == "input") return ui_response(opt(request, "id").value_or(""), "value", *typed);
    return std::nullopt;
}
Result<std::optional<Reply>> Mapper::answer(NodeId decision, const Answer& answer, const Writer& w) {
    auto r = reply(decision, answer); if (!r) return std::unexpected(r.error());
    LOA_CHECK(answered(w, decision, answer));
    return std::optional<Reply>(std::move(*r));
}
Mapper::Result Mapper::prompt_result(const Writer& w, const J& result) {
    const TurnStatus status = named<TurnStatus>(result, "status", {"completed", "aborted", "error"},
                                                {TurnStatus::Done, TurnStatus::Cancelled, TurnStatus::Error}).value_or(TurnStatus::Done);
    const auto id = opt(result, "id");
    auto queued = id ? std::find_if(queued_.begin(), queued_.end(), [&](const auto& q) { return q.first == *id; }) : queued_.end();
    if (queued != queued_.end()) {
        Prompt prompt = std::move(queued->second); queued_.erase(queued);
        auto t = w.insert(session(), ElementKind::Turn, Attrs{{std::string(attr::STATUS), status}});
        if (!t) return std::unexpected(::loa::Error(t.error()));
        LOA_CHECK_COMMIT(w.set(*t, attr::ENDED, w.now())); turns_.push_back(*t);
        LOA_CHECK_COMMIT(w.insert(*t, ElementKind::Message, Attrs{{std::string(attr::ROLE), Role::User},
            {std::string(attr::STATUS), MessageStatus::Done}, {std::string(attr::BY), prompt.by}}, prompt.text));
    } else if (!id || !open_.prompt || *open_.prompt == *id) {
        bool ran = open_.prompt.has_value();
        LOA_CHECK(finish(w, status));
        if (ran && flag(result, "agentInvoked") && status == TurnStatus::Done && rename_ == Rename::Idle) rename_ = Rename::Due;
    }
    if (const J* e = field(result, "error"); e && e->is_object()) {
        LOA_CHECK(ext(w, "prompt_error", obj({{"message", opt(*e, "message").value_or("")}, {"provider", nullable(opt(*e, "provider"))},
            {"model", nullable(opt(*e, "model"))}, {"code", nullable(opt(*e, "code"))}, {"retryable", flag(*e, "retryable")}})));
    }
    return {};
}
Result<std::vector<Reply>> Mapper::apply(Input input, const Writer& w) {
    std::vector<Reply> replies;
    if (auto* sent = std::get_if<Sent>(&input)) queued_.emplace_back(std::move(sent->id), std::move(sent->prompt));
    else if (auto* answered_input = std::get_if<Answered>(&input)) {
        auto it = open_.decisions.find(answered_input->request);
        if (it == open_.decisions.end()) return std::unexpected(::loa::Error(::loa::Errc::protocol, "no dialog `" + answered_input->request + "`"));
        auto r = answer(it->second, answered_input->answer, w); if (!r) return std::unexpected(r.error());
        if (*r) replies.push_back(std::move(**r));
    } else if (auto* frame = std::get_if<InputFrame>(&input)) {
        const J& f = frame->frame;
        if (opt(f, "type") != "extension_ui_request") LOA_CHECK(event(w, f));
        else if (!str(field(f, "id")) || !str(field(f, "method"))) LOA_CHECK(unknown(w, f));
        else if (auto response = auto_reply(f)) replies.push_back(Reply{std::move(*response), std::nullopt});
        else LOA_CHECK(ui(w, f));
    }
    return replies;
}
Input input_from_json(J raw) {
    const auto tag = opt(raw, "$");
    if (tag == "send") return Sent{opt(raw, "id").value_or(""), loa::contracts::Prompt{opt(raw, "text").value_or(""), {}, "owner"}};
    if (tag == "answer")
        return Answered{opt(raw, "request").value_or(""), loa::contracts::Answer{{}, strings(raw, "values"), opt(raw, "reason"), opt(raw, "by").value_or("owner")}};
    return InputFrame{std::move(raw)};
}

} // namespace loa::harness::omp
