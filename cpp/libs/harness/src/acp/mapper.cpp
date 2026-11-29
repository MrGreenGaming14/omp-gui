#include "mapper.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <tuple>
#include <utility>

#include "loa/core/schema.hpp"

namespace loa::harness::acp {

namespace {

using namespace loa::core;
using loa::Error;
using loa::runtime::json::Object;
using kit::attrs_of;
namespace json = loa::runtime::json;
using Out = loa::Result<>;
using Replies = loa::Result<std::vector<Reply>>;

constexpr std::string_view HARNESS = "acp";
constexpr std::string_view X_OPTION_IDS = "x-acp-option-ids", X_OPTION_KINDS = "x-acp-option-kinds",
                           X_OPTION = "x-acp-option", X_STOP_REASON = "x-acp-stop-reason", X_PRIORITY = "x-acp-priority";

const std::string* str_of(const Json& v, std::string_view key) {
    const Json* item = v.find(key);
    return item ? item->as_string() : nullptr;
}

bool is_str(const Json* v, std::string_view s) { return v && v->as_string() && *v->as_string() == s; }

Out ext_contents(const DomWriter& w, NodeId node, std::vector<Json>& items) {
    for (auto& item : items) {
        LOA_CHECK(w.ext(node, HARNESS, "tool_call_content", kit::jx::canonical(std::move(item))));
    }
    return {};
}

// Writes the `<result>` of a finished call; content without a text form (diffs, terminals,
// resources) goes to `<ext>` children.
Out finish_call(const DomWriter& w, NodeId node, CallStatus status, std::vector<Json> content, std::optional<Json> raw_output) {
    std::vector<Json> other;
    std::string text;
    bool first = true;
    for (auto& item : content) {
        const Json* inner = item.find("content");
        const Json* t = inner ? inner->find("text") : nullptr;
        if (is_str(item.find("type"), "content") && t && t->as_string()) {
            if (!first) text += '\n';
            text += *t->as_string();
            first = false;
        } else {
            other.push_back(std::move(item));
        }
    }
    Attrs attrs = attrs_of({{attr::IS_ERROR, Value(status == CallStatus::Error)}});
    if (raw_output && text.empty()) {
        if (raw_output->as_string()) {
            text = *raw_output->as_string();
        } else {
            attrs.insert_or_assign(std::string(attr::FORMAT), Value("json"));
            text = json::dump(*raw_output);
        }
    }
    LOA_CHECK(w.insert(node, ElementKind::Result, std::move(attrs), std::move(text)));
    LOA_CHECK(ext_contents(w, node, other));
    return w.close(node, status);
}

constexpr std::string_view TOOL_STATUSES[] = {"pending", "in_progress", "completed", "failed"};
constexpr std::string_view OPTION_KINDS[] = {"allow_once", "allow_always", "reject_once", "reject_always"};

// A tool call or update: `toolCallId` and well-typed optional fields.
bool tool_call_ok(const Json& v) {
    auto opt_is = [&](std::string_view key, auto pred) {
        const Json* f = v.find(key);
        return !f || f->is_null() || pred(*f);
    };
    auto is_str = [](const Json& f) { return f.is_string(); };
    return v.is_object() && kit::jx::str(v, "/toolCallId") && opt_is("title", is_str) && opt_is("name", is_str) &&
           opt_is("kind", is_str) && opt_is("content", [](const Json& f) { return f.is_array(); }) &&
           opt_is("status", [](const Json& f) { return f.as_string() && std::ranges::contains(TOOL_STATUSES, *f.as_string()); });
}

struct PermissionOption {
    std::string option_id, name, kind;
};

// The canonical answer an option kind stands for.
std::string_view canonical(std::string_view kind) {
    if (kind == "allow_once") return answer::ALLOW_ONCE;
    return kind == "allow_always" ? answer::ALLOW_SESSION : answer::DENY;
}

// The offered option `value` names: its id, its label, or a canonical answer by option kind.
const PermissionOption* pick_option(const std::vector<PermissionOption>& options, std::string_view value) {
    for (const auto& o : options)
        if (o.option_id == value) return &o;
    for (const auto& o : options)
        if (o.name == value) return &o;
    for (const auto& o : options)
        if (canonical(o.kind) == value) return &o;
    return nullptr;
}

} // namespace

Input decode_fixture(Json raw) {
    auto text = [&](std::string_view key) -> std::optional<std::string> {
        if (const std::string* s = str_of(raw, key)) return *s;
        return std::nullopt;
    };
    auto take = [&](std::string_view key) -> Json {
        const Json* item = raw.find(key);
        return item ? *item : Json();
    };
    const std::string kind = text("$").value_or("");
    if (kind == "send") return input::Prompt{"1", contracts::Prompt{text("text").value_or(""), {}, "owner"}};
    if (kind == "result") {
        if (auto error = text("error")) return input::Response{"1", std::unexpected(std::move(*error))};
        return input::Response{"1", take("result")};
    }
    if (kind == "interrupt") return input::Interrupt{};
    if (kind == "closed") return input::Closed{false};
    if (kind == "load") return input::Load{"99"};
    if (kind == "loaded") return input::Response{"99", Json()};
    if (kind == "answer") {
        std::vector<std::string> values;
        if (const Json* list = raw.find("values"); list && list->as_array())
            for (const auto& v : *list->as_array())
                if (v.as_string()) values.push_back(*v.as_string());
        return input::Answer{take("request"), contracts::Answer{{}, std::move(values), text("reason"), text("by").value_or("owner")}};
    }
    if (is_str(raw.find("method"), "session/update")) return input::Update{take("params")};
    return input::Permission{take("id"), take("params")};
}

struct AcpMapper::Impl {
    struct Stop { std::string reason; };
    struct Failed { std::string message; };
    struct Gone { bool shutdown; };
    using TurnEnd = std::variant<Stop, Failed, Gone>;
    struct Call {
        NodeId node;
        std::optional<NodeId> input;
        CallStatus status;
        std::vector<Json> content;
        std::optional<Json> raw_output;
    };
    struct Turn {
        std::optional<std::tuple<NodeId, MessageKind, std::optional<std::string>>> message;
        // In insertion order.
        std::vector<std::pair<std::string, Call>> calls;
        // The `session/prompt` request whose response ends the turn.
        std::optional<std::string> prompt;
        bool interrupted = false;
        Call* call(std::string_view id) {
            for (auto& [key, call] : calls)
                if (key == id) return &call;
            return nullptr;
        }
    };
    struct Todo {
        NodeId node;
        std::string text;
        TodoState state;
        std::optional<std::string> priority;
    };
    struct Pending {
        Json rpc_id;
        std::vector<PermissionOption> options;
    };

