#include "mapper.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <unordered_map>
#include <utility>
#include <variant>

#include "loa/core/schema.hpp"

namespace loa::harness::opencode {
namespace {
namespace attr = loa::core::attr;
using namespace loa::core;
using loa::contracts::Answer;
using K = ElementKind;
using CValue = loa::core::Value;
using json::Value;
using kit::attrs_of;
using kit::jx::int_at;
using kit::jx::sv;
using kit::jx::str_or;
using kit::jx::flag;

// `x-oc` holds the native object's fields no other attribute does; `x-revert` the pending revert.
namespace xattr {
constexpr std::string_view OC = "x-oc", MESSAGE = "x-message", PART = "x-part", NATIVE_SESSION = "x-native-session",
                           PRIORITY = "x-priority", STATUS = "x-status", INDEX = "x-index", CUSTOM = "x-custom",
                           REVERT = "x-revert", REASONING_TOKENS = "x-reasoning-tokens";
} // namespace xattr
namespace ext {
constexpr std::string_view MESSAGE = "message", PART = "part", ERROR = "error";
}

// Session fields the root's own attributes hold.
constexpr std::string_view SESSION_FIELDS[] = {"/id", "/title", "/directory", "/time/created"};
constexpr std::string_view TEXT_FIELDS[] = {"/id", "/sessionID", "/messageID", "/type", "/text"};
constexpr std::string_view EXT_FIELDS[] = {"/id", "/sessionID", "/messageID"};
constexpr std::string_view TOOL_FIELDS[] = {"/id",   "/sessionID", "/messageID",   "/type",        "/callID",
                                            "/tool", "/state/raw", "/state/title", "/state/output", "/state/error"};
constexpr std::string_view USER_FIELDS[] = {"/id", "/sessionID", "/role", "/time/created"};
constexpr std::string_view ASSISTANT_FIELDS[] = {"/id", "/sessionID"};

struct Todo {
    std::string content, status, priority;
};

// A todo list (`[{content, status, priority?}]`); `nullopt` when malformed.
std::optional<std::vector<Todo>> parse_todos(const Value* value) {
    if (!value || !value->as_array()) return std::nullopt;
    std::vector<Todo> out;
    for (const auto& todo : *value->as_array()) {
        auto content = kit::jx::opt(todo, "/content"), status = kit::jx::opt(todo, "/status");
        if (!content || !status) return std::nullopt;
        out.push_back({std::move(*content), std::move(*status), str_or(todo, "/priority")});
    }
    return out;
}

// Whether `type` is an event the mapper models and `p` carries what it needs.
bool known(std::string_view t, const Value& p) {
    if (!p.is_object()) return false;
    const auto has = [&](std::string_view ptr) { return kit::jx::str(p, ptr) != nullptr; };
    if (t == "session.created" || t == "session.updated" || t == "message.updated") return p.find("info");
    if (t == "session.status") return p.find("status");
    if (t == "message.part.updated") return p.find("part");
    if (t == "message.part.delta") return has("/field") && has("/delta");
    if (t == "todo.updated") return parse_todos(p.find("todos")).has_value();
    if (t == "permission.asked") return has("/id") && has("/sessionID") && has("/permission");
    if (t == "permission.replied") return has("/reply");
    if (t == "question.asked") {
        const Value* qs = p.find("questions");
        if (!has("/id") || !has("/sessionID") || !qs || !qs->as_array()) return false;
        for (const auto& q : *qs->as_array()) {
            if (!kit::jx::str(q, "/question")) return false;
            for (const auto& o : kit::jx::items(q, "/options"))
                if (!kit::jx::str(o, "/label")) return false;
        }
        return true;
    }
    if (t == "question.replied") {
        const Value* answers = p.find("answers");
        if (!answers || !answers->as_array()) return false;
        for (const auto& row : *answers->as_array()) {
            if (!row.as_array()) return false;
            for (const auto& item : *row.as_array())
                if (!item.as_string()) return false;
        }
        return true;
    }
    return t == "session.idle" || t == "session.error" || t == "message.removed" || t == "message.part.removed" ||
           t == "question.rejected";
}

// `provider/model` of the provider and model ids at `provider` and `model` in `v`.
std::optional<std::string> model_at(const Value& v, std::string_view provider, std::string_view model) {
    auto p = sv(v, provider);
    auto m = sv(v, model);
    if (!p || !m) return std::nullopt;
    return std::string(*p) + "/" + std::string(*m);
}

// Brings a node's text from `current` to `full`: appends when `full` extends it, else replaces it.
loa::Result<> sync_text(const DomWriter& w, NodeId node, std::string& current, std::string_view full) {
    if (full.starts_with(current)) {
        auto tail = full.substr(current.size());
        if (tail.empty()) return {};
        LOA_CHECK(w.append(node, std::string(tail)));
        current.append(tail);
        return {};
    }
    LOA_CHECK(w.set_text(node, std::string(full)));
    current = full;
    return {};
}

// Sets `key` to `value` when it differs from `current` (an absent optional `value` is left alone).
template <typename T>
loa::Result<> sync_attr(const DomWriter& w, NodeId node, std::string_view key, T& current, const T& value) {
    if (current == value) return {};
    LOA_CHECK(w.set(node, key, CValue(value)));
    current = value;
    return {};
}
template <typename T>
loa::Result<> sync_attr(const DomWriter& w, NodeId node, std::string_view key, std::optional<T>& current,
                        const std::optional<T>& value) {
    if (!value || current == value) return {};
    LOA_CHECK(w.set(node, key, CValue(*value)));
    current = value;
    return {};
}

std::optional<TodoState> todo_state(std::string_view status) {
    if (status == "completed") return TodoState::Done;
    return loa::core::parse<TodoState>(status);
}

loa::Result<NodeId> insert_result(const DomWriter& w, NodeId call, std::string_view text, bool is_error) {
    Attrs attrs;
    if (is_error) attrs.emplace(std::string(attr::IS_ERROR), CValue(true));
    return w.insert(call, K::Result, std::move(attrs), std::string(text));
}

struct ToolState {
    CallStatus status;
    std::string tool, call_id;
    std::optional<std::string> title;
    std::optional<std::int64_t> started, ended;
    std::string input, oc;
    // Output or error text, and whether it is an error.
    std::optional<std::pair<std::string, bool>> output;

