#pragma once

// Private helpers shared by the dialects: JSON access, error shorthands, the turn ledger every
// mapper derives its state from, native-file walking and lossless residuals.

#include <algorithm>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "loa/harness/harness.hpp"
#include "loa/runtime/json.hpp"

// `auto var = expr;`, returning its error when it holds none.
#define LOA_BIND(var, ...)        \
    auto var = (__VA_ARGS__);     \
    if (!var) return std::unexpected(std::move(var).error())
#define LOA_COMMIT LOA_BIND
// Evaluates `expr`, returning its error on failure.
#define LOA_CHECK(...)                                                                      \
    do {                                                                                    \
        if (auto loa_r_ = (__VA_ARGS__); !loa_r_) return std::unexpected(std::move(loa_r_).error()); \
    } while (false)
#define LOA_CHECK_COMMIT LOA_CHECK

namespace loa::harness::kit {

using core::NodeId;
using Obj = runtime::json::Object;

inline std::unexpected<Error> protocol(std::string msg) { return fail(Errc::protocol, std::move(msg)); }
inline std::unexpected<Error> format(std::string msg) { return fail(Errc::parse, "malformed native session: " + std::move(msg)); }
inline std::unexpected<Error> unsupported(std::string_view harness, std::string_view what) {
    return fail(Errc::unsupported, std::string(harness) + " doesn't support " + std::string(what));
}
inline std::unexpected<Error> unknown_decision(NodeId id) {
    return fail(Errc::not_found, "unknown decision " + core::to_string(id));
}
inline std::unexpected<Error> closed() { return fail(Errc::closed, "the session is closed"); }
inline std::unexpected<Error> busy() { return fail(Errc::busy, "a turn is already running"); }

inline core::Attrs attrs_of(std::initializer_list<std::pair<std::string_view, core::Value>> pairs) {
    return core::into_attrs(pairs);
}

inline std::string_view trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n\v\f");
    if (b == std::string_view::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t\r\n\v\f") - b + 1);
}

// The id as a pending-map key: a string id as is, anything else as JSON text.
inline std::string id_key(const Json& id) {
    if (const auto* s = id.as_string()) return *s;
    return runtime::json::dump(id);
}

// `provider/model` split at the first `/`.
inline std::optional<std::pair<std::string, std::string>> split_model(std::string_view model) {
    const auto slash = model.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    return std::pair{std::string(model.substr(0, slash)), std::string(model.substr(slash + 1))};
}

// The file's bytes in standard base64; `nullopt` when it can't be opened.
[[nodiscard]] std::optional<std::string> read_base64(const std::filesystem::path& path);
// Invalid UTF-8 sequences replaced with U+FFFD.
[[nodiscard]] std::string utf8_lossy(std::string_view s);

namespace jx {
using J = Json;
using Obj = runtime::json::Object;
// Sorts object keys recursively.
void sort_json(J& value);
inline std::string canonical(J value) {
    sort_json(value);
    return runtime::json::dump(value);
}
template <typename O>
auto* member(O& obj, std::string_view key) {
    auto it = std::ranges::find_if(obj, [&](const auto& p) { return p.first == key; });
    return it == obj.end() ? nullptr : &it->second;
}
inline void set_key(Obj& obj, std::string_view key, J value) {
    if (auto* old = member(obj, key)) *old = std::move(value);
    else obj.emplace_back(std::string(key), std::move(value));
}
inline std::optional<std::string_view> str_of(const J* v) {
    if (v)
        if (auto* s = v->as_string()) return *s;
    return std::nullopt;
}
inline std::optional<std::string_view> str_at(const J* v, std::string_view key) { return v ? str_of(v->find(key)) : std::nullopt; }
// JSON pointer (`/a/0/b`) access; a lookup that misses or crosses a non-container yields null.
const J* at(const J& value, std::string_view pointer);
inline const std::string* str(const J& v, std::string_view ptr) { auto* f = at(v, ptr); return f ? f->as_string() : nullptr; }
inline std::optional<std::string_view> sv(const J& v, std::string_view ptr) { auto* s = str(v, ptr); return s ? std::optional<std::string_view>(*s) : std::nullopt; }
inline std::optional<std::string> opt(const J& v, std::string_view ptr) { auto* s = str(v, ptr); return s ? std::optional(*s) : std::nullopt; }
inline std::string str_or(const J& v, std::string_view ptr) { auto* s = str(v, ptr); return s ? *s : std::string(); }
// An integer, or a float holding one.
std::optional<std::int64_t> int_at(const J& value, std::string_view pointer);
inline bool flag(const J& v, std::string_view ptr) { auto* f = at(v, ptr); return f && f->as_bool() && *f->as_bool(); }
inline const J& or_null(const J* v) { static const J null; return v ? *v : null; }
inline J get(const J& v, std::string_view ptr) { return or_null(at(v, ptr)); }
inline const runtime::json::Array& items(const J& v, std::string_view ptr) {
    static const runtime::json::Array none;
    auto* f = at(v, ptr);
    return f && f->as_array() ? *f->as_array() : none;
}
inline std::vector<std::string> strings(const J& v, std::string_view ptr) {
    std::vector<std::string> out;
    for (const auto& i : items(v, ptr)) if (auto* s = i.as_string()) out.push_back(*s);
    return out;
}
// A copy of `value` without the leaves at `pointers`; emptied objects stay. Removal swaps the
// last member into the removed slot, as serde_json's `preserve_order` map does.
J without(const J& value, std::span<const std::string_view> pointers);
// `without` as JSON text; empty when nothing is left.
std::string rest(const J& value, std::span<const std::string_view> pointers);
// Sets the leaf at `pointer`, creating objects on the way.
void put(J& value, std::string_view pointer, J leaf);
// An empty text as `{}`.
inline Result<J> parse_object(std::string_view text) { return text.empty() ? Result<J>(J(Obj{})) : runtime::json::parse(text); }
} // namespace jx

// Runs host tool `name` of the session with JSON text `args`.
inline Result<contracts::ToolOutput> host_tool(const Engine& e, std::string_view name, std::string_view args) {
    return contracts::call_tool(e.config().host_tools, {e.config().session_id}, name, args);
}

// Inserts the `<session>` root of a new session from its config (with its parent link).
[[nodiscard]] Result<NodeId> insert_root(const core::DomWriter& w, std::string_view harness,
                                         const contracts::SessionConfig& config);

// What `TurnLedger::end_turn` reports, in order: each child it cancels, then the turn.
namespace end_event {
template <typename K>
struct Child {
    const K* key;
    NodeId node;
};
struct Decision {
    NodeId node;
};
struct Turn {
    NodeId node;
    core::TurnStatus status;
};
} // namespace end_event
template <typename K>
using EndEvent = std::variant<end_event::Child<K>, end_event::Decision, end_event::Turn>;

template <typename K>
struct OpenTurn {
    NodeId node;
    std::unordered_map<K, NodeId> open;
    std::vector<NodeId> waiting;
};

// A session's open turn and what is open inside it (messages and calls by harness key,
// waiting decisions), so every dialect derives its state and closes turns alike.
template <typename K>
class TurnLedger {
  public:
    explicit TurnLedger(NodeId session) : session(session) {}