    kit::TurnLedger<std::string> ledger;
    Turn turn;
    std::optional<std::string> model, native, mode_id;
    std::vector<Todo> todos;
    std::map<NodeId, Pending> decisions;
    // A running `session/load`, whose replayed history is skipped.
    std::optional<std::string> replay;

    NodeId root() const { return ledger.session; }
    std::optional<NodeId> turn_node() const {
        const auto* t = ledger.turn();
        return t ? std::optional(t->node) : std::nullopt;
    }
    Out ext_here(const DomWriter& w, std::string_view kind, std::string raw) const {
        return w.ext(turn_node().value_or(root()), HARNESS, kind, std::move(raw)).transform([](auto&&) {});
    }
    Out close_message(const DomWriter& w) {
        if (!turn.message) return {};
        LOA_CHECK(w.set(std::get<0>(*turn.message), attr::STATUS, Value(MessageStatus::Done)));
        turn.message.reset();
        return {};
    }

    Out mode_changed(const DomWriter& w, std::string_view id) {
        if (mode_id == id) return {};
        mode_id = std::string(id);
        LOA_CHECK(w.set(root(), X_MODE, Value(id)));
        return w.set(root(), attr::MODE, Value(id == "plan" ? SessionMode::Plan : SessionMode::Normal));
    }