    static ToolState of(const Value& part) {
        const std::string native = kit::jx::opt(part, "/state/status").value_or("pending");
        ToolState t;
        t.status = native == "pending" ? CallStatus::Pending
                   : native == "running" ? CallStatus::Running
                   : native == "error"   ? CallStatus::Error
                                         : CallStatus::Done;
        // Pending tools stream raw arguments; afterwards `input` holds them, so `x-oc` drops it.
        Value rest = kit::jx::without(part, TOOL_FIELDS);
        if (native == "pending") {
            t.input = str_or(part, "/state/raw");
        } else {
            constexpr std::string_view input_ptr[] = {"/state/input"};
            rest = kit::jx::without(rest, input_ptr);
            const Value* input = kit::jx::at(part, "/state/input");
            t.input = input ? json::dump(*input) : std::string("{}");
        }
        if (native == "completed") t.output = std::pair{str_or(part, "/state/output"), false};
        else if (native == "error") t.output = std::pair{str_or(part, "/state/error"), true};
        t.tool = str_or(part, "/tool");
        t.call_id = str_or(part, "/callID");
        t.title = kit::jx::opt(part, "/state/title");
        t.started = int_at(part, "/state/time/start");
        t.ended = int_at(part, "/state/time/end");
        t.oc = kit::jx::rest(rest, {});
        return t;
    }
};

} // namespace

struct Mapper::Impl {
    struct Usage {
        std::int64_t input = 0, output = 0, reasoning = 0, cache_read = 0, cache_write = 0;
        double cost = 0;
    };
    struct TurnState {
        std::map<std::string, Usage> steps;
        bool error = false, aborted = false;
        std::int64_t last_ts = 0;
        std::optional<std::string> model;
    };
    struct Msg {
        NodeId turn;
        bool user = false;
        std::optional<NodeId> ext;
        std::string oc;
        std::optional<std::string> model;
        bool summary = false, compacted = false;
    };
    struct Call {
        NodeId node, input;
        std::string input_text;
        std::optional<std::pair<NodeId, std::string>> result;
        CallStatus status;
        std::optional<std::string> title;
        std::optional<std::int64_t> started, ended;
        std::optional<NodeId> job;
    };
    struct TextPart {
        NodeId node;
        std::string text;
        MessageStatus status;
    };
    struct ExtPart {
        NodeId node;
        std::string text;
    };
    struct Part {
        NodeId turn;
        std::string message, oc;
        std::variant<TextPart, Call, ExtPart> kind;
        [[nodiscard]] NodeId node() const {
            return std::visit([](const auto& k) { return k.node; }, kind);
        }
    };
    struct Owner {
        NodeId turn;
        bool user;
        std::optional<std::string> model;
    };
    struct Pending {
        std::string request_id;
        bool question = false;
        std::size_t index = 0, count = 0;
        std::optional<NodeId> turn;
        bool waiting = true;
        std::optional<std::vector<std::string>> answer;
    };
    struct Child {
        std::optional<NodeId> job, call;
        // Set while the job runs; routes the child's decisions.
        std::optional<NodeId> turn;
    };
    struct Place {
        NodeId parent;
        std::optional<NodeId> call, turn;
    };
    // The user message `begin_turn` inserted, waiting for its native text part.
    struct Binding {
        std::string message;
        NodeId node;
        std::string text;
    };

    NodeId root_;
    std::string native_id_, session_oc_;
    std::optional<std::string> title_, revert_;
    kit::TurnLedger<std::string> ledger_;
    // State of the ledger's open turn.
    TurnState current_;
    std::unordered_map<std::string, NodeId> turns_;
    std::vector<NodeId> turn_seq_;
    // Index into `turn_seq_` of the first turn the next compaction covers.
    std::size_t covered_ = 0;
    std::optional<Binding> bind_;
    std::unordered_map<std::string, Msg> messages_;
    std::unordered_map<std::string, Part> parts_;
    // Native call id to (`<call>`, `<turn>`).
    std::unordered_map<std::string, std::pair<NodeId, NodeId>> calls_;
    std::map<NodeId, Pending> decisions_;
    std::vector<std::pair<NodeId, Todo>> todos_;
    std::unordered_map<std::string, Child> children_;
    std::optional<std::string> model_;

    Impl(NodeId root, std::optional<std::string> model) : root_(root), ledger_(root), model_(std::move(model)) {}

    std::optional<NodeId> active() const {
        const auto* turn = ledger_.turn();
        return turn ? std::optional(turn->node) : std::nullopt;
    }

    loa::Result<NodeId> begin_turn(const DomWriter& w, std::string_view message_id, std::string_view text, std::string_view by) {
        if (active()) return kit::busy();
        const auto ts = w.now();
        LOA_BIND(turn, w.insert(root_, K::Turn,
                                attrs_of({{attr::ID, CValue(message_id)}, {attr::STATUS, CValue(TurnStatus::Running)},
                                          {attr::STARTED, CValue(ts)}}),
                                ""));
        Attrs attrs = attrs_of({{attr::ROLE, CValue(Role::User)}, {attr::STATUS, CValue(MessageStatus::Done)},
                                {xattr::MESSAGE, CValue(message_id)}});
        if (!by.empty()) attrs.insert_or_assign(std::string(attr::BY), CValue(by));
        LOA_BIND(message, w.insert(*turn, K::Message, std::move(attrs), std::string(text)));
        open_turn(message_id, *turn, ts);
        bind_ = Binding{std::string(message_id), *message, std::string(text)};
        return *turn;
    }

    void open_turn(std::string_view message_id, NodeId turn, std::int64_t ts) {
        turns_.insert_or_assign(std::string(message_id), turn);
        adopt(turn, ts, model_);
    }

    void adopt(NodeId turn, std::int64_t ts, std::optional<std::string> model) {
        turn_seq_.push_back(turn);
        current_ = TurnState{};
        current_.last_ts = ts;
        current_.model = std::move(model);
        ledger_.adopt(turn);
    }

    Result apply_event(const DomWriter& w, const Value& event) {
        const auto type = sv(event, "/type");
        if (!type) return {};
        const Value& p = kit::jx::or_null(event.find("properties"));
        const bool ok = known(*type, p);
        const auto sid = sv(p, ok && (*type == "session.created" || *type == "session.updated") ? "/info/id" : "/sessionID");
        if (!sid || sid->empty()) return {};
        if (*sid != native_id_) {
            if (ok && *type == "session.created" && sv(p, "/info/parentID") == std::optional<std::string_view>(native_id_)) {
                children_.try_emplace(std::string(*sid));
                return {};
            }
            if (auto it = children_.find(std::string(*sid)); ok && it != children_.end()) {
                const std::string child = it->first;
                if (*type == "permission.asked") return permission_asked(w, p, child);
                if (*type == "question.asked") return question_asked(w, p, child);
                return replied(w, *type, p);
            }
            return {};
        }
        if (!ok) {
            // `session.next.*` repeat the classic events; the others derive from messages the DOM holds.
            if (type->starts_with("session.next.") || *type == "session.diff" || *type == "command.executed" ||
                *type == "session.compacted")
                return {};
            return w.ext(root_, HARNESS, *type, json::dump(p)).transform([](auto&&) {});
        }
        const std::string_view t = *type;
        if (t == "session.updated") return session_updated(w, *p.find("info"));
        if (t == "session.status") {
            const Value& status = *p.find("status");
            const auto st = sv(status, "/type");
            if (st == "idle") return close_active(w, std::nullopt);
            if (st == "retry") LOA_CHECK(w.ext(active().value_or(root_), HARNESS, "session.status", json::dump(status)));
            return {};
        }
        if (t == "session.idle") return close_active(w, std::nullopt);
        if (t == "session.error") return session_error(w, kit::jx::or_null(p.find("error")));
        if (t == "message.updated") return message_updated(w, *p.find("info"));
        if (t == "message.removed") return message_removed(w, str_or(p, "/messageID"));
        if (t == "message.part.updated") return part_updated(w, *p.find("part"));
        if (t == "message.part.delta") return part_delta(w, str_or(p, "/partID"), str_or(p, "/field"), str_or(p, "/delta"));
        if (t == "message.part.removed") {
            auto it = parts_.find(str_or(p, "/partID"));
            if (it == parts_.end()) return {};
            const NodeId node = it->second.node();
            parts_.erase(it);
            return w.remove(node);
        }
        if (t == "todo.updated") return sync_todos(w, *parse_todos(p.find("todos")));
        if (t == "permission.asked") return permission_asked(w, p, std::nullopt);
        if (t == "question.asked") return question_asked(w, p, std::nullopt);
        return replied(w, t, p);
    }

