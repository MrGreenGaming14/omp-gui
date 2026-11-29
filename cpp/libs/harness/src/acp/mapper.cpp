#include "loa/harness/acp/mapper.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <tuple>
#include <utility>

#include "loa/core/schema.hpp"
#include "../kit/try.hpp"
#include "wire.hpp"

namespace loa::harness::acp {

namespace {

using namespace loa::core;
using loa::contracts::AdapterError;
using loa::runtime::json::Object;
namespace json = loa::runtime::json;
using Out = std::expected<void, CommitError>;
using Replies = std::expected<std::vector<Reply>, CommitError>;

constexpr std::string_view HARNESS = "acp";
constexpr std::string_view X_OPTION_IDS = "x-acp-option-ids", X_OPTION_KINDS = "x-acp-option-kinds",
                           X_OPTION = "x-acp-option", X_STOP_REASON = "x-acp-stop-reason", X_PRIORITY = "x-acp-priority";

const std::string* str_of(const Json& v, std::string_view key) {
    const Json* item = v.find(key);
    return item ? item->as_string() : nullptr;
}

bool is_str(const Json* v, std::string_view s) { return v && v->as_string() && *v->as_string() == s; }

// `value` with every object's keys sorted, recursively (serde's `sort_all_objects`).
void sort_all_objects(Json& value) {
    if (auto* array = value.as_array()) {
        for (auto& item : *array) sort_all_objects(item);
    } else if (auto* object = value.as_object()) {
        for (auto& [key, item] : *object) sort_all_objects(item);
        std::ranges::stable_sort(*object, {}, [](const auto& field) -> const std::string& { return field.first; });
    }
}

Out ext_contents(const DomWriter& w, NodeId node, std::vector<Json>& items) {
    for (auto& item : items) {
        sort_all_objects(item);
        LOA_CHECK(w.ext(node, HARNESS, "tool_call_content", json::dump(item)));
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
    Attrs attrs{{std::string(attr::IS_ERROR), Value(status == CallStatus::Error)}};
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

using OptionKind = wire::PermissionOptionKind;

// The canonical answer an option kind stands for.
std::string_view canonical(OptionKind kind) {
    if (kind == OptionKind::AllowOnce) return answer::ALLOW_ONCE;
    return kind == OptionKind::AllowAlways ? answer::ALLOW_SESSION : answer::DENY;
}

// The offered option `value` names: its id, its label, or a canonical answer by option kind.
const wire::PermissionOption* pick_option(const std::vector<wire::PermissionOption>& options, std::string_view value) {
    for (const auto& o : options)
        if (o.option_id == value) return &o;
    for (const auto& o : options)
        if (o.name == value) return &o;
    std::vector<OptionKind> kinds;
    if (value == answer::ALLOW_ONCE) kinds = {OptionKind::AllowOnce};
    else if (value == answer::ALLOW_SESSION) kinds = {OptionKind::AllowAlways};
    else if (value == answer::DENY) kinds = {OptionKind::RejectOnce, OptionKind::RejectAlways};
    for (OptionKind kind : kinds)
        for (const auto& o : options)
            if (o.kind == kind) return &o;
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
        return input::Answer{take("request"), contracts::Answer{std::move(values), text("reason"), text("by").value_or("owner")}};
    }
    if (is_str(raw.find("method"), "session/update")) return input::Update{take("params")};
    return input::Permission{take("id"), take("params")};
}

struct AcpMapper::Impl {
    struct Stop { wire::StopReason reason; };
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
        std::vector<wire::PermissionOption> options;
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
        const bool cancelled = ended.interrupted || (stop && stop->reason == wire::StopReason::Cancelled) || (gone && gone->shutdown);
        // Truncated output is still a complete message; the turn records why it stopped.
        auto [turn_status, message_status] = cancelled ? std::pair{TurnStatus::Cancelled, MessageStatus::Cancelled}
            : stop && stop->reason == wire::StopReason::EndTurn ? std::pair{TurnStatus::Done, MessageStatus::Done}
            : stop ? std::pair{TurnStatus::Error, MessageStatus::Done}
                   : std::pair{TurnStatus::Error, MessageStatus::Error};
        if (ended.message) LOA_CHECK(w.set(std::get<0>(*ended.message), attr::STATUS, Value(message_status)));
        for (const auto& [id, call] : ended.calls)
            if (call.status == CallStatus::Pending || call.status == CallStatus::Running)
                LOA_CHECK(w.close(call.node, Value(CallStatus::Cancelled)));
        LOA_BIND(replies, cancel_decisions(w));
        if (stop && stop->reason != wire::StopReason::EndTurn) {
            LOA_CHECK(w.set(*node, X_STOP_REASON, Value(wire::as_str(stop->reason))));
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
            auto fields = wire::decode_tool_call(update);
            if (fields && turn_node()) return tool_call(w, std::move(*fields)).transform([](auto&&) {});
            return ext_here(w, kind, json::dump(update));
        }
        if (kind == "plan") {
            auto plan = wire::decode_plan(update);
            return plan ? this->plan(w, std::move(*plan)) : ext_here(w, kind, kept(plan.error()));
        }
        if (kind == "current_mode_update") {
            auto mode = wire::Fields::of(update, "CurrentModeUpdate").and_then([](const wire::Fields& f) { return f.str("currentModeId"); });
            return mode ? mode_changed(w, *mode) : ext_here(w, kind, kept(mode.error()));
        }
        if (kind == "session_info_update") {
            auto title = wire::Fields::of(update, "SessionInfoUpdate").and_then([](const wire::Fields& f) { return f.opt_str("title"); });
            if (title && *title) return w.set(root(), attr::TITLE, Value(**title));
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
        Attrs attrs{{std::string(attr::ROLE), Value(Role::Assistant)}, {std::string(attr::STATUS), Value(MessageStatus::Streaming)}};
        if (kind == MessageKind::Thinking) attrs.insert_or_assign(std::string(attr::KIND), Value(kind));
        if (model) attrs.insert_or_assign(std::string(attr::MODEL), Value(*model));
        if (message_id) attrs.insert_or_assign(std::string(attr::ID), Value(*message_id));
        LOA_BIND(node, w.insert(*t, ElementKind::Message, std::move(attrs), *text));
        turn.message.emplace(*node, kind, std::move(message_id));
        return {};
    }

    std::expected<std::optional<NodeId>, CommitError> tool_call(const DomWriter& w, wire::ToolCallFields fields) {
        auto t = turn_node();
        if (!t) return std::nullopt;
        const std::string id = fields.tool_call_id;
        std::optional<std::string> tool = fields.name ? fields.name : fields.kind;
        NodeId node;
        if (Call* call = turn.call(id)) {
            node = call->node;
            if (fields.title) LOA_CHECK(w.set(node, attr::TITLE, Value(*fields.title)));
            if (tool) LOA_CHECK(w.set(node, attr::TOOL, Value(*tool)));
        } else {
            LOA_CHECK(close_message(w));
            Attrs attrs{{std::string(attr::TOOL), Value(tool.value_or("other"))},
                        {std::string(attr::CALL_ID), Value(id)},
                        {std::string(attr::TITLE), Value(fields.title.value_or(id))},
                        {std::string(attr::STATUS), Value(CallStatus::Pending)},
                        {std::string(attr::STARTED), Value(w.now())}};
            LOA_BIND(inserted, w.insert(*t, ElementKind::Call, std::move(attrs), ""));
            node = *inserted;
            turn.calls.emplace_back(id, Call{node, std::nullopt, CallStatus::Pending, {}, std::nullopt});
        }
        Call& call = *turn.call(id);
        if (fields.raw_input && !fields.raw_input->is_null()) {
            std::string input = json::dump(*fields.raw_input);
            if (call.input) {
                LOA_CHECK(w.set_text(*call.input, std::move(input)));
            } else {
                LOA_BIND(inserted, w.insert(node, ElementKind::Input, Attrs{{std::string(attr::FORMAT), Value("json")}}, std::move(input)));
                call.input = *inserted;
            }
        }
        if (fields.content) call.content = std::move(*fields.content);
        if (fields.raw_output && !fields.raw_output->is_null()) call.raw_output = std::move(*fields.raw_output);
        if (!fields.status || *fields.status == wire::ToolCallStatus::Pending) return node;
        const CallStatus status = *fields.status == wire::ToolCallStatus::InProgress ? CallStatus::Running
                                  : *fields.status == wire::ToolCallStatus::Completed ? CallStatus::Done
                                                                                      : CallStatus::Error;
        if (call.status == status || call.status == CallStatus::Done || call.status == CallStatus::Error) return node;
        call.status = status;
        if (status == CallStatus::Running) LOA_CHECK(w.set(node, attr::STATUS, Value(status)));
        else LOA_CHECK(finish_call(w, node, status, std::exchange(call.content, {}), std::exchange(call.raw_output, std::nullopt)));
        return node;
    }

    Out plan(const DomWriter& w, std::vector<wire::PlanEntry> entries) {
        for (std::size_t index = 0; index < entries.size(); ++index) {
            auto& entry = entries[index];
            const TodoState state = entry.status == wire::PlanEntryStatus::InProgress ? TodoState::InProgress
                                    : entry.status == wire::PlanEntryStatus::Completed ? TodoState::Done
                                                                                       : TodoState::Pending;
            if (index >= todos.size()) {
                Attrs attrs{{std::string(attr::STATE), Value(state)}};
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

    Out permission(const DomWriter& w, Json rpc_id, wire::RequestPermissionRequest request) {
        auto title = request.tool_call.title;
        std::optional<std::string> input;
        if (request.tool_call.raw_input && !request.tool_call.raw_input->is_null()) input = json::dump(*request.tool_call.raw_input);
        auto content = request.tool_call.content.value_or(std::vector<Json>{});
        // The request's tool call doubles as an update: it may be the first the client hears of it.
        std::optional<NodeId> call;
        if (Call* known = turn.call(request.tool_call.tool_call_id)) {
            call = known->node;
        } else {
            LOA_BIND(inserted, tool_call(w, std::move(request.tool_call)));
            call = *inserted;
        }
        std::vector<std::string> ids, kinds, options;
        for (const auto& o : request.options) {
            ids.push_back(o.option_id);
            kinds.emplace_back(wire::as_str(o.kind));
        }
        auto offers = [&](auto... ks) { return std::ranges::any_of(request.options, [&](const auto& o) { return ((o.kind == ks) || ...); }); };
        if (offers(OptionKind::AllowOnce)) options.emplace_back(answer::ALLOW_ONCE);
        if (offers(OptionKind::AllowAlways)) options.emplace_back(answer::ALLOW_SESSION);
        if (offers(OptionKind::RejectOnce, OptionKind::RejectAlways)) options.emplace_back(answer::DENY);
        Attrs attrs{{std::string(attr::KIND), Value(DecisionKind::Approval)},
                    {std::string(attr::STATUS), Value(DecisionStatus::Waiting)},
                    {std::string(attr::OPTIONS), Value(options)},
                    {std::string(X_OPTION_IDS), Value(ids)},
                    {std::string(X_OPTION_KINDS), Value(kinds)},
                    {std::string(attr::REQUEST_ID), Value(rpc_id.as_string() ? *rpc_id.as_string() : json::dump(rpc_id))},
                    {std::string(attr::CREATED), Value(w.now())}};
        if (call) attrs.insert_or_assign(std::string(attr::CALL), Value(*call));
        if (title) attrs.insert_or_assign(std::string(attr::TITLE), Value(*title));
        LOA_BIND(node, w.insert(call ? *call : turn_node().value_or(root()), ElementKind::Decision, std::move(attrs), input.value_or("")));
        LOA_CHECK(ext_contents(w, *node, content));
        if (auto t = turn_node()) LOA_CHECK(w.set(*t, attr::STATUS, Value(TurnStatus::Waiting)));
        ledger.wait(*node);
        decisions.insert_or_assign(*node, Pending{std::move(rpc_id), std::move(request.options)});
        return {};
    }

    contracts::Result<std::vector<Reply>> apply(Input& in, const DomWriter& w);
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

contracts::Result<std::vector<Reply>> AcpMapper::apply(Input in, const DomWriter& w) {
    auto* answered = std::get_if<input::Answer>(&in);
    if (!answered) return impl_->apply(in, w);
    std::optional<NodeId> node;
    for (const auto& [id, pending] : impl_->decisions)
        if (pending.rpc_id == answered->request) {
            node = id;
            break;
        }
    if (!node) return std::unexpected(AdapterError::Protocol{"no permission request " + json::dump(answered->request)});
    LOA_BIND(reply, answer(*node, answered->answer, w));
    std::vector<Reply> out;
    if (*reply) out.push_back(std::move(**reply));
    return out;
}

contracts::Result<std::vector<Reply>> AcpMapper::Impl::apply(Input& in, const DomWriter& w) {
    auto lift = [](auto r) -> contracts::Result<std::vector<Reply>> {
        if (!r) return std::unexpected(kit::commit_error(std::move(r).error()));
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
        auto reason = wire::decode_stop_reason(*response->result);
        if (!reason) return lift(end_turn(w, Failed{"malformed session/prompt response: " + reason.error()}));
        return lift(end_turn(w, Stop{*reason}));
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
    auto request = wire::decode_permission(p.params);
    if (!request) return std::vector<Reply>{reply::Reject{std::move(p.id), std::move(request).error()}};
    return lift(permission(w, std::move(p.id), std::move(*request)));
}

contracts::Result<std::optional<Reply>> AcpMapper::answer(NodeId decision, const contracts::Answer& answer, const DomWriter& w) {
    Impl& m = *impl_;
    auto it = m.decisions.find(decision);
    if (it == m.decisions.end()) return std::unexpected(AdapterError::UnknownDecision{decision});
    if (answer.values.empty()) return std::unexpected(AdapterError::Protocol{"the answer is empty"});
    const std::string& value = answer.values.front();
    const auto* picked = pick_option(it->second.options, value);
    if (!picked) return std::unexpected(AdapterError::Protocol{std::format("`{}` matches none of the offered options", value)});
    const wire::PermissionOption option = *picked;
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

std::expected<void, CommitError> AcpMapper::set_native(const DomWriter& w, std::string_view id) {
    impl_->native = std::string(id);
    return w.set(root(), attr::NATIVE_ID, Value(id));
}

std::expected<void, CommitError> AcpMapper::model_changed(const DomWriter& w, std::string_view model) {
    if (impl_->model == model) return {};
    impl_->model = std::string(model);
    return w.set(root(), attr::MODEL, Value(model));
}

std::expected<void, CommitError> AcpMapper::mode_changed(const DomWriter& w, std::string_view id) { return impl_->mode_changed(w, id); }

} // namespace loa::harness::acp