    Replies end_turn(const DomWriter& w, TurnEnd end) {
        auto node = turn_node();
        if (!node) return std::vector<Reply>{};
        Turn ended = std::exchange(turn, Turn{});
        const auto* stop = std::get_if<Stop>(&end);
        const auto* gone = std::get_if<Gone>(&end);
        const bool cancelled = ended.interrupted || (stop && stop->reason == "cancelled") || (gone && gone->shutdown);
        // Truncated output is still a complete message; the turn records why it stopped.
        auto [turn_status, message_status] = cancelled ? std::pair{TurnStatus::Cancelled, MessageStatus::Cancelled}
            : stop && stop->reason == "end_turn" ? std::pair{TurnStatus::Done, MessageStatus::Done}
            : stop ? std::pair{TurnStatus::Error, MessageStatus::Done}
                   : std::pair{TurnStatus::Error, MessageStatus::Error};
        if (ended.message) LOA_CHECK(w.set(std::get<0>(*ended.message), attr::STATUS, Value(message_status)));
        for (const auto& [id, call] : ended.calls)
            if (call.status == CallStatus::Pending || call.status == CallStatus::Running)
                LOA_CHECK(w.close(call.node, Value(CallStatus::Cancelled)));
        LOA_BIND(replies, cancel_decisions(w));
        if (stop && stop->reason != "end_turn") {
            LOA_CHECK(w.set(*node, X_STOP_REASON, Value(stop->reason)));
        } else if (const auto* failed = std::get_if<Failed>(&end)) {
            LOA_CHECK(w.ext(*node, HARNESS, "error", failed->message));
        } else if (gone && !gone->shutdown) {
            LOA_CHECK(w.ext(*node, HARNESS, "error", "the agent exited"));
        }
        LOA_CHECK(ledger.end_turn(w, turn_status));
        return replies;
    }

    Replies cancel_decisions(const DomWriter& w) {
        std::vector<Reply> replies;
        for (auto& [node, pending] : std::exchange(decisions, {})) {
            LOA_CHECK(w.close(node, Value(DecisionStatus::Cancelled)));
            ledger.answered(node);
            replies.emplace_back(reply::Respond{std::move(pending.rpc_id), Json(Object{{"outcome", Object{{"outcome", "cancelled"}}}})});
        }
        if (const auto* t = ledger.turn(); t && !replies.empty()) LOA_CHECK(w.set(t->node, attr::STATUS, Value(TurnStatus::Running)));
        return replies;
    }

    Out update(const DomWriter& w, Json update) {
        const std::string* kind_ptr = str_of(update, "sessionUpdate");
        if (!kind_ptr) return ext_here(w, "malformed", json::dump(update));
        const std::string kind = *kind_ptr;
        auto kept = [&](const std::string& e) { return e + ": " + json::dump(update); };
        if (kind == "agent_message_chunk") return chunk(w, MessageKind::Text, kind, update);
        if (kind == "agent_thought_chunk") return chunk(w, MessageKind::Thinking, kind, update);
        if (kind == "tool_call" || kind == "tool_call_update") {
            // Malformed, or outside any turn: keep it raw.
            if (tool_call_ok(update) && turn_node()) return tool_call(w, update).transform([](auto&&) {});
            return ext_here(w, kind, json::dump(update));
        }
        if (kind == "plan") return plan(w, update);
        if (kind == "current_mode_update") {
            auto mode = kit::jx::sv(update, "/currentModeId");
            return mode ? mode_changed(w, *mode) : ext_here(w, kind, kept("missing field `currentModeId`"));
        }
        if (kind == "session_info_update") {
            if (auto title = kit::jx::sv(update, "/title")) return w.set(root(), attr::TITLE, Value(*title));
            return ext_here(w, kind, json::dump(update));
        }
        if (auto* object = update.as_object())
            std::erase_if(*object, [](const auto& field) { return field.first == "sessionUpdate"; });
        return ext_here(w, kind, json::dump(update));
    }