    // `permission.replied`, `question.replied` and `question.rejected`.
    Result replied(const DomWriter& w, std::string_view type, const Value& p) {
        const std::string request = str_or(p, "/requestID");
        if (type == "permission.replied") {
            const std::string reply = str_or(p, "/reply");
            const std::string_view value = reply == "once"     ? loa::core::answer::ALLOW_ONCE
                                           : reply == "always" ? loa::core::answer::ALLOW_SESSION
                                                               : loa::core::answer::DENY;
            for (NodeId node : waiting_on(request)) LOA_CHECK(record_answer(w, node, Answer{.values = {std::string(value)}}));
        } else if (type == "question.replied") {
            const auto& answers = kit::jx::items(p, "/answers");
            for (NodeId node : waiting_on(request)) {
                const Pending& d = decisions_.at(node);
                if (!d.question || d.index >= answers.size()) continue;
                std::vector<std::string> values;
                for (const auto& v : *answers[d.index].as_array()) values.push_back(*v.as_string());
                if (values.empty()) continue;
                LOA_CHECK(record_answer(w, node, Answer{.values = std::move(values)}));
            }
        } else if (type == "question.rejected") {
            return request_closed(w, request);
        }
        return {};
    }

    Result session_updated(const DomWriter& w, const Value& info) {
        if (auto title = sv(info, "/title"); title && (!title_ || *title_ != *title)) {
            LOA_CHECK(w.set(root_, attr::TITLE, CValue(*title)));
            title_ = std::string(*title);
        }
        std::optional<std::string> revert;
        if (const Value* r = info.find("revert"); r && !r->is_null()) revert = json::dump(*r);
        if (revert != revert_) {
            if (revert) LOA_CHECK(w.set(root_, xattr::REVERT, CValue(*revert)));
            else LOA_CHECK(w.clear(root_, xattr::REVERT));
            revert_ = std::move(revert);
        }
        return sync_attr(w, root_, xattr::OC, session_oc_, kit::jx::rest(info, SESSION_FIELDS));
    }

    Result session_error(const DomWriter& w, const Value& error) {
        if (error.is_null()) return {};
        const bool aborted = sv(error, "/name") == std::optional<std::string_view>("MessageAbortedError");
        if (active()) (aborted ? current_.aborted : current_.error) = true;
        if (aborted) return {};
        return w.ext(active().value_or(root_), HARNESS, "session.error", json::dump(error)).transform([](auto&&) {});
    }

    Result message_updated(const DomWriter& w, const Value& info) {
        auto id = sv(info, "/id");
        if (!id) return kit::protocol("message without id");
        if (sv(info, "/role") == std::optional<std::string_view>("user")) return user_message(w, std::string(*id), info);
        return assistant_message(w, std::string(*id), info);
    }

    Result user_message(const DomWriter& w, const std::string& id, const Value& info) {
        auto oc = kit::jx::rest(info, USER_FIELDS);
        if (auto it = messages_.find(id); it != messages_.end()) return sync_attr(w, it->second.turn, xattr::OC, it->second.oc, oc);
        const auto created = int_at(info, "/time/created");
        NodeId turn;
        if (auto it = turns_.find(id); it != turns_.end()) {
            turn = it->second;
            // The harness's own time wins over the app's, so exports match the native file.
            if (created) LOA_CHECK(w.set(turn, attr::STARTED, CValue(*created)));
        } else {
            // A prompt the app didn't send: the TUI, a command, compaction.
            LOA_CHECK(close_active(w.at(current_.last_ts), std::nullopt));
            const auto started = created.value_or(w.now());
            LOA_BIND(inserted, w.at(started).insert(root_, K::Turn,
                                                    attrs_of({{attr::ID, CValue(id)}, {attr::STATUS, CValue(TurnStatus::Running)},
                                                              {attr::STARTED, CValue(started)}}),
                                                    ""));
            turn = *inserted;
            open_turn(id, turn, started);
        }
        if (!oc.empty()) LOA_CHECK(w.set(turn, xattr::OC, CValue(oc)));
        if (auto model = model_at(info, "/model/providerID", "/model/modelID"); model && active() == turn)
            current_.model = std::move(model);
        messages_.insert_or_assign(id, Msg{turn, true, std::nullopt, std::move(oc), std::nullopt, false, false});
        return {};
    }

    Result assistant_message(const DomWriter& w, const std::string& id, const Value& info) {
        auto model = model_at(info, "/providerID", "/modelID");
        if (model) model_ = model;
        auto text = kit::jx::rest(info, ASSISTANT_FIELDS);
        const bool summary = flag(info, "/summary");
        NodeId turn;
        if (auto it = messages_.find(id); it != messages_.end()) {
            Msg& msg = it->second;
            if (msg.oc != text && msg.ext) {
                LOA_CHECK(w.set_text(*msg.ext, text));
                msg.oc = text;
            }
            msg.summary = summary;
            if (model) msg.model = model;
            turn = msg.turn;
        } else {
            std::optional<NodeId> parent;
            if (auto p = sv(info, "/parentID"))
                if (auto t = turns_.find(std::string(*p)); t != turns_.end()) parent = t->second;
            if (!parent) parent = active();
            if (parent) {
                turn = *parent;
            } else {
                // No prompt in view: the user message was removed or predates a fork.
                LOA_BIND(inserted, w.insert(root_, K::Turn,
                                            attrs_of({{attr::STATUS, CValue(TurnStatus::Running)}, {attr::STARTED, CValue(w.now())}}), ""));
                turn = *inserted;
                adopt(turn, w.now(), std::nullopt);
            }
            LOA_BIND(ext_node, w.at(int_at(info, "/time/created").value_or(w.now()))
                                   .insert(turn, K::Ext,
                                           attrs_of({{attr::HARNESS, CValue(HARNESS)}, {attr::TYPE, CValue(ext::MESSAGE)},
                                                     {xattr::MESSAGE, CValue(id)}}),
                                           text));
            messages_.insert_or_assign(id, Msg{turn, false, *ext_node, text, model, summary, false});
        }
        const auto completed = int_at(info, "/time/completed");
        if (active() == turn) {
            if (auto it = messages_.find(id); it != messages_.end() && it->second.model) current_.model = it->second.model;
            current_.last_ts = std::max(current_.last_ts, completed.value_or(std::numeric_limits<std::int64_t>::min()));
            if (auto name = sv(info, "/error/name")) (*name == "MessageAbortedError" ? current_.aborted : current_.error) = true;
        }
        if (summary && completed) return record_compaction(w, id, turn);
        return {};
    }

    Result record_compaction(const DomWriter& w, const std::string& message_id, NodeId turn) {
        auto it = messages_.find(message_id);
        if (it == messages_.end() || it->second.compacted) return {};
        it->second.compacted = true;
        std::vector<std::pair<NodeId, std::string_view>> texts;
        for (const auto& [_, p] : parts_)
            if (const auto* t = std::get_if<TextPart>(&p.kind); t && p.message == message_id) texts.emplace_back(t->node, t->text);
        std::ranges::sort(texts, {}, &std::pair<NodeId, std::string_view>::first);
        std::string summary;
        for (std::size_t i = 0; i < texts.size(); ++i) summary.append(i ? "\n\n" : "").append(texts[i].second);
        const std::size_t at = static_cast<std::size_t>(std::ranges::find(turn_seq_, turn) - turn_seq_.begin());
        CValue::List covers;
        for (std::size_t i = std::min(covered_, at); i < at; ++i) covers.emplace_back(turn_seq_[i]);
        covered_ = at;
        Attrs attrs = attrs_of({{attr::COVERS, CValue(std::move(covers))}, {attr::CREATED, CValue(w.now())}});
        if (it->second.model) attrs.insert_or_assign(std::string(attr::MODEL), CValue(*it->second.model));
        return w.insert(root_, K::Compaction, std::move(attrs), std::move(summary)).transform([](auto&&) {});
    }