    // A resumed session: its last turn when still open.
    [[nodiscard]] static TurnLedger from_dom(const core::Dom& dom) {
        using namespace core;
        TurnLedger ledger(dom.root() ? dom.root()->id : NodeId::DOCUMENT);
        auto turns = dom.children_of_kind(ledger.session, ElementKind::Turn);
        if (turns.empty()) return ledger;
        const Node* last = turns.back();
        auto status = last->str_attr(attr::STATUS);
        auto parsed = status ? parse<TurnStatus>(*status) : std::nullopt;
        if (parsed != TurnStatus::Running && parsed != TurnStatus::Waiting) return ledger;
        ledger.turn_ = OpenTurn<K>{last->id, {}, {}};
        for (const Node& n : dom.descendants(last->id))
            if (n.kind == ElementKind::Decision && n.str_attr(attr::STATUS) == as_str(DecisionStatus::Waiting))
                ledger.turn_->waiting.push_back(n.id);
        return ledger;
    }

    [[nodiscard]] contracts::SessionState state() const {
        using contracts::SessionState;
        if (closed_) return SessionState::Closed;
        if (!turn_) return SessionState::Idle;
        return turn_->waiting.empty() ? SessionState::Running : SessionState::Waiting;
    }
    [[nodiscard]] const OpenTurn<K>* turn() const { return turn_ ? &*turn_ : nullptr; }