    Out chunk(const DomWriter& w, MessageKind kind, std::string_view update_kind, const Json& update) {
        std::optional<std::string> message_id;
        if (const std::string* id = str_of(update, "messageId")) message_id = *id;
        const Json* content = update.find("content");
        const std::string* text = content && is_str(content->find("type"), "text") ? str_of(*content, "text") : nullptr;
        if (!text) return ext_here(w, update_kind, json::dump(update));
        auto t = turn_node();
        if (!t) return w.ext(root(), HARNESS, update_kind, *text).transform([](auto&&) {});
        if (turn.message) {
            const auto& [node, open_kind, open_id] = *turn.message;
            if (open_kind == kind && (!message_id || !open_id || *open_id == *message_id)) return w.append(node, *text);
        }
        LOA_CHECK(close_message(w));
        Attrs attrs = attrs_of({{attr::ROLE, Value(Role::Assistant)}, {attr::STATUS, Value(MessageStatus::Streaming)}});
        if (kind == MessageKind::Thinking) attrs.insert_or_assign(std::string(attr::KIND), Value(kind));
        if (model) attrs.insert_or_assign(std::string(attr::MODEL), Value(*model));
        if (message_id) attrs.insert_or_assign(std::string(attr::ID), Value(*message_id));
        LOA_BIND(node, w.insert(*t, ElementKind::Message, std::move(attrs), *text));
        turn.message.emplace(*node, kind, std::move(message_id));
        return {};
    }

    // A checked (`tool_call_ok`) tool call or update.
    loa::Result<std::optional<NodeId>> tool_call(const DomWriter& w, const Json& fields) {
        auto t = turn_node();
        if (!t) return std::nullopt;
        const std::string id = kit::jx::str_or(fields, "/toolCallId");
        auto tool = kit::jx::opt(fields, "/name");
        if (!tool) tool = kit::jx::opt(fields, "/kind");
        const auto title = kit::jx::opt(fields, "/title");
        NodeId node;
        if (Call* call = turn.call(id)) {
            node = call->node;
            if (title) LOA_CHECK(w.set(node, attr::TITLE, Value(*title)));
            if (tool) LOA_CHECK(w.set(node, attr::TOOL, Value(*tool)));
        } else {
            LOA_CHECK(close_message(w));
            Attrs attrs = attrs_of({{attr::TOOL, Value(tool.value_or("other"))}, {attr::CALL_ID, Value(id)},
                                    {attr::TITLE, Value(title.value_or(id))},
                                    {attr::STATUS, Value(CallStatus::Pending)}, {attr::STARTED, Value(w.now())}});
            LOA_BIND(inserted, w.insert(*t, ElementKind::Call, std::move(attrs), ""));
            node = *inserted;
            turn.calls.emplace_back(id, Call{node, std::nullopt, CallStatus::Pending, {}, std::nullopt});
        }
        Call& call = *turn.call(id);
        if (const Json* raw_input = fields.find("rawInput"); raw_input && !raw_input->is_null()) {
            std::string input = json::dump(*raw_input);
            if (call.input) {
                LOA_CHECK(w.set_text(*call.input, std::move(input)));
            } else {
                LOA_BIND(inserted, w.insert(node, ElementKind::Input, attrs_of({{attr::FORMAT, Value("json")}}), std::move(input)));
                call.input = *inserted;
            }
        }
        if (const Json* content = fields.find("content"); content && content->as_array()) call.content = *content->as_array();
        if (const Json* raw_output = fields.find("rawOutput"); raw_output && !raw_output->is_null()) call.raw_output = *raw_output;
        const auto native = kit::jx::sv(fields, "/status");
        if (!native || native == "pending") return node;
        const CallStatus status = native == "in_progress" ? CallStatus::Running : native == "completed" ? CallStatus::Done : CallStatus::Error;
        if (call.status == status || call.status == CallStatus::Done || call.status == CallStatus::Error) return node;
        call.status = status;
        if (status == CallStatus::Running) LOA_CHECK(w.set(node, attr::STATUS, Value(status)));
        else LOA_CHECK(finish_call(w, node, status, std::exchange(call.content, {}), std::exchange(call.raw_output, std::nullopt)));
        return node;
    }