    Result message_removed(const DomWriter& w, const std::string& message_id) {
        auto it = messages_.find(message_id);
        if (it == messages_.end()) return {};
        const Msg msg = std::move(it->second);
        messages_.erase(it);
        if (msg.user) {
            // Reverting drops the whole exchange: the turn and all it holds.
            LOA_CHECK(w.remove(msg.turn));
            turns_.erase(message_id);
            std::erase(turn_seq_, msg.turn);
            covered_ = std::min(covered_, turn_seq_.size());
            std::erase_if(messages_, [&](const auto& e) { return e.second.turn == msg.turn; });
            std::erase_if(parts_, [&](const auto& e) { return e.second.turn == msg.turn; });
            std::erase_if(calls_, [&](const auto& e) { return e.second.second == msg.turn; });
            std::erase_if(decisions_, [&](const auto& e) { return e.second.turn == msg.turn; });
            if (active() == msg.turn) ledger_ = kit::TurnLedger<std::string>(root_);
            return {};
        }
        std::vector<NodeId> doomed;
        if (msg.ext) doomed.push_back(*msg.ext);
        std::erase_if(parts_, [&](const auto& e) {
            if (e.second.message != message_id) return false;
            doomed.push_back(e.second.node());
            return true;
        });
        std::ranges::sort(doomed);
        for (NodeId node : doomed) LOA_CHECK(w.remove(node));
        return {};
    }

    Result part_delta(const DomWriter& w, const std::string& part, std::string_view field, std::string_view delta) {
        auto it = parts_.find(part);
        auto* text = field == "text" && it != parts_.end() ? std::get_if<TextPart>(&it->second.kind) : nullptr;
        if (!text) return {};
        LOA_CHECK(w.append(text->node, std::string(delta)));
        text->text.append(delta);
        return {};
    }

    Result part_updated(const DomWriter& w, const Value& part) {
        auto id = sv(part, "/id");
        if (!id) return kit::protocol("part without id");
        auto message = sv(part, "/messageID");
        if (!message) return kit::protocol("part " + std::string(*id) + " has no message");
        const std::string key(*id), owner_id(*message);
        auto it = messages_.find(owner_id);
        if (it == messages_.end()) return kit::protocol("part " + key + " of unknown message " + owner_id);
        const Owner owner{it->second.turn, it->second.user, it->second.model};
        const auto type = sv(part, "/type");
        if (type == "text" && !flag(part, "/synthetic")) return text_part(w, key, owner_id, part, owner, false);
        if (type == "reasoning") return text_part(w, key, owner_id, part, owner, true);
        if (type == "tool") return tool_part(w, key, owner_id, part, owner.turn);
        return ext_part(w, key, owner_id, part, owner.turn);
    }

    Result text_part(const DomWriter& w, const std::string& id, const std::string& message, const Value& part, const Owner& owner,
                     bool thinking) {
        const std::string full = str_or(part, "/text");
        auto oc = kit::jx::rest(part, TEXT_FIELDS);
        const auto status = owner.user || int_at(part, "/time/end") ? MessageStatus::Done : MessageStatus::Streaming;
        if (auto it = parts_.find(id); it != parts_.end()) {
            Part& entry = it->second;
            auto* text = std::get_if<TextPart>(&entry.kind);
            if (!text) return {};
            LOA_CHECK(sync_text(w, text->node, text->text, full));
            LOA_CHECK(sync_attr(w, text->node, xattr::OC, entry.oc, oc));
            if (text->status == MessageStatus::Streaming && status == MessageStatus::Done) {
                LOA_CHECK(w.set(text->node, attr::STATUS, CValue(status)));
                text->status = status;
            }
            return {};
        }
        NodeId node;
        if (owner.user && !thinking && bind_ && bind_->message == message) {
            Binding bound = std::move(*std::exchange(bind_, std::nullopt));
            LOA_CHECK(w.set(bound.node, attr::ID, CValue(id)));
            if (!oc.empty()) LOA_CHECK(w.set(bound.node, xattr::OC, CValue(oc)));
            LOA_CHECK(sync_text(w, bound.node, bound.text, full));
            node = bound.node;
        } else {
            Attrs attrs = attrs_of({{attr::ROLE, CValue(owner.user ? Role::User : Role::Assistant)}, {attr::ID, CValue(id)},
                                    {attr::STATUS, CValue(status)}, {xattr::MESSAGE, CValue(message)}});
            if (thinking) attrs.insert_or_assign(std::string(attr::KIND), CValue(MessageKind::Thinking));
            if (owner.model && !owner.user) attrs.insert_or_assign(std::string(attr::MODEL), CValue(*owner.model));
            if (!oc.empty()) attrs.insert_or_assign(std::string(xattr::OC), CValue(oc));
            LOA_BIND(inserted, w.at(int_at(part, "/time/start").value_or(w.now())).insert(owner.turn, K::Message, std::move(attrs), full));
            node = *inserted;
        }
        parts_.insert_or_assign(id, Part{owner.turn, message, std::move(oc), TextPart{node, full, status}});
        return {};
    }

    Result tool_part(const DomWriter& w, const std::string& id, const std::string& message, const Value& part, NodeId turn) {
        const ToolState tool = ToolState::of(part);
        if (auto it = parts_.find(id); it != parts_.end()) {
            if (auto* call = std::get_if<Call>(&it->second.kind)) {
                LOA_CHECK(sync_text(w, call->input, call->input_text, tool.input));
                LOA_CHECK(sync_attr(w, call->node, attr::TITLE, call->title, tool.title));
                LOA_CHECK(sync_attr(w, call->node, attr::STARTED, call->started, tool.started));
                if (tool.output && call->result) {
                    LOA_CHECK(sync_text(w, call->result->first, call->result->second, tool.output->first));
                } else if (tool.output) {
                    LOA_BIND(r, insert_result(w.at(tool.ended.value_or(w.now())), call->node, tool.output->first, tool.output->second));
                    call->result = std::pair{*r, tool.output->first};
                }
                LOA_CHECK(sync_attr(w, call->node, attr::ENDED, call->ended, tool.ended));
                // A cancelled call stays cancelled: the interrupt decided it.
                if (tool.status != call->status && call->status != CallStatus::Cancelled) {
                    LOA_CHECK(w.set(call->node, attr::STATUS, CValue(tool.status)));
                    call->status = tool.status;
                }
                LOA_CHECK(sync_attr(w, call->node, xattr::OC, it->second.oc, tool.oc));
            }
        } else {
            const auto at = tool.started.value_or(w.now());
            Attrs attrs = attrs_of({{attr::TOOL, CValue(tool.tool)}, {attr::CALL_ID, CValue(tool.call_id)},
                                    {attr::STATUS, CValue(tool.status)}, {attr::STARTED, CValue(at)}, {xattr::PART, CValue(id)},
                                    {xattr::MESSAGE, CValue(message)}});
            if (tool.title) attrs.insert_or_assign(std::string(attr::TITLE), CValue(*tool.title));
            if (tool.ended) attrs.insert_or_assign(std::string(attr::ENDED), CValue(*tool.ended));
            if (!tool.oc.empty()) attrs.insert_or_assign(std::string(xattr::OC), CValue(tool.oc));
            const DomWriter wa = w.at(at);
            LOA_BIND(node, wa.insert(turn, K::Call, std::move(attrs), ""));
            LOA_BIND(input, wa.insert(*node, K::Input, {}, tool.input));
            Call call{*node, *input, tool.input, std::nullopt, tool.status, tool.title, at, tool.ended, std::nullopt};
            if (tool.output) {
                LOA_BIND(r, insert_result(wa.at(tool.ended.value_or(at)), *node, tool.output->first, tool.output->second));
                call.result = std::pair{*r, tool.output->first};
            }
            calls_.insert_or_assign(tool.call_id, std::pair{*node, turn});
            parts_.insert_or_assign(id, Part{turn, message, tool.oc, std::move(call)});
        }
        const Value& state = kit::jx::or_null(part.find("state"));
        if (tool.tool == "task") return task_job(w, id, turn, state);
        if (tool.tool == "todowrite" && tool.status == CallStatus::Done && tool.output && !tool.output->second)
            if (auto parsed = parse_todos(kit::jx::at(state, "/input/todos"))) return sync_todos(w.at(tool.ended.value_or(w.now())), *parsed);
        return {};
    }