    Result<NodeId> begin(const core::DomWriter& w, const contracts::Prompt& p) { return begin_with(w, &p); }
    // Opens a turn with the user's message when there is one.
    Result<NodeId> begin_with(const core::DomWriter& w, const contracts::Prompt* prompt) {
        using namespace core;
        auto node = w.insert(session, ElementKind::Turn, Attrs{{std::string(attr::STATUS), TurnStatus::Running}});
        if (!node) return node;
        if (prompt) {
            Attrs by{{std::string(attr::ROLE), Role::User},
                     {std::string(attr::STATUS), MessageStatus::Done},
                     {std::string(attr::BY), prompt->by}};
            if (auto m = w.insert(*node, ElementKind::Message, std::move(by), prompt->text); !m)
                return std::unexpected(std::move(m).error());
        }
        turn_ = OpenTurn<K>{*node, {}, {}};
        return node;
    }
    void adopt(NodeId node) { turn_ = OpenTurn<K>{node, {}, {}}; }
    void open(K key, NodeId node) {
        if (turn_) turn_->open.insert_or_assign(std::move(key), node);
    }
    [[nodiscard]] std::optional<NodeId> get(const K& key) const {
        if (!turn_) return std::nullopt;
        auto it = turn_->open.find(key);
        return it == turn_->open.end() ? std::nullopt : std::optional(it->second);
    }
    std::optional<NodeId> take(const K& key) {
        auto node = get(key);
        if (node) turn_->open.erase(key);
        return node;
    }
    void wait(NodeId decision) {
        if (turn_) turn_->waiting.push_back(decision);
    }
    void answered(NodeId decision) {
        if (turn_) std::erase(turn_->waiting, decision);
    }

    // Cancels what is still open (as `error` when the turn failed), closes the turn and reports
    // each step to `hook`.
    template <typename Hook>
    Result<> end_turn(const core::DomWriter& w, core::TurnStatus status, Hook&& hook) {
        using namespace core;
        if (!turn_) return {};
        OpenTurn<K> turn = std::move(*std::exchange(turn_, std::nullopt));
        for (const auto& [key, node] : turn.open) {
            if (auto r = w.set(node, attr::STATUS, status == TurnStatus::Error ? CallStatus::Error : CallStatus::Cancelled); !r)
                return r;
            hook(EndEvent<K>{end_event::Child<K>{&key, node}});
        }
        for (NodeId decision : turn.waiting) {
            if (auto r = w.close(decision, DecisionStatus::Cancelled); !r) return r;
            hook(EndEvent<K>{end_event::Decision{decision}});
        }
        if (auto r = w.close(turn.node, status); !r) return r;
        hook(EndEvent<K>{end_event::Turn{turn.node, status}});
        return {};
    }
    Result<> end_turn(const core::DomWriter& w, core::TurnStatus status) {
        return end_turn(w, status, [](const EndEvent<K>&) {});
    }
    void close() { closed_ = true; }

    NodeId session;

  private:
    std::optional<OpenTurn<K>> turn_;
    bool closed_ = false;
};

// ---- native session files

[[nodiscard]] std::optional<contracts::NativeSession> native_at(std::string_view harness, std::filesystem::path path,
                                                                std::optional<std::string> project,
                                                                std::optional<std::string> title);
// Files exactly `depth` folders below `dir` whose name passes `keep`.
[[nodiscard]] std::vector<std::filesystem::path> walk(const std::filesystem::path& dir, std::size_t depth,
                                                      const std::function<bool(std::string_view)>& keep);
[[nodiscard]] std::optional<std::string> parent_name(const std::filesystem::path& path);
// `$variable` when set and non-empty, else `$HOME/fallback`.
[[nodiscard]] std::filesystem::path config_dir(const char* variable, std::string_view fallback);

// Lossless round trips: unmodelled fields stay as residual JSON on the node; multi-part text is
// joined with its part lengths recorded so export can split it again.
namespace residual {
[[nodiscard]] std::string attr_name(std::string_view harness);
[[nodiscard]] Obj take(Obj& obj, std::span<const std::string_view> keep);
[[nodiscard]] Obj restore(const core::Node& node, std::string_view harness);
[[nodiscard]] std::pair<std::string, std::vector<core::Value>> join_parts(std::span<const std::string_view> parts,
                                                                         std::string_view separator);
[[nodiscard]] std::optional<std::vector<std::string_view>> split_parts(std::string_view text, std::string_view separator,
                                                                      std::span<const core::Value> lengths);
} // namespace residual

} // namespace loa::harness::kit