    struct PlanEntry {
        std::string content;
        std::optional<std::string> priority;
        TodoState state;
    };
    Out plan(const DomWriter& w, const Json& update) {
        std::vector<PlanEntry> entries;
        const Json* list = update.find("entries");
        if (list && !list->as_array()) return ext_here(w, "plan", "plan: `entries` isn't a list: " + json::dump(update));
        for (const Json& e : kit::jx::items(update, "/entries")) {
            auto content = kit::jx::opt(e, "/content");
            auto status = kit::jx::sv(e, "/status");
            if (!content || (status != "pending" && status != "in_progress" && status != "completed"))
                return ext_here(w, "plan", "plan: malformed entry: " + json::dump(update));
            entries.push_back({std::move(*content), kit::jx::opt(e, "/priority"),
                               status == "in_progress" ? TodoState::InProgress : status == "completed" ? TodoState::Done : TodoState::Pending});
        }
        for (std::size_t index = 0; index < entries.size(); ++index) {
            auto& entry = entries[index];
            const TodoState state = entry.state;
            if (index >= todos.size()) {
                Attrs attrs = attrs_of({{attr::STATE, Value(state)}});
                if (entry.priority) attrs.insert_or_assign(std::string(X_PRIORITY), Value(*entry.priority));
                LOA_BIND(node, w.insert(root(), ElementKind::Todo, std::move(attrs), entry.content));
                todos.push_back({*node, std::move(entry.content), state, std::move(entry.priority)});
                continue;
            }
            Todo& todo = todos[index];
            if (todo.text != entry.content) LOA_CHECK(w.set_text(todo.node, entry.content));
            if (todo.state != state) LOA_CHECK(w.set(todo.node, attr::STATE, Value(state)));
            if (todo.priority != entry.priority) {
                if (entry.priority) LOA_CHECK(w.set(todo.node, X_PRIORITY, Value(*entry.priority)));
                else LOA_CHECK(w.clear(todo.node, X_PRIORITY));
            }
            todo = Todo{todo.node, std::move(entry.content), state, std::move(entry.priority)};
        }
        const std::size_t keep = std::min(entries.size(), todos.size());
        for (std::size_t i = keep; i < todos.size(); ++i) LOA_CHECK(w.remove(todos[i].node));
        todos.erase(todos.begin() + static_cast<std::ptrdiff_t>(keep), todos.end());
        return {};
    }

    // `{toolCall, options: [{optionId, name, kind}…]}`, checked by `apply`.
    Out permission(const DomWriter& w, Json rpc_id, const Json& tool, std::vector<PermissionOption> offered) {
        auto title = kit::jx::opt(tool, "/title");
        std::optional<std::string> input;
        if (const Json* raw_input = tool.find("rawInput"); raw_input && !raw_input->is_null()) input = json::dump(*raw_input);
        std::vector<Json> content = kit::jx::items(tool, "/content");
        // The request's tool call doubles as an update: it may be the first the client hears of it.
        std::optional<NodeId> call;
        if (Call* known = turn.call(kit::jx::str_or(tool, "/toolCallId"))) {
            call = known->node;
        } else {
            LOA_BIND(inserted, tool_call(w, tool));
            call = *inserted;
        }
        std::vector<std::string> ids, kinds, options;
        for (const auto& o : offered) {
            ids.push_back(o.option_id);
            kinds.push_back(o.kind);
        }
        for (std::string_view a : {answer::ALLOW_ONCE, answer::ALLOW_SESSION, answer::DENY})
            if (std::ranges::any_of(offered, [&](const auto& o) { return canonical(o.kind) == a; })) options.emplace_back(a);
        Attrs attrs = attrs_of({{attr::KIND, Value(DecisionKind::Approval)}, {attr::STATUS, Value(DecisionStatus::Waiting)},
                                {attr::OPTIONS, Value(options)}, {X_OPTION_IDS, Value(ids)}, {X_OPTION_KINDS, Value(kinds)},
                                {attr::REQUEST_ID, Value(rpc_id.as_string() ? *rpc_id.as_string() : json::dump(rpc_id))},
                                {attr::CREATED, Value(w.now())}});
        if (call) attrs.insert_or_assign(std::string(attr::CALL), Value(*call));
        if (title) attrs.insert_or_assign(std::string(attr::TITLE), Value(*title));
        LOA_BIND(node, w.insert(call ? *call : turn_node().value_or(root()), ElementKind::Decision, std::move(attrs), input.value_or("")));
        LOA_CHECK(ext_contents(w, *node, content));
        if (auto t = turn_node()) LOA_CHECK(w.set(*t, attr::STATUS, Value(TurnStatus::Waiting)));
        ledger.wait(*node);
        decisions.insert_or_assign(*node, Pending{std::move(rpc_id), std::move(offered)});
        return {};
    }