    // Marks the child session's job `status` once it stops running.
    Result end_job(const DomWriter& w, NodeId job, JobStatus status, std::optional<std::int64_t> ended) {
        for (auto& [_, child] : children_) {
            if (child.job != job || !child.turn) continue;
            child.turn.reset();
            LOA_CHECK(w.set(job, attr::STATUS, CValue(status)));
            return w.set(job, attr::ENDED, CValue(ended.value_or(w.now())));
        }
        return {};
    }

    Result task_job(const DomWriter& w, const std::string& part, NodeId turn, const Value& state) {
        auto it = parts_.find(part);
        auto* call = it == parts_.end() ? nullptr : std::get_if<Call>(&it->second.kind);
        if (!call) return {};
        if (!call->job) {
            auto child = sv(state, "/metadata/sessionId");
            if (!child) return {};
            const auto started = call->started.value_or(w.now());
            Attrs attrs = attrs_of({{attr::KIND, CValue(JobKind::Subagent)}, {attr::STATUS, CValue(JobStatus::Running)},
                                    {attr::CALL, CValue(call->node)}, {attr::STARTED, CValue(started)},
                                    {xattr::NATIVE_SESSION, CValue(*child)}});
            auto title = sv(state, "/title");
            if (!title) title = sv(state, "/input/description");
            if (title) attrs.insert_or_assign(std::string(attr::TITLE), CValue(*title));
            if (auto agent = sv(state, "/input/subagent_type")) attrs.insert_or_assign(std::string(attr::AGENT), CValue(*agent));
            Child& entry = children_[std::string(*child)];
            LOA_BIND(inserted, w.at(started).insert(call->node, K::Job, std::move(attrs), ""));
            entry = Child{*inserted, call->node, turn};
            call->job = *inserted;
        }
        switch (call->status) {
        case CallStatus::Done: return end_job(w, *call->job, JobStatus::Done, call->ended);
        case CallStatus::Error: return end_job(w, *call->job, JobStatus::Error, call->ended);
        case CallStatus::Cancelled: return end_job(w, *call->job, JobStatus::Cancelled, call->ended);
        default: return {};
        }
    }

    Result ext_part(const DomWriter& w, const std::string& id, const std::string& message, const Value& part, NodeId turn) {
        auto text = json::dump(kit::jx::without(part, EXT_FIELDS));
        if (sv(part, "/type") == std::optional<std::string_view>("step-finish") && active() == turn) {
            const auto n = [&](std::string_view ptr) { return int_at(part, ptr).value_or(0); };
            Usage usage{n("/tokens/input"), n("/tokens/output"), n("/tokens/reasoning"), n("/tokens/cache/read"),
                        n("/tokens/cache/write"), 0};
            if (const Value* cost = part.find("cost"))
                if (auto f = cost->as_f64()) usage.cost = *f;
            current_.steps.insert_or_assign(id, usage);
        }
        if (auto it = parts_.find(id); it != parts_.end()) {
            if (auto* e = std::get_if<ExtPart>(&it->second.kind); e && e->text != text) {
                LOA_CHECK(w.set_text(e->node, text));
                e->text = std::move(text);
            }
            return {};
        }
        LOA_BIND(node, w.insert(turn, K::Ext,
                                attrs_of({{attr::HARNESS, CValue(HARNESS)}, {attr::TYPE, CValue(ext::PART)},
                                          {xattr::PART, CValue(id)}, {xattr::MESSAGE, CValue(message)}}),
                                text));
        parts_.insert_or_assign(id, Part{turn, message, std::string(), ExtPart{*node, std::move(text)}});
        return {};
    }

    Result close_active(const DomWriter& w, std::optional<TurnStatus> forced) {
        const auto turn = active();
        if (!turn) return {};
        TurnState st = std::exchange(current_, TurnState{});
        const TurnStatus status =
            forced.value_or(st.error ? TurnStatus::Error : st.aborted ? TurnStatus::Cancelled : TurnStatus::Done);
        std::vector<Part*> parts;
        for (auto& [_, p] : parts_)
            if (p.turn == *turn) parts.push_back(&p);
        std::ranges::sort(parts, {}, [](const Part* p) { return p->node(); });
        for (Part* p : parts) {
            if (auto* text = std::get_if<TextPart>(&p->kind); text && text->status == MessageStatus::Streaming) {
                text->status = status == TurnStatus::Cancelled ? MessageStatus::Cancelled : MessageStatus::Done;
                LOA_CHECK(w.set(text->node, attr::STATUS, CValue(text->status)));
            } else if (auto* call = std::get_if<Call>(&p->kind);
                       call && (call->status == CallStatus::Pending || call->status == CallStatus::Running)) {
                call->status = CallStatus::Cancelled;
                LOA_CHECK(w.set(call->node, attr::STATUS, CValue(CallStatus::Cancelled)));
                if (!call->ended) {
                    LOA_CHECK(w.set(call->node, attr::ENDED, CValue(w.now())));
                    call->ended = w.now();
                }
                for (auto& [_, child] : children_) {
                    if (!call->job || child.job != call->job || !child.turn) continue;
                    child.turn.reset();
                    LOA_CHECK(w.close(*call->job, CValue(JobStatus::Cancelled)));
                    break;
                }
            }
        }
        LOA_CHECK(ledger_.end_turn(w, status, [&](const kit::EndEvent<std::string>& event) {
            if (const auto* d = std::get_if<kit::end_event::Decision>(&event))
                if (auto it = decisions_.find(d->node); it != decisions_.end()) it->second.waiting = false;
        }));
        if (!st.steps.empty()) {
            Usage u;
            for (const auto& [_, s] : st.steps) {
                u.input += s.input, u.output += s.output, u.reasoning += s.reasoning;
                u.cache_read += s.cache_read, u.cache_write += s.cache_write, u.cost += s.cost;
            }
            Attrs attrs = attrs_of({{attr::INPUT_TOKENS, CValue(u.input)}, {attr::OUTPUT_TOKENS, CValue(u.output)},
                                    {attr::CACHE_READ_TOKENS, CValue(u.cache_read)},
                                    {attr::CACHE_WRITE_TOKENS, CValue(u.cache_write)}, {attr::COST, CValue(u.cost)},
                                    {xattr::REASONING_TOKENS, CValue(u.reasoning)}});
            if (st.model) attrs.insert_or_assign(std::string(attr::MODEL), CValue(*st.model));
            LOA_CHECK(w.insert(*turn, K::Usage, std::move(attrs), ""));
        }
        if (bind_)
            if (auto it = turns_.find(bind_->message); it != turns_.end() && it->second == *turn) bind_.reset();
        return {};
    }