    loa::Result<std::vector<Reply>> apply(Input& in, const DomWriter& w);
};

AcpMapper::AcpMapper(NodeId root, std::optional<std::string> model)
    : impl_(std::make_unique<Impl>(Impl{.ledger = kit::TurnLedger<std::string>(root), .model = std::move(model)})) {}
AcpMapper::AcpMapper(AcpMapper&&) noexcept = default;
AcpMapper::~AcpMapper() = default;

const kit::TurnLedger<std::string>& AcpMapper::ledger() const { return impl_->ledger; }
kit::TurnLedger<std::string>& AcpMapper::ledger_mut() { return impl_->ledger; }
void AcpMapper::adopt_native(std::string_view id) { impl_->native = std::string(id); }

std::optional<std::string_view> AcpMapper::mode_id() const {
    if (impl_->mode_id) return std::string_view(*impl_->mode_id);
    return std::nullopt;
}

loa::Result<std::vector<Reply>> AcpMapper::apply(Input in, const DomWriter& w) {
    auto* answered = std::get_if<input::Answer>(&in);
    if (!answered) return impl_->apply(in, w);
    std::optional<NodeId> node;
    for (const auto& [id, pending] : impl_->decisions)
        if (pending.rpc_id == answered->request) {
            node = id;
            break;
        }
    if (!node) return std::unexpected(::loa::Error(::loa::Errc::protocol, "no permission request " + json::dump(answered->request)));
    LOA_BIND(reply, answer(*node, answered->answer, w));
    std::vector<Reply> out;
    if (*reply) out.push_back(std::move(**reply));
    return out;
}

loa::Result<std::vector<Reply>> AcpMapper::Impl::apply(Input& in, const DomWriter& w) {
    auto lift = [](auto r) -> loa::Result<std::vector<Reply>> {
        if (!r) return std::unexpected(std::move(r).error());
        if constexpr (std::is_same_v<std::remove_cvref_t<decltype(*r)>, std::vector<Reply>>) return std::move(*r);
        else return std::vector<Reply>{};
    };
    if (auto* prompt = std::get_if<input::Prompt>(&in)) {
        LOA_COMMIT(t, ledger.begin(w, prompt->prompt));
        LOA_CHECK_COMMIT(w.set(*t, attr::STARTED, Value(w.now())));
        turn = Turn{};
        turn.prompt = std::move(prompt->id);
        return std::vector<Reply>{};
    }
    if (auto* response = std::get_if<input::Response>(&in)) {
        if (replay == response->id) replay.reset();
        if (turn.prompt != response->id || !ledger.turn()) return std::vector<Reply>{};
        if (!response->result) return lift(end_turn(w, Failed{std::move(response->result).error()}));
        auto reason = kit::jx::opt(*response->result, "/stopReason");
        constexpr std::string_view reasons[] = {"end_turn", "max_tokens", "max_turn_requests", "refusal", "cancelled"};
        if (!reason || !std::ranges::contains(reasons, *reason))
            return lift(end_turn(w, Failed{"malformed session/prompt response: no known stopReason"}));
        return lift(end_turn(w, Stop{std::move(*reason)}));
    }
    if (auto* load = std::get_if<input::Load>(&in)) {
        replay = std::move(load->id);
        return std::vector<Reply>{};
    }
    if (std::holds_alternative<input::Interrupt>(in)) {
        if (!ledger.turn()) return std::vector<Reply>{};
        turn.interrupted = true;
        LOA_COMMIT(replies, cancel_decisions(w));
        replies->emplace_back(reply::Cancel{});
        return std::move(*replies);
    }
    if (auto* closed = std::get_if<input::Closed>(&in)) {
        LOA_COMMIT(replies, end_turn(w, Gone{closed->shutdown}));
        ledger.close();
        return std::move(*replies);
    }
    if (auto* u = std::get_if<input::Update>(&in)) {
        const std::string* theirs = str_of(u->params, "sessionId");
        const bool ours = !native || !theirs || *native == *theirs;
        const Json* body = u->params.find("update");
        if (ours && !replay && body) return lift(update(w, *body));
        return std::vector<Reply>{};
    }
    auto& p = std::get<input::Permission>(in);
    const Json* tool = p.params.find("toolCall");
    const Json* list = p.params.find("options");
    std::vector<PermissionOption> offered;
    for (const Json& o : list && list->as_array() ? *list->as_array() : json::Array{}) {
        auto id = kit::jx::opt(o, "/optionId"), name = kit::jx::opt(o, "/name"), kind = kit::jx::opt(o, "/kind");
        if (!id || !name || !kind || !std::ranges::contains(OPTION_KINDS, *kind)) {
            offered.clear();
            break;
        }
        offered.push_back({std::move(*id), std::move(*name), std::move(*kind)});
    }
    if (!tool || !tool_call_ok(*tool) || !list || !list->as_array() || offered.size() != list->as_array()->size())
        return std::vector<Reply>{reply::Reject{std::move(p.id), "malformed session/request_permission params"}};
    return lift(permission(w, std::move(p.id), *tool, std::move(offered)));
}

loa::Result<std::optional<Reply>> AcpMapper::answer(NodeId decision, const contracts::Answer& answer, const DomWriter& w) {
    Impl& m = *impl_;
    auto it = m.decisions.find(decision);
    if (it == m.decisions.end()) return std::unexpected(::loa::Error(::loa::Errc::not_found, "unknown decision " + ::loa::core::to_string(decision)));
    if (answer.values.empty()) return std::unexpected(::loa::Error(::loa::Errc::protocol, "the answer is empty"));
    const std::string& value = answer.values.front();
    const auto* picked = pick_option(it->second.options, value);
    if (!picked) return std::unexpected(::loa::Error(::loa::Errc::protocol, std::format("`{}` matches none of the offered options", value)));
    const PermissionOption option = *picked;
    Json rpc_id = std::move(it->second.rpc_id);
    m.decisions.erase(it);
    auto write = [&]() -> Out {
        LOA_CHECK(w.set(decision, attr::ANSWER, Value(std::vector<std::string>{std::string(canonical(option.kind))})));
        LOA_CHECK(w.set(decision, X_OPTION, Value(option.option_id)));
        if (!answer.by.empty()) LOA_CHECK(w.set(decision, attr::BY, Value(answer.by)));
        if (answer.reason) LOA_CHECK(w.set(decision, attr::REASON, Value(*answer.reason)));
        LOA_CHECK(w.close(decision, Value(DecisionStatus::Answered)));
        m.ledger.answered(decision);
        if (const auto* t = m.ledger.turn(); t && m.decisions.empty()) LOA_CHECK(w.set(t->node, attr::STATUS, Value(TurnStatus::Running)));
        return {};
    };
    LOA_CHECK_COMMIT(write());
    Json result(Object{{"outcome", Object{{"optionId", option.option_id}, {"outcome", "selected"}}}});
    return Reply(reply::Respond{std::move(rpc_id), std::move(result)});
}

void AcpMapper::adopt(const Dom& dom) {
    impl_->todos.clear();
    for (const Node* todo : dom.children_of_kind(root(), ElementKind::Todo)) {
        auto state = todo->str_attr(attr::STATE);
        auto parsed = state ? parse<TodoState>(*state) : std::nullopt;
        auto priority = todo->str_attr(X_PRIORITY);
        impl_->todos.push_back({todo->id, todo->text, parsed.value_or(TodoState::Pending),
                                priority ? std::optional<std::string>(*priority) : std::nullopt});
    }
    const Node* node = dom.get(root());
    auto mode = node ? node->str_attr(X_MODE) : std::nullopt;
    impl_->mode_id = mode ? std::optional<std::string>(*mode) : std::nullopt;
}

loa::Result<> AcpMapper::set_native(const DomWriter& w, std::string_view id) {
    impl_->native = std::string(id);
    return w.set(root(), attr::NATIVE_ID, Value(id));
}

loa::Result<> AcpMapper::model_changed(const DomWriter& w, std::string_view model) {
    if (impl_->model == model) return {};
    impl_->model = std::string(model);
    return w.set(root(), attr::MODEL, Value(model));
}

loa::Result<> AcpMapper::mode_changed(const DomWriter& w, std::string_view id) { return impl_->mode_changed(w, id); }

} // namespace loa::harness::acp