    Result sync_todos(const DomWriter& w, const std::vector<Todo>& todos) {
        for (std::size_t i = 0; i < todos.size(); ++i) {
            const Todo& todo = todos[i];
            const auto state = todo_state(todo.status);
            if (i >= todos_.size()) {
                Attrs attrs = attrs_of({{attr::STATE, CValue(state.value_or(TodoState::Pending))}});
                if (!state) attrs.insert_or_assign(std::string(xattr::STATUS), CValue(todo.status));
                if (!todo.priority.empty()) attrs.insert_or_assign(std::string(xattr::PRIORITY), CValue(todo.priority));
                LOA_BIND(node, w.insert(root_, K::Todo, std::move(attrs), todo.content));
                todos_.emplace_back(*node, todo);
                continue;
            }
            auto& [node, current] = todos_[i];
            if (current.content != todo.content) LOA_CHECK(w.set_text(node, todo.content));
            if (current.status != todo.status) {
                LOA_CHECK(w.set(node, attr::STATE, CValue(state.value_or(TodoState::Pending))));
                if (!state) LOA_CHECK(w.set(node, xattr::STATUS, CValue(todo.status)));
                else if (!todo_state(current.status)) LOA_CHECK(w.clear(node, xattr::STATUS));
            }
            if (current.priority != todo.priority) LOA_CHECK(w.set(node, xattr::PRIORITY, CValue(todo.priority)));
            current = todo;
        }
        while (todos_.size() > todos.size()) {
            const NodeId node = todos_[todos.size()].first;
            todos_.erase(todos_.begin() + static_cast<std::ptrdiff_t>(todos.size()));
            LOA_CHECK(w.remove(node));
        }
        return {};
    }

    Place request_place(const Value& request, std::optional<std::string_view> child) const {
        if (child)
            if (auto it = children_.find(std::string(*child)); it != children_.end() && it->second.call && it->second.turn)
                return {*it->second.call, it->second.call, it->second.turn};
        if (auto call_id = kit::jx::opt(request, "/tool/callID"))
            if (auto it = calls_.find(*call_id); it != calls_.end()) return {it->second.first, it->second.first, it->second.second};
        if (auto turn = active()) return {*turn, std::nullopt, turn};
        return {root_, std::nullopt, std::nullopt};
    }

    bool seen(std::string_view request_id) const {
        return std::ranges::any_of(decisions_, [&](const auto& d) { return d.second.request_id == request_id; });
    }

    Result waiting(const DomWriter& w, NodeId node, const std::string& request_id, Pending pending) {
        pending.request_id = request_id;
        pending.waiting = true;
        const auto turn = pending.turn;
        decisions_.insert_or_assign(node, std::move(pending));
        if (!turn || turn != active()) return {};
        ledger_.wait(node);
        return w.set(ledger_.turn()->node, attr::STATUS, CValue(TurnStatus::Waiting));
    }

    Result permission_asked(const DomWriter& w, const Value& request, std::optional<std::string_view> child) {
        const std::string id = str_or(request, "/id"), permission = str_or(request, "/permission");
        if (seen(id)) return {};
        const Place place = request_place(request, child);
        const auto patterns = kit::jx::strings(request, "/patterns");
        std::string joined, lines;
        for (std::size_t i = 0; i < patterns.size(); ++i) {
            joined.append(i ? ", " : "").append(patterns[i]);
            lines.append(i ? "\n" : "").append(patterns[i]);
        }
        const std::string title = patterns.empty() ? permission : permission + ": " + joined;
        const Value metadata = kit::jx::get(request, "/metadata");
        std::string body = lines;
        for (std::string_view p : {"/command", "/diff", "/filepath"})
            if (auto s = sv(metadata, p)) {
                body = std::string(*s);
                break;
            }
        const auto always = kit::jx::strings(request, "/always");
        const Value oc(json::Object{{"permission", permission},
                                    {"patterns", json::Array(patterns.begin(), patterns.end())},
                                    {"always", json::Array(always.begin(), always.end())},
                                    {"metadata", metadata}});
        Attrs attrs = attrs_of({{attr::KIND, CValue(DecisionKind::Approval)}, {attr::STATUS, CValue(DecisionStatus::Waiting)},
                                {attr::REQUEST_ID, CValue(id)}, {attr::TITLE, CValue(title)},
                                {attr::OPTIONS, CValue(CValue::List{CValue(answer::ALLOW_ONCE), CValue(answer::ALLOW_SESSION),
                                                                    CValue(answer::DENY)})},
                                {attr::CREATED, CValue(w.now())}, {xattr::OC, CValue(json::dump(oc))}});
        if (place.call) attrs.insert_or_assign(std::string(attr::CALL), CValue(*place.call));
        LOA_BIND(node, w.insert(place.parent, K::Decision, std::move(attrs), std::move(body)));
        return waiting(w, *node, id, Pending{.turn = place.turn});
    }

    Result question_asked(const DomWriter& w, const Value& request, std::optional<std::string_view> child) {
        const std::string id = str_or(request, "/id");
        if (seen(id)) return {};
        const Place place = request_place(request, child);
        const auto& questions = kit::jx::items(request, "/questions");
        for (std::size_t index = 0; index < questions.size(); ++index) {
            const Value& q = questions[index];
            CValue::List options;
            for (const auto& o : kit::jx::items(q, "/options")) options.emplace_back(str_or(o, "/label"));
            Attrs attrs = attrs_of({{attr::KIND, CValue(DecisionKind::Question)}, {attr::STATUS, CValue(DecisionStatus::Waiting)},
                                    {attr::REQUEST_ID, CValue(id)}, {attr::OPTIONS, CValue(std::move(options))},
                                    {attr::MULTI, CValue(flag(q, "/multiple"))}, {attr::CREATED, CValue(w.now())},
                                    {xattr::INDEX, CValue(static_cast<std::int64_t>(index))}});
            if (auto header = str_or(q, "/header"); !header.empty()) attrs.insert_or_assign(std::string(attr::TITLE), CValue(header));
            if (const Value* custom = q.find("custom"); custom && custom->as_bool())
                attrs.insert_or_assign(std::string(xattr::CUSTOM), CValue(*custom->as_bool()));
            if (place.call) attrs.insert_or_assign(std::string(attr::CALL), CValue(*place.call));
            LOA_BIND(node, w.insert(place.parent, K::Decision, std::move(attrs), str_or(q, "/question")));
            LOA_CHECK(waiting(w, *node, id, Pending{.question = true, .index = index, .count = questions.size(), .turn = place.turn}));
        }
        return {};
    }

    loa::Result<std::optional<Reply>> plan_reply(NodeId decision, const Answer& answer) const {
        auto it = decisions_.find(decision);
        if (it == decisions_.end() || !it->second.waiting) return kit::unknown_decision(decision);
        const Pending& pending = it->second;
        const std::string& id = pending.request_id;
        if (!pending.question) {
            const std::optional<std::string_view> first =
                answer.values.empty() ? std::nullopt : std::optional<std::string_view>(answer.values.front());
            std::string_view reply;
            if (first == answer::ALLOW_ONCE) reply = "once";
            else if (first == answer::ALLOW_SESSION) reply = "always";
            else if (first == answer::DENY) reply = "reject";
            else
                return kit::protocol("an approval takes allow_once, allow_session or deny, not " +
                                     (first ? "Some(\"" + std::string(*first) + "\")" : std::string("None")));
            Value body(json::Object{{"reply", reply}});
            if (answer.reason && reply == "reject") body.set("message", *answer.reason);
            return Reply{"/permission/" + id + "/reply", std::move(body)};
        }
        if (answer.values.empty()) return Reply{"/question/" + id + "/reject", std::nullopt};
        std::vector<std::vector<std::string>> answers(pending.count);
        for (const auto& [_, d] : decisions_) {
            if (d.request_id != id || !d.question || d.index >= answers.size()) continue;
            if (d.index == pending.index) answers[d.index] = answer.values;
            else if (d.answer) answers[d.index] = *d.answer;
            else return std::optional<Reply>{};
        }
        json::Array rows;
        for (auto& row : answers) rows.emplace_back(json::Array(row.begin(), row.end()));
        return Reply{"/question/" + id + "/reply", Value(json::Object{{"answers", std::move(rows)}})};
    }

    Result record_answer(const DomWriter& w, NodeId decision, const Answer& answer) {
        auto it = decisions_.find(decision);
        if (it == decisions_.end() || !it->second.waiting) return kit::unknown_decision(decision);
        Pending& pending = it->second;
        const bool rejected = answer.values.empty() && pending.question;
        pending.waiting = false;
        pending.answer = answer.values;
        const auto turn = pending.turn;
        const std::string request_id = pending.request_id;
        ledger_.answered(decision);
        if (!rejected) LOA_CHECK(w.set(decision, attr::ANSWER, CValue(answer.values)));
        if (!answer.by.empty()) LOA_CHECK(w.set(decision, attr::BY, CValue(answer.by)));
        if (rejected) {
            // Dismissing one question rejects the whole request.
            LOA_CHECK(w.close(decision, CValue(DecisionStatus::Cancelled)));
            return request_closed(w, request_id);
        }
        if (answer.reason) LOA_CHECK(w.set(decision, attr::REASON, CValue(*answer.reason)));
        LOA_CHECK(w.close(decision, CValue(DecisionStatus::Answered)));
        return resume_turn(w, turn);
    }

    Result resume_turn(const DomWriter& w, std::optional<NodeId> turn) const {
        if (!turn || turn != active()) return {};
        for (const auto& [_, d] : decisions_)
            if (d.waiting && d.turn == turn) return {};
        return w.set(*turn, attr::STATUS, CValue(TurnStatus::Running));
    }

    std::vector<NodeId> waiting_on(std::string_view request_id) const {
        std::vector<NodeId> out;
        for (const auto& [node, d] : decisions_)
            if (d.waiting && d.request_id == request_id) out.push_back(node);
        return out;
    }

    Result request_closed(const DomWriter& w, const std::string& request_id) {
        std::vector<std::optional<NodeId>> turns;
        for (NodeId node : waiting_on(request_id)) {
            LOA_CHECK(w.close(node, CValue(DecisionStatus::Cancelled)));
            Pending& pending = decisions_.at(node);
            pending.waiting = false;
            turns.push_back(pending.turn);
            ledger_.answered(node);
        }
        for (auto turn : turns) LOA_CHECK(resume_turn(w, turn));
        return {};
    }

    void index_turn(const Dom& dom, const Node& turn) {
        turn_seq_.push_back(turn.id);
        if (auto id = turn.str_attr(attr::ID)) {
            turns_.insert_or_assign(std::string(*id), turn.id);
            messages_.insert_or_assign(std::string(*id), Msg{turn.id, true, std::nullopt,
                                                             std::string(turn.str_attr(xattr::OC).value_or("")), std::nullopt, false, true});
        }
        for (const Node* node : dom.children(turn.id)) {
            std::string message(node->str_attr(xattr::MESSAGE).value_or(""));
            std::string oc(node->str_attr(xattr::OC).value_or(""));
            std::optional<std::string_view> id;
            std::optional<std::variant<TextPart, Call, ExtPart>> kind;
            if (node->kind == K::Ext && node->str_attr(attr::TYPE) == ext::MESSAGE) {
                auto info = kit::jx::parse_object(node->text);
                const Value parsed = info ? std::move(*info) : Value();
                messages_.insert_or_assign(message, Msg{turn.id, false, node->id, node->text, model_at(parsed, "/providerID", "/modelID"),
                                                        flag(parsed, "/summary"), true});
                continue;
            }
            if (node->kind == K::Ext && node->str_attr(attr::TYPE) == ext::PART) {
                id = node->str_attr(xattr::PART);
                kind = ExtPart{node->id, node->text};
                oc.clear();
            } else if (node->kind == K::Message) {
                auto st = node->str_attr(attr::STATUS);
                auto status = st ? loa::core::parse<MessageStatus>(*st) : std::nullopt;
                id = node->str_attr(attr::ID);
                kind = TextPart{node->id, node->text, status.value_or(MessageStatus::Done)};
            } else if (node->kind == K::Call) {
                auto inputs = dom.children_of_kind(node->id, K::Input);
                if (inputs.empty()) continue;
                auto jobs = dom.children_of_kind(node->id, K::Job);
                const Node* job = jobs.empty() ? nullptr : jobs.front();
                if (auto call_id = node->str_attr(attr::CALL_ID)) calls_.insert_or_assign(std::string(*call_id), std::pair{node->id, turn.id});
                if (auto child = job ? job->str_attr(xattr::NATIVE_SESSION) : std::nullopt)
                    children_[std::string(*child)] =
                        Child{job->id, node->id, job->str_attr(attr::STATUS) == "running" ? std::optional(turn.id) : std::nullopt};
                for (const Node* decision : dom.children_of_kind(node->id, K::Decision)) index_decision(*decision, turn.id);
                auto results = dom.children_of_kind(node->id, K::Result);
                auto st = node->str_attr(attr::STATUS);
                auto status = st ? loa::core::parse<CallStatus>(*st) : std::nullopt;
                kind = Call{node->id,
                            inputs.front()->id,
                            inputs.front()->text,
                            results.empty() ? std::nullopt : std::optional(std::pair{results.front()->id, results.front()->text}),
                            status.value_or(CallStatus::Done),
                            node->str_attr(attr::TITLE).transform([](std::string_view v) { return std::string(v); }),
                            node->int_attr(attr::STARTED),
                            node->int_attr(attr::ENDED),
                            job ? std::optional(job->id) : std::nullopt};
                id = node->str_attr(xattr::PART);
            } else {
                if (node->kind == K::Decision) index_decision(*node, turn.id);
                continue;
            }
            if (id) parts_.insert_or_assign(std::string(*id), Part{turn.id, std::move(message), std::move(oc), std::move(*kind)});
        }
    }

    void index_decision(const Node& node, NodeId turn) {
        auto request_id = node.str_attr(attr::REQUEST_ID);
        if (!request_id) return;
        Pending pending;
        pending.request_id = std::string(*request_id);
        if (node.str_attr(attr::KIND) == "question") {
            pending.question = true;
            const auto index = node.int_attr(xattr::INDEX);
            pending.index = index && *index >= 0 ? static_cast<std::size_t>(*index) : 0;
        }
        if (const CValue* a = node.attr(attr::ANSWER)) {
            std::vector<std::string> values;
            for (auto item : a->str_items()) values.emplace_back(item);
            pending.answer = std::move(values);
        }
        pending.turn = turn;
        pending.waiting = node.str_attr(attr::STATUS) == "waiting";
        decisions_.insert_or_assign(node.id, std::move(pending));
        const auto count = static_cast<std::size_t>(std::ranges::count_if(decisions_, [&](const auto& d) { return d.second.request_id == *request_id; }));
        for (auto& [_, d] : decisions_)
            if (d.request_id == *request_id && d.question) d.count = count;
    }
};

Mapper::Mapper(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Mapper::Mapper(Mapper&&) noexcept = default;
Mapper& Mapper::operator=(Mapper&&) noexcept = default;
Mapper::~Mapper() = default;

NodeId Mapper::root() const { return impl_->root_; }
const std::string& Mapper::native_id() const { return impl_->native_id_; }
const std::optional<std::string>& Mapper::model() const { return impl_->model_; }
loa::contracts::SessionState Mapper::state() const { return impl_->ledger_.state(); }
Mapper::Result Mapper::set_native_id(const DomWriter& w, std::string_view id) {
    impl_->native_id_ = std::string(id);
    return w.set(impl_->root_, attr::NATIVE_ID, CValue(id));
}
Mapper::Result Mapper::set_model(const DomWriter& w, std::string_view model) {
    impl_->model_ = std::string(model);
    return w.set(impl_->root_, attr::MODEL, CValue(model));
}
loa::Result<NodeId> Mapper::begin_turn(const DomWriter& w, std::string_view message_id, std::string_view text, std::string_view by) {
    return impl_->begin_turn(w, message_id, text, by);
}
Mapper::Result Mapper::fail_turn(const DomWriter& w, NodeId turn, std::string_view message) {
    LOA_CHECK(w.ext(turn, HARNESS, ext::ERROR, std::string(message)));
    return impl_->close_active(w, TurnStatus::Error);
}
Mapper::Result Mapper::cancel_turn(const DomWriter& w) { return impl_->close_active(w, TurnStatus::Cancelled); }
Mapper::Result Mapper::finish(const DomWriter& w) { return impl_->close_active(w.at(std::max(impl_->current_.last_ts, w.now())), std::nullopt); }
Mapper::Result Mapper::apply_event(const DomWriter& w, const Value& event) { return impl_->apply_event(w, event); }
Mapper::Result Mapper::message_updated(const DomWriter& w, const Value& info) { return impl_->message_updated(w, info); }
Mapper::Result Mapper::part_updated(const DomWriter& w, const Value& part) { return impl_->part_updated(w, part); }
loa::Result<std::optional<Reply>> Mapper::plan_reply(NodeId decision, const Answer& answer) const { return impl_->plan_reply(decision, answer); }
Mapper::Result Mapper::record_answer(const DomWriter& w, NodeId decision, const Answer& answer) {
    return impl_->record_answer(w, decision, answer);
}

loa::Result<Mapper> Mapper::start(const DomWriter& w, RootInfo info) {
    const Value& native = info.native;
    std::string native_id = str_or(native, "/id");
    const std::int64_t created = int_at(native, "/time/created").value_or(w.now());
    auto title = kit::jx::opt(native, "/title");
    std::optional<std::string> cwd = info.cwd ? info.cwd : kit::jx::opt(native, "/directory");
    std::string session_oc = kit::jx::rest(native, SESSION_FIELDS);
    std::optional<std::string> revert;
    if (const Value* r = native.find("revert"); r && !r->is_null()) revert = json::dump(*r);
    Attrs attrs{
        {std::string(attr::ID), CValue(info.session_id)},
        {std::string(attr::HARNESS), CValue(HARNESS)},
        {std::string(attr::NODE), CValue(info.node)},
        {std::string(attr::CREATED), CValue(created)},
        {std::string(attr::SCHEMA), CValue(static_cast<std::int64_t>(loa::core::SCHEMA_VERSION))},
    };
    const std::pair<std::string_view, std::optional<std::string>> optional[] = {
        {attr::CWD, cwd},
        {attr::PROJECT, info.project},
        {attr::MODEL, info.model},
        {attr::MODEL_ROLE, info.model_role},
        {attr::EFFORT, info.effort},
        {attr::TITLE, title},
        {attr::NATIVE_ID, native_id.empty() ? std::nullopt : std::optional(native_id)},
        {xattr::OC, session_oc.empty() ? std::nullopt : std::optional(session_oc)},
        {xattr::REVERT, revert},
    };
    for (const auto& [k, v] : optional)
        if (v) attrs.insert_or_assign(std::string(k), CValue(*v));
    if (info.mode) attrs.insert_or_assign(std::string(attr::MODE), CValue(*info.mode));
    LOA_BIND(root, w.at(created).insert(NodeId::DOCUMENT, K::Session, std::move(attrs), ""));
    Mapper out(std::make_unique<Impl>(*root, std::move(info.model)));
    Impl& m = *out.impl_;
    m.native_id_ = std::move(native_id);
    m.session_oc_ = std::move(session_oc);
    m.title_ = std::move(title);
    m.revert_ = std::move(revert);
    return out;
}

loa::Result<Mapper> Mapper::from_dom(const Dom& dom) {
    const Node* root = dom.root();
    if (!root) return kit::format("the session DOM is empty");
    const auto s = [&](std::string_view a) { return root->str_attr(a).transform([](std::string_view v) { return std::string(v); }); };
    Mapper out(std::make_unique<Impl>(root->id, s(attr::MODEL)));
    Impl& m = *out.impl_;
    m.native_id_ = s(attr::NATIVE_ID).value_or("");
    m.session_oc_ = s(xattr::OC).value_or("");
    m.title_ = s(attr::TITLE);
    m.revert_ = s(xattr::REVERT);
    m.ledger_ = kit::TurnLedger<std::string>::from_dom(dom);
    for (const Node* child : dom.children(root->id)) {
        if (child->kind == K::Turn) {
            m.index_turn(dom, *child);
        } else if (child->kind == K::Todo) {
            std::string status;
            if (auto x = child->str_attr(xattr::STATUS)) status = std::string(*x);
            else {
                auto st = child->str_attr(attr::STATE);
                status = st == "done" ? "completed" : std::string(st.value_or("pending"));
            }
            m.todos_.emplace_back(child->id, Todo{child->text, std::move(status), std::string(child->str_attr(xattr::PRIORITY).value_or(""))});
        } else if (child->kind == K::Compaction) {
            std::optional<std::int64_t> last;
            if (const CValue* covers = child->attr(attr::COVERS))
                if (auto list = covers->as_list())
                    for (const CValue& v : *list)
                        if (auto i = v.as_int(); i && (!last || *i > *last)) last = i;
            for (std::size_t at = 0; last && at < m.turn_seq_.size(); ++at)
                if (CValue(m.turn_seq_[at]) == CValue(*last)) {
                    m.covered_ = at + 1;
                    break;
                }
        }
    }
    if (auto turn = m.active())
        if (const Node* node = dom.get(*turn)) m.current_.last_ts = node->int_attr(attr::STARTED).value_or(0);
    return out;
}

} // namespace loa::harness::opencode
