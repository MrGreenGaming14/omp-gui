#include "mapper.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <string_view>
#include <unordered_map>
#include <unordered_set>


namespace loa::harness::omp2 {
namespace {
using namespace core;
using namespace contracts;
using Id = NodeId;
using runtime::json::Array;
using runtime::json::Object;

// A stable omp2 node id; 1 to 4 are the `<session><meta/><body/><queues/></session>` skeleton.
struct Handle {
    std::uint64_t value = 0;
    friend constexpr auto operator<=>(Handle, Handle) = default;
};
constexpr Handle ROOT{1}, BODY{3};

// An element name; custom (tool) names carry a `tool:` prefix on the wire or aren't known.
struct Tag {
    std::string name;
    bool custom = false;
    [[nodiscard]] bool is(std::string_view n) const { return !custom && name == n; }
};
constexpr std::string_view KNOWN_TAGS[] = {
    "session", "meta", "body", "queues", "todo", "item", "jobs", "job", "directors", "director", "con", "var", "compaction",
    "turn", "user", "assistant", "developer", "notice", "steering", "prompts", "prompt", "subagent", "input", "result", "diag", "usage",
};
Tag tag_from_wire(std::string_view wire) {
    if (wire.starts_with("tool:")) return Tag{std::string(wire.substr(5)), true};
    return Tag{std::string(wire), std::ranges::find(KNOWN_TAGS, wire) == std::end(KNOWN_TAGS)};
}
// A property name without the wire `custom:` prefix.
std::string prop_from_wire(std::string_view wire) { return std::string(wire.starts_with("custom:") ? wire.substr(7) : wire); }

std::optional<Handle> handle_of(const Json* v) {
    auto n = v ? v->as_u64() : std::nullopt;
    return n ? std::optional(Handle{*n}) : std::nullopt;
}
// An optional handle: absent or `null` is `nullopt`; `false` when it is something else.
bool opt_handle(const Json* v, std::optional<Handle>& out) {
    out = handle_of(v);
    return out || !v || v->is_null();
}
// An optional string field: absent or `null` is `nullopt`; `false` when it is something else.
bool opt_str(const Json& obj, std::string_view key, std::optional<std::string>& out) {
    const Json* v = obj.find(key);
    out = v && v->as_string() ? std::optional(*v->as_string()) : std::nullopt;
    return out || !v || v->is_null();
}

enum class Element { Turn, User, Block, Call, Input, Result, Usage, Todo, Job, Subagent, Compaction };
enum class Rule { Root, Flatten, Assistant, Element, Ext };
enum class TargetKind { Unset, Root, Flat, Assistant, Node };
struct ResolvedRule { Rule rule; std::optional<Element> element; };

loa::Error bad(std::string_view what) { return ::loa::Error(::loa::Errc::protocol, "malformed omp2 event: " + std::string(what)); }
loa::Error unknown(Handle h) {
    return ::loa::Error(::loa::Errc::protocol, "omp2 named node " + std::to_string(h.value) + ", which it never inserted");
}
std::string x(std::string_view prop) { return "x-" + std::string(prop); }
Value handle_value(Handle h) {
    return Value(static_cast<std::int64_t>(std::min<std::uint64_t>(h.value, std::numeric_limits<std::int64_t>::max())));
}
std::optional<Value> to_value(const Json& v) {
    if (v.is_null()) return std::nullopt;
    if (auto p = v.as_bool()) return Value(*p);
    if (v.is_number()) {
        if (auto n = v.as_i64()) return Value(*n);
        return Value(v.as_f64().value_or(std::numeric_limits<double>::quiet_NaN()));
    }
    if (auto p = v.as_string()) return Value(*p);
    return Value(runtime::json::dump(v));
}
std::string_view stop_status(std::string_view reason) {
    if (reason == "aborted" || reason == "cancelled") return "cancelled";
    return reason == "error" ? "error" : "done";
}

ElementKind kind(Element e) {
    constexpr ElementKind kinds[] = {ElementKind::Turn, ElementKind::Message, ElementKind::Message, ElementKind::Call,
                                     ElementKind::Input, ElementKind::Result, ElementKind::Usage, ElementKind::Todo,
                                     ElementKind::Job, ElementKind::Job, ElementKind::Compaction};
    return kinds[static_cast<int>(e)];
}

ResolvedRule rule(const Tag& tag, const Tag& parent_tag, std::optional<ElementKind> parent) {
    if (!parent) return {Rule::Ext, {}};
    if (tag.custom) {
        if (*parent == ElementKind::Turn && parent_tag.is("assistant") && tag.name == "assistant-content")
            return {Rule::Element, Element::Block};
        if (*parent == ElementKind::Turn && parent_tag.is("turn")) return {Rule::Element, Element::Call};
        return {Rule::Ext, {}};
    }
    if (tag.name == "session") return {Rule::Root, {}};
    if (tag.name == "meta" || tag.name == "body" || tag.name == "todo" || tag.name == "jobs") return {Rule::Flatten, {}};
    if (tag.name == "assistant") return {Rule::Assistant, {}};
    constexpr std::pair<std::string_view, Element> elements[] = {
        {"turn", Element::Turn}, {"user", Element::User}, {"item", Element::Todo}, {"job", Element::Job},
        {"subagent", Element::Subagent}, {"compaction", Element::Compaction}, {"input", Element::Input},
        {"result", Element::Result}, {"usage", Element::Usage}};
    for (auto [name, e] : elements) if (tag.name == name) return {Rule::Element, e};
    return {Rule::Ext, {}};
}

constexpr unsigned bit(Element e) { return 1u << static_cast<int>(e); }
constexpr unsigned ON_TURN = bit(Element::Turn), ON_USER = bit(Element::User), ON_BLOCK = bit(Element::Block),
                   ON_CALL = bit(Element::Call), ON_INPUT = bit(Element::Input), ON_RESULT = bit(Element::Result),
                   ON_USAGE = bit(Element::Usage), ON_TODO = bit(Element::Todo), ON_COMPACTION = bit(Element::Compaction),
                   ON_JOBS = bit(Element::Job) | bit(Element::Subagent);

// omp2 prop -> app attribute, per element.
struct Dest { unsigned elements; std::string_view prop, attr; };
constexpr Dest DESTS[] = {
    {ON_TURN | ON_USER | ON_JOBS, "id", attr::ID}, {ON_CALL, "id", attr::CALL_ID}, {ON_USER | ON_BLOCK | ON_INPUT | ON_RESULT, "text", TEXT},
    {ON_USER, "author", attr::BY}, {ON_BLOCK, "kind", attr::KIND}, {ON_CALL | ON_JOBS, "status", attr::STATUS},
    {ON_CALL, "i", attr::TITLE}, {ON_RESULT, "truncated", attr::TRUNCATED},
    {ON_USAGE, "tokens-in", attr::INPUT_TOKENS}, {ON_USAGE, "tokens-out", attr::OUTPUT_TOKENS},
    {ON_USAGE, "cache-read", attr::CACHE_READ_TOKENS}, {ON_USAGE, "cache-write", attr::CACHE_WRITE_TOKENS},
    {ON_USAGE, "cost-nano-usd", attr::COST}, {ON_USAGE, "duration-ms", attr::DURATION_MS}, {ON_USAGE, "model", attr::MODEL},
    {ON_TODO, "label", TEXT}, {ON_TODO, "status", attr::STATE}, {ON_TODO, "phase", attr::PHASE},
    {ON_COMPACTION, "summary", TEXT}, {ON_COMPACTION, "tokens-before", attr::TOKENS_BEFORE},
    {ON_JOBS, "label", attr::TITLE}, {ON_JOBS, "agent", attr::AGENT}, {ON_JOBS, "exit", attr::EXIT_CODE},
};
std::optional<std::string_view> dest(Element e, std::string_view prop) {
    for (const auto& d : DESTS) if ((d.elements & bit(e)) && d.prop == prop) return d.attr;
    return std::nullopt;
}

// omp2 enum value -> app enum value, per element and attribute.
struct EnumValue { unsigned elements; std::string_view attr, raw, value; };
constexpr EnumValue ENUM_VALUES[] = {
    {ON_CALL, attr::STATUS, "arguments", "pending"}, {ON_CALL, attr::STATUS, "running", "running"},
    {ON_CALL, attr::STATUS, "ok", "done"}, {ON_CALL, attr::STATUS, "error", "error"},
    {ON_CALL, attr::STATUS, "cancelled", "cancelled"}, {ON_CALL, attr::STATUS, "aborted", "cancelled"},
    {ON_TODO, attr::STATE, "pending", "pending"}, {ON_TODO, attr::STATE, "blocked", "pending"},
    {ON_TODO, attr::STATE, "in_progress", "in_progress"}, {ON_TODO, attr::STATE, "completed", "done"},
    {ON_TODO, attr::STATE, "abandoned", "cancelled"},
    {ON_JOBS, attr::STATUS, "running", "running"}, {ON_JOBS, attr::STATUS, "completed", "done"},
    {ON_JOBS, attr::STATUS, "done", "done"}, {ON_JOBS, attr::STATUS, "ok", "done"},
    {ON_JOBS, attr::STATUS, "failed", "error"}, {ON_JOBS, attr::STATUS, "error", "error"},
    {ON_JOBS, attr::STATUS, "cancelled", "cancelled"}, {ON_JOBS, attr::STATUS, "killed", "cancelled"},
    {ON_JOBS, attr::STATUS, "aborted", "cancelled"},
    {ON_BLOCK, attr::KIND, "text", "text"}, {ON_BLOCK, attr::KIND, "thinking", "thinking"},
};
std::optional<std::string_view> enum_value(Element e, std::string_view name, std::string_view raw) {
    for (const auto& v : ENUM_VALUES) if ((v.elements & bit(e)) && v.attr == name && v.raw == raw) return v.value;
    return std::nullopt;
}

Attrs fixed_attrs(Element e, const Tag& tag) {
    using namespace attr;
    switch (e) {
    case Element::Turn: return {{std::string(STATUS), "running"}};
    case Element::User: return {{std::string(ROLE), "user"}, {std::string(STATUS), "done"}};
    case Element::Block: return {{std::string(ROLE), "assistant"}, {std::string(STATUS), "streaming"}};
    case Element::Call: return {{std::string(TOOL), tag.name}, {std::string(STATUS), "running"}};
    case Element::Input: return {{std::string(FORMAT), "json"}};
    case Element::Job: return {{std::string(KIND), "shell"}};
    case Element::Subagent: return {{std::string(KIND), "subagent"}};
    default: return {};
    }
}

std::pair<std::string, std::optional<Value>> element_write(Element e, std::string_view prop, const Json& v) {
    auto mapped = dest(e, prop);
    if (!mapped) return {x(prop), to_value(v)};
    if (v.is_null()) return {std::string(*mapped), std::nullopt};
    if (*mapped == TEXT) {
        if (auto text = v.as_string()) return {std::string(TEXT), Value(*text)};
    } else if (*mapped == attr::COST) {
        if (auto nano = v.as_f64()) return {std::string(attr::COST), Value(*nano / 1e9)};
    } else if (const auto* s = spec(kind(e)).attr(*mapped)) {
        if (!s->values.empty()) {
            if (auto raw = v.as_string()) if (auto value = enum_value(e, *mapped, *raw)) return {std::string(*mapped), Value(*value)};
        } else if ((s->ty == ValueType::Bool && v.is_bool()) ||
                   (s->ty == ValueType::Str && (v.is_string() || v.is_array() || v.is_object()))) {
            return {std::string(*mapped), to_value(v)};
        } else if (s->ty == ValueType::Int) {
            if (auto n = v.as_i64()) return {std::string(*mapped), Value(*n)};
        } else if (s->ty == ValueType::Float) {
            if (auto n = v.as_f64()) return {std::string(*mapped), Value(*n)};
        }
    }
    return {x(prop), to_value(v)};
}

template <typename Map, typename Pred> void erase_where(Map& map, Pred pred) {
    for (auto it = map.begin(); it != map.end();) it = pred(*it) ? map.erase(it) : std::next(it);
}
} // namespace

struct Omp2Mapper::Impl {
    using Result = loa::Result<>;
    struct Target {
        TargetKind kind = TargetKind::Unset;
        Id id{};
        std::optional<Element> element;
    };
    struct Node {
        Tag tag;
        std::optional<Handle> parent;
        std::vector<Handle> kids;
        std::vector<std::pair<std::string, Json>> props;
        std::optional<std::string> content;
        Target target;
        // A wire `NodeSpec` (`{tag, props: [[name, value]…], kids?, content?}`).
        static std::optional<Node> decode(const Json& v, std::optional<Handle> parent) {
            const Json* props = v.find("props");
            const auto* tag = kit::jx::str(v, "/tag");
            if (!tag || (props && !props->as_array())) return std::nullopt;
            Node n{tag_from_wire(*tag), parent};
            for (const Json& kv : props ? *props->as_array() : Array{}) {
                const Array* pair = kv.as_array();
                if (!pair || pair->size() != 2 || !(*pair)[0].as_string()) return std::nullopt;
                if (auto name = prop_from_wire(*(*pair)[0].as_string()); name != "order") n.props.emplace_back(std::move(name), (*pair)[1]);
            }
            if (const Json* kids = v.find("kids")) {
                if (!kids->as_array()) return std::nullopt;
                for (const Json& k : *kids->as_array())
                    if (auto h = handle_of(&k)) n.kids.push_back(*h);
                    else return std::nullopt;
            }
            if (!opt_str(v, "content", n.content)) return std::nullopt;
            return n;
        }
        [[nodiscard]] const Json* prop(std::string_view name) const {
            for (const auto& [key, value] : props) if (key == name) return &value;
            return nullptr;
        }
    };
    struct TextStream { Id id; };
    struct PropStream { Handle handle; std::string prop; std::string text; };
    struct IgnoredStream {};
    using Stream = std::variant<TextStream, PropStream, IgnoredStream>;
    struct Approval { std::string prompt_id; bool allow_session; };
    struct Select { Json id; std::vector<std::string> options; };
    using Pending = std::variant<Approval, Select>;

    kit::TurnLedger<std::string> ledger_;
    std::uint64_t high_water_ = 0;
    std::map<Handle, Node> tree_;
    std::map<Handle, Id> ids_;
    std::unordered_map<Id, std::pair<Handle, Id>> back_;
    std::unordered_map<std::uint32_t, Stream> streams_;
    std::map<std::pair<Handle, std::string>, std::string> seed_;
    std::optional<std::pair<Id, std::optional<Id>>> pending_;
    std::optional<Id> turn_;
    std::map<Id, bool> open_;
    std::unordered_map<std::string, Id> calls_;
    std::unordered_map<Id, Pending> decisions_;

    explicit Impl(kit::TurnLedger<std::string> ledger) : ledger_(std::move(ledger)) {}

    loa::Result<Id> begin(const DomWriter& w, const contracts::Prompt& prompt) {
        Attrs attrs{{std::string(attr::STATUS), "running"}, {std::string(attr::STARTED), w.now()}};
        LOA_BIND(turn, w.commit(Draft{ledger_.session, core::op::Insert{ledger_.session, turn_index(), ElementKind::Turn, std::move(attrs), {}}}));
        Attrs user{{std::string(attr::ROLE), "user"}, {std::string(attr::STATUS), "done"}, {std::string(attr::BY), prompt.by}};
        LOA_BIND(message, w.insert(*turn, ElementKind::Message, std::move(user), prompt.text));
        pending_ = std::pair{*turn, std::optional<Id>{*message}};
        turn_ = *turn;
        ledger_.adopt(*turn);
        return *turn;
    }
    Result finish(const DomWriter& w, TurnStatus status) {
        pending_.reset();
        if (!running_turn()) return {};
        const auto* message = status == TurnStatus::Done ? "done" : status == TurnStatus::Error ? "error" : "cancelled";
        const auto* call = status == TurnStatus::Error ? "error" : "cancelled";
        auto open = std::move(open_);
        open_.clear();
        for (auto [id, is_call] : open) {
            if (is_call) LOA_CHECK(w.close(id, call));
            else LOA_CHECK(w.set(id, attr::STATUS, message));
        }
        LOA_CHECK(ledger_.end_turn(w, status));
        return {};
    }
    std::optional<Id> running_turn() {
        if (!ledger_.turn() && turn_) ledger_.adopt(*turn_);
        return turn_;
    }
    void turn_seen(Id id) {
        turn_ = id;
        if (ledger_.turn() && ledger_.turn()->node != id) ledger_.adopt(id);
    }

    Result frame(const DomWriter& w, const Json& msg, std::string_view type) {
        if (type == "agent_end") {
            for (const auto& [decision, ignored] : std::exchange(decisions_, {})) {
                LOA_CHECK(w.close(decision, DecisionStatus::Cancelled));
                ledger_.answered(decision);
            }
            auto error = kit::jx::opt(msg, "/error");
            if (error && turn_) LOA_CHECK(w.ext(*turn_, "omp2", "error", *error));
            return finish(w, error ? TurnStatus::Error : kit::jx::flag(msg, "/cancelled") ? TurnStatus::Cancelled : TurnStatus::Done);
        }
        if (type == "tool_approval_request") {
            auto prompt_id = kit::jx::opt(msg, "/promptId");
            if (!prompt_id) return std::unexpected(bad("an approval request without promptId"));
            std::optional<Id> call;
            if (auto id = kit::jx::opt(msg, "/toolCallId")) if (auto it = calls_.find(*id); it != calls_.end()) call = it->second;
            const Json* scopes = msg.find("scopes");
            const bool allow_session = !scopes || !scopes->as_array() || std::ranges::contains(kit::jx::strings(msg, "/scopes"), "session");
            Value::List options{Value(answer::ALLOW_ONCE)};
            if (allow_session) options.emplace_back(answer::ALLOW_SESSION);
            options.emplace_back(answer::DENY);
            Attrs attrs{{std::string(attr::KIND), DecisionKind::Approval},
                        {std::string(attr::OPTIONS), Value(std::move(options))},
                        {std::string(attr::REQUEST_ID), *prompt_id}};
            if (call) attrs.emplace(attr::CALL, *call);
            if (auto title = kit::jx::opt(msg, "/title")) attrs.emplace(attr::TITLE, *title);
            if (const Json* timeout = msg.find("timeoutMs"); timeout && timeout->as_i64()) attrs.emplace(attr::TIMEOUT_MS, *timeout->as_i64());
            return decide(w, call, std::move(attrs), kit::jx::str_or(msg, "/body"), Approval{std::move(*prompt_id), allow_session});
        }
        if (type == "extension_ui_request" && kit::jx::sv(msg, "/method") == "select") {
            const Json id = kit::jx::get(msg, "/id");
            auto options = kit::jx::strings(msg, "/options");
            Attrs attrs{{std::string(attr::KIND), DecisionKind::Question},
                        {std::string(attr::REQUEST_ID), kit::id_key(id)},
                        {std::string(attr::OPTIONS), Value(options)},
                        {std::string(attr::MULTI), kit::jx::flag(msg, "/multi")}};
            return decide(w, {}, std::move(attrs), kit::jx::str_or(msg, "/title"), Select{id, std::move(options)});
        }
        return {};
    }
    Result decide(const DomWriter& w, std::optional<Id> call, Attrs attrs, std::string text, Pending pending) {
        auto turn = running_turn();
        attrs.emplace(attr::STATUS, DecisionStatus::Waiting);
        attrs.emplace(attr::CREATED, w.now());
        LOA_BIND(decision, w.insert(call.value_or(turn.value_or(ledger_.session)), ElementKind::Decision, std::move(attrs), std::move(text)));
        decisions_.emplace(*decision, std::move(pending));
        if (turn) {
            LOA_CHECK(w.set(*turn, attr::STATUS, TurnStatus::Waiting));
            ledger_.wait(*decision);
        }
        return {};
    }

    Result dom(const DomWriter& w, const Json& msg, std::string_view kind) {
        if (tree_.empty() && kind != "snapshot@1") {
            if (!ids_.empty()) return std::unexpected(bad("a resumed session must start with a snapshot"));
            Array nodes;
            for (std::uint64_t h = 1; h <= 4; ++h) {
                Object spec{{"tag", h == 1 ? "session" : h == 2 ? "meta" : h == 3 ? "body" : "queues"}};
                if (h == 1) spec.emplace_back("kids", Array{2, 3, 4});
                nodes.emplace_back(Object{{"handle", h}, {"parent", h == 1 ? Json() : Json(1)}, {"node", std::move(spec)}});
            }
            LOA_CHECK(reset(w, Json(Object{{"high_water", 4}, {"nodes", std::move(nodes)}})));
        }
        if (kind == "patch@1") {
            const Json* ops = kit::jx::at(msg, "/data/ops");
            if (!ops || !ops->as_array()) return std::unexpected(bad("a patch without ops"));
            for (const Json& operation : *ops->as_array()) LOA_CHECK(op(w, operation));
            return {};
        }
        if (kind == "stream@1") {
            std::optional<Handle> h;
            std::optional<std::string> prop, text;
            const auto sid = msg.find("sid") ? msg.find("sid")->as_u64() : std::nullopt;
            const auto op = kit::jx::sv(msg, "/op");
            if (!sid || *sid > std::numeric_limits<std::uint32_t>::max() || !opt_handle(msg.find("node"), h) || !opt_str(msg, "prop", prop) ||
                !opt_str(msg, "text", text) || (op != "open" && op != "append" && op != "close"))
                return std::unexpected(bad("a stream record"));
            std::optional<std::pair<Handle, std::string>> bound;
            if (h && prop) bound.emplace(*h, prop_from_wire(*prop));
            return stream(w, static_cast<std::uint32_t>(*sid), *op, std::move(bound), std::move(text));
        }
        if (kind == "snapshot@1") return reset(w, kit::jx::get(msg, "/data"));
        return std::unexpected(bad("an unknown record kind"));
    }

    loa::Result<const Node*> node(Handle h) const {
        if (auto it = tree_.find(h); it != tree_.end()) return &it->second;
        return std::unexpected(unknown(h));
    }
    const std::vector<Handle>& kids(Handle h) const {
        static const std::vector<Handle> empty;
        auto it = tree_.find(h);
        return it == tree_.end() ? empty : it->second.kids;
    }
    std::optional<Target> target(Handle h) const {
        auto it = tree_.find(h);
        return it == tree_.end() ? std::nullopt : std::optional<Target>{it->second.target};
    }
    // The app node `h` stands for, when it is an element of `e` (any element when unset).
    std::optional<Id> element_id(Handle h, std::optional<Element> e = {}) const {
        auto t = target(h);
        if (!t || t->kind != TargetKind::Node || (e && t->element != e)) return {};
        return t->id;
    }
    bool flat(Handle h) const {
        auto t = target(h);
        return t && (t->kind == TargetKind::Flat || t->kind == TargetKind::Assistant);
    }
    void set_target(Handle h, Target t) {
        if (auto it = tree_.find(h); it != tree_.end()) it->second.target = t;
    }
    void bind(Handle h, Id id, Id parent) {
        ids_.insert_or_assign(h, id);
        back_.insert_or_assign(id, std::pair{h, parent});
    }
    loa::Result<std::pair<Id, std::optional<ElementKind>>> app_parent_of(Handle at) const {
        while (true) {
            LOA_BIND(n, node(at));
            switch ((*n)->target.kind) {
            case TargetKind::Root: return std::pair{ledger_.session, std::optional<ElementKind>{ElementKind::Session}};
            case TargetKind::Node:
                return std::pair{(*n)->target.id, (*n)->target.element.transform([](Element e) { return kind(e); })};
            case TargetKind::Flat: case TargetKind::Assistant:
                if (!(*n)->parent) return std::unexpected(bad("a container without a parent"));
                at = *(*n)->parent;
                break;
            case TargetKind::Unset: return std::unexpected(unknown(at));
            }
        }
    }
    // The app parent of `h`, which must have an omp2 parent.
    loa::Result<std::pair<Id, std::optional<ElementKind>>> app_parent(Handle h, std::string_view what) const {
        const auto& n = tree_.at(h);
        if (!n.parent) return std::unexpected(bad(what));
        return app_parent_of(*n.parent);
    }
    std::optional<std::uint32_t> app_index(Handle h) const {
        std::optional<Handle> origin;
        if (auto it = tree_.find(h); it != tree_.end()) origin = it->second.parent;
        while (origin && flat(*origin)) origin = tree_.at(*origin).parent;
        auto& siblings = kids(origin.value_or(ROOT));
        std::vector<Handle> stack(siblings.rbegin(), siblings.rend());
        std::uint32_t count = 0;
        bool seen = false;
        while (!stack.empty()) {
            auto at = stack.back();
            stack.pop_back();
            if (at == h) seen = true;
            else if (element_id(at)) {
                if (seen) return count;
                ++count;
            } else if (flat(at)) {
                auto& children = kids(at);
                stack.insert(stack.end(), children.rbegin(), children.rend());
            }
        }
        return std::nullopt;
    }
    void app_nodes(Handle h, std::vector<Id>& out) const {
        auto t = target(h);
        if (!t) return;
        if (t->kind == TargetKind::Node) out.push_back(t->id);
        else if (t->kind == TargetKind::Flat || t->kind == TargetKind::Assistant || t->kind == TargetKind::Root)
            for (auto child : kids(h)) app_nodes(child, out);
    }
    std::optional<std::uint32_t> turn_index() const {
        auto& root = kids(ROOT);
        auto body = std::ranges::find(root, BODY);
        if (body == root.end()) return {};
        auto count = [this](auto first, auto last) {
            std::vector<Id> out;
            for (; first != last; ++first) app_nodes(*first, out);
            return out.size();
        };
        auto before = count(root.begin(), body + 1);
        if (!count(body + 1, root.end()) || before > std::numeric_limits<std::uint32_t>::max()) return {};
        return static_cast<std::uint32_t>(before);
    }
    bool under(Id id, const std::unordered_set<Id>& set) const {
        while (!set.contains(id)) {
            auto it = back_.find(id);
            if (it == back_.end()) return false;
            id = it->second.second;
        }
        return true;
    }
    void forget(const std::unordered_set<Id>& gone) {
        erase_where(open_, [&](const auto& kv) { return gone.contains(kv.first); });
        erase_where(calls_, [&](const auto& kv) { return gone.contains(kv.second); });
        erase_where(streams_, [&](const auto& kv) {
            auto* s = std::get_if<TextStream>(&kv.second);
            return s && gone.contains(s->id);
        });
        if (turn_ && gone.contains(*turn_)) turn_.reset();
    }
    Result detach(const DomWriter& w, Handle h) {
        std::vector<Id> doomed;
        app_nodes(h, doomed);
        for (auto id : doomed) LOA_CHECK(w.remove(id));
        std::vector<Handle> stack{h};
        std::unordered_set<Id> gone;
        while (!stack.empty()) {
            auto at = stack.back();
            stack.pop_back();
            if (auto it = ids_.find(at); it != ids_.end()) {
                gone.insert(it->second);
                back_.erase(it->second);
                ids_.erase(it);
            }
            if (auto it = tree_.find(at); it != tree_.end()) {
                if (it->second.target.kind == TargetKind::Node) gone.insert(it->second.target.id);
                it->second.target = {};
                stack.insert(stack.end(), it->second.kids.begin(), it->second.kids.end());
            }
        }
        forget(gone);
        LOA_BIND(n, node(h));
        if ((*n)->parent) if (auto p = tree_.find(*(*n)->parent); p != tree_.end()) std::erase(p->second.kids, h);
        return {};
    }
    Result link(Handle h, Handle parent, std::optional<Handle> after) {
        auto it = tree_.find(parent);
        if (it == tree_.end()) return std::unexpected(unknown(parent));
        auto& children = it->second.kids;
        auto anchor = after ? std::ranges::find(children, *after) : children.end();
        children.insert(anchor == children.end() ? children.begin() : anchor + 1, h);
        return {};
    }
    // `["ins", parent, after, node]`, `["rm", h]`, `["set", h, prop, value]` or `["mv", h, parent, after]`.
    Result op(const DomWriter& w, const Json& v) {
        static const Array none;
        const Array& a = v.as_array() ? *v.as_array() : none;
        const auto code = a.empty() ? std::nullopt : kit::jx::sv(a[0], "");
        auto at = [&](std::size_t i) { return handle_of(&a[i]); };
        std::optional<Handle> after;
        if (code == "ins" && a.size() == 4 && at(1) && opt_handle(&a[2], after)) {
            const Handle parent = *at(1);
            LOA_CHECK(node(parent));
            auto spec = Node::decode(a[3], parent);
            if (!spec) return std::unexpected(bad("an inserted node"));
            Handle h{++high_water_};
            tree_.emplace(h, std::move(*spec));
            LOA_CHECK(link(h, parent, after));
            return materialize(w, h, true);
        }
        if (code == "rm" && a.size() == 2 && at(1)) {
            LOA_CHECK(node(*at(1)));
            LOA_CHECK(detach(w, *at(1)));
            std::vector<Handle> stack{*at(1)};
            while (!stack.empty()) {
                auto it = tree_.find(stack.back());
                stack.pop_back();
                if (it == tree_.end()) continue;
                stack.insert(stack.end(), it->second.kids.begin(), it->second.kids.end());
                tree_.erase(it);
            }
            return {};
        }
        if (code == "set" && a.size() == 4 && at(1) && a[2].as_string()) return set_prop(w, *at(1), prop_from_wire(*a[2].as_string()), a[3]);
        if (code != "mv" || a.size() != 4 || !at(1) || !at(2) || !opt_handle(&a[3], after)) return std::unexpected(bad("a patch op"));
        const Handle h = *at(1), parent = *at(2);
        LOA_CHECK(node(h));
        LOA_CHECK(node(parent));
        LOA_CHECK(detach(w, h));
        tree_.at(h).parent = parent;
        LOA_CHECK(link(h, parent, after));
        return materialize(w, h, false);
    }
    Result set_prop(const DomWriter& w, Handle h, std::string prop, Json value) {
        auto it = tree_.find(h);
        if (it == tree_.end()) return std::unexpected(unknown(h));
        if (prop == "order") return {};
        auto& props = it->second.props;
        auto existing = std::ranges::find_if(props, [&](const auto& p) { return p.first == prop; });
        if (existing != props.end()) existing->second = value;
        else props.emplace_back(prop, value);
        return on_set(w, h, prop, value);
    }
    loa::Result<ResolvedRule> rule_of(Handle h) const {
        LOA_BIND(n, node(h));
        if (!(*n)->parent) {
            if (h == ROOT) return ResolvedRule{Rule::Root, {}};
            return std::unexpected(bad("a node without a parent"));
        }
        LOA_BIND(app, app_parent_of(*(*n)->parent));
        LOA_BIND(p, node(*(*n)->parent));
        auto r = rule((*n)->tag, (*p)->tag, app->second);
        if (r.rule == Rule::Root) return ResolvedRule{Rule::Ext, {}};
        if (r.rule == Rule::Element && r.element) {
            const auto parents = spec(kind(*r.element)).parents;
            if (!app->second || std::ranges::find(parents, *app->second) == parents.end()) return ResolvedRule{Rule::Ext, {}};
        }
        return r;
    }

    Result materialize(const DomWriter& w, Handle h, bool live) {
        LOA_BIND(resolved, rule_of(h));
        switch (resolved->rule) {
        case Rule::Root: case Rule::Flatten: {
            set_target(h, {resolved->rule == Rule::Root ? TargetKind::Root : TargetKind::Flat, {}, {}});
            auto props = tree_.at(h).props;
            for (const auto& [prop, value] : props) LOA_CHECK(on_set(w, h, prop, value));
            break;
        }
        case Rule::Assistant: set_target(h, {TargetKind::Assistant, {}, {}}); break;
        case Rule::Element: LOA_CHECK(insert_element(w, h, *resolved->element, live)); break;
        case Rule::Ext: LOA_CHECK(insert_ext(w, h)); break;
        }
        auto children = tree_.at(h).kids;
        for (auto child : children) LOA_CHECK(reconcile(w, child));
        return {};
    }
    Result insert_element(const DomWriter& w, Handle h, Element e, bool live) {
        const auto& node = tree_.at(h);
        LOA_BIND(app, app_parent(h, "an element without a parent"));
        LOA_BIND(bound, bind_pending(w, h, e, app->first));
        if (*bound) {
            set_target(h, {TargetKind::Node, **bound, e});
            return {};
        }
        Attrs attrs = fixed_attrs(e, node.tag);
        if (e == Element::Turn || e == Element::Call) attrs.insert_or_assign(std::string(attr::STARTED), w.now());
        if (e == Element::Block) {
            const auto& assistant = tree_.at(*node.parent);
            for (auto [prop, name] : {std::pair<std::string_view, std::string_view>{"model", attr::MODEL},
                                      {"provider", "x-provider"}, {"route", "x-route"}}) {
                if (auto v = assistant.prop(prop)) if (auto converted = to_value(*v)) attrs.insert_or_assign(std::string(name), *converted);
            }
            if (!live && !seed_.contains({h, "text"})) {
                auto reason = assistant.prop("stop-reason");
                attrs.insert_or_assign(std::string(attr::STATUS), reason && reason->as_string() ? stop_status(*reason->as_string()) : "done");
            }
        }
        std::string text = node.content.value_or("");
        for (const auto& [prop, value] : node.props) {
            auto [name, mapped] = element_write(e, prop, value);
            if (name == TEXT) {
                if (mapped && mapped->as_str()) text = *mapped->as_str();
            } else if (mapped) attrs.insert_or_assign(std::move(name), *mapped);
            if (dest(e, prop) == TEXT) if (auto seeded = seed_.find({h, prop}); seeded != seed_.end()) text = seeded->second;
        }
        attrs.insert_or_assign(std::string(HANDLE_ATTR), handle_value(h));
        if (!validate_insert(app->second, kind(e), attrs)) return insert_ext(w, h);
        auto str_attr = [&](std::string_view name) -> std::optional<std::string> {
            if (auto it = attrs.find(name); it != attrs.end()) if (auto s = it->second.as_str()) return std::string(*s);
            return std::nullopt;
        };
        auto status = str_attr(attr::STATUS);
        auto call_id = str_attr(attr::CALL_ID);
        LOA_BIND(id, w.commit(Draft{app->first, core::op::Insert{app->first, app_index(h), kind(e), std::move(attrs), std::move(text)}}));
        bind(h, *id, app->first);
        set_target(h, {TargetKind::Node, *id, e});
        if (e == Element::Turn) turn_seen(*id);
        else if ((e == Element::Block && status == "streaming") || (e == Element::Call && (status == "pending" || status == "running")))
            open_.insert_or_assign(*id, e == Element::Call);
        if (e == Element::Call && call_id) calls_.insert_or_assign(std::move(*call_id), *id);
        return {};
    }
    loa::Result<std::optional<Id>> bind_pending(const DomWriter& w, Handle h, Element e, Id parent) {
        if (!pending_) return std::optional<Id>{};
        Id id;
        if (e == Element::Turn && parent == ledger_.session) id = pending_->first;
        else if (e == Element::User && pending_->second && parent == pending_->first) {
            id = *pending_->second;
            pending_->second.reset();
        } else return std::optional<Id>{};
        if (back_.contains(id)) return std::optional<Id>{};
        bind(h, id, parent);
        LOA_CHECK(w.set(id, HANDLE_ATTR, handle_value(h)));
        auto props = tree_.at(h).props;
        for (const auto& [prop, value] : props) {
            auto mapped = dest(e, prop);
            if (mapped != TEXT && mapped != attr::BY && mapped != attr::STATUS) LOA_CHECK(write(w, id, e, prop, value));
        }
        return std::optional<Id>{id};
    }
    Result insert_ext(const DomWriter& w, Handle h) {
        const auto& n = tree_.at(h);
        LOA_BIND(app, app_parent(h, "an element without a parent"));
        Attrs attrs{{std::string(attr::HARNESS), "omp2"}, {std::string(attr::TYPE), n.tag.name}, {std::string(HANDLE_ATTR), handle_value(h)}};
        for (const auto& [prop, value] : n.props) if (auto converted = to_value(value)) attrs.insert_or_assign(x(prop), *converted);
        LOA_BIND(id, w.commit(Draft{app->first, core::op::Insert{app->first, app_index(h), ElementKind::Ext, std::move(attrs), n.content.value_or("")}}));
        bind(h, *id, app->first);
        set_target(h, {TargetKind::Node, *id, {}});
        return {};
    }
    Result write(const DomWriter& w, Id id, Element e, std::string_view prop, const Json& v) {
        auto [name, value] = element_write(e, prop, v);
        if (!validate_set(kind(e), name, value ? &*value : nullptr)) {
            name = x(prop);
            value = to_value(v);
        }
        LOA_CHECK(w.commit(Draft{id, core::op::Set{name, value}}));
        if (name != attr::STATUS || !value || !value->as_str()) return {};
        const auto status = *value->as_str();
        const bool terminal = status == "done" || status == "error" || status == "cancelled";
        if (e == Element::Call && terminal) {
            open_.erase(id);
            LOA_CHECK(w.set(id, attr::ENDED, w.now()));
            if (status == "error") if (auto result = result_of(id)) LOA_CHECK(w.set(*result, attr::IS_ERROR, true));
        } else if (e == Element::Call) open_.insert_or_assign(id, true);
        else if ((e == Element::Job || e == Element::Subagent) && terminal) LOA_CHECK(w.set(id, attr::ENDED, w.now()));
        return {};
    }
    std::optional<Id> result_of(Id call) const {
        auto it = back_.find(call);
        if (it == back_.end()) return {};
        for (auto child : kids(it->second.first)) if (auto id = element_id(child, Element::Result)) return id;
        return {};
    }
    Result on_set(const DomWriter& w, Handle h, std::string_view prop, const Json& value) {
        LOA_BIND(n, node(h));
        Id id;
        std::string name;
        switch ((*n)->target.kind) {
        case TargetKind::Unset: return std::unexpected(unknown(h));
        case TargetKind::Root:
            id = ledger_.session;
            name = prop == "name" && (value.is_string() || value.is_null()) ? std::string(attr::TITLE) : x(prop);
            break;
        case TargetKind::Flat: {
            LOA_BIND(app, app_parent(h, "a container without a parent"));
            id = app->first;
            name = x((*n)->tag.name + "-" + std::string(prop));
            break;
        }
        case TargetKind::Assistant: return assistant_set(w, h, prop, value);
        case TargetKind::Node:
            id = (*n)->target.id;
            if ((*n)->target.element) return write(w, id, *(*n)->target.element, prop, value);
            name = x(prop);
            break;
        }
        LOA_CHECK(w.commit(Draft{id, core::op::Set{std::move(name), to_value(value)}}));
        return {};
    }
    Result assistant_set(const DomWriter& w, Handle h, std::string_view prop, const Json& value) {
        if (prop == "text" || prop == "thinking") return {};
        std::vector<Id> blocks;
        for (auto child : kids(h)) if (auto id = element_id(child, Element::Block)) blocks.push_back(*id);
        auto name = prop == "model" ? std::string(attr::MODEL) : x(prop);
        auto status = value.as_string() ? stop_status(*value.as_string()) : "done";
        for (auto id : blocks) {
            if (prop == "stop-reason" && (open_.erase(id) != 0 || status != "done")) LOA_CHECK(w.set(id, attr::STATUS, status));
            LOA_CHECK(w.commit(Draft{id, core::op::Set{name, to_value(value)}}));
        }
        return {};
    }

    Result stream(const DomWriter& w, std::uint32_t sid, std::string_view operation,
                  std::optional<std::pair<Handle, std::string>> bound, std::optional<std::string> text) {
        if (operation == "open") {
            if (!bound) return std::unexpected(bad("stream open without node and prop"));
            LOA_BIND(result, stream_target(bound->first, bound->second, {}));
            streams_.insert_or_assign(sid, std::move(*result));
            return {};
        }
        auto it = streams_.find(sid);
        if (it == streams_.end()) return std::unexpected(::loa::Error(::loa::Errc::protocol, "omp2 used stream " + std::to_string(sid) + ", which isn't open"));
        if (operation == "append") {
            if (!text) return std::unexpected(bad("stream append without text"));
            if (auto* s = std::get_if<TextStream>(&it->second)) LOA_CHECK(w.append(s->id, std::move(*text)));
            else if (auto* s = std::get_if<PropStream>(&it->second)) s->text += *text;
            return {};
        }
        auto stream = std::move(it->second);
        streams_.erase(it);
        if (auto* s = std::get_if<TextStream>(&stream)) {
            if (open_.erase(s->id)) LOA_CHECK(w.set(s->id, attr::STATUS, "done"));
        } else if (auto* s = std::get_if<PropStream>(&stream)) {
            if (tree_.contains(s->handle)) LOA_CHECK(set_prop(w, s->handle, std::move(s->prop), Json(std::move(s->text))));
        }
        return {};
    }
    loa::Result<Stream> stream_target(Handle h, std::string_view prop, std::optional<std::string_view> text) const {
        LOA_BIND(n, node(h));
        const auto& target = (*n)->target;
        if (target.kind == TargetKind::Unset) return std::unexpected(unknown(h));
        if (target.kind != TargetKind::Node) return Stream{IgnoredStream{}};
        if (target.element && dest(*target.element, prop) == TEXT) return Stream{TextStream{target.id}};
        const auto* current = (*n)->prop(prop);
        return Stream{PropStream{h, std::string(prop), std::string(text.value_or(current && current->as_string() ? *current->as_string() : ""))}};
    }
    struct SnapshotStream {
        std::uint32_t sid;
        Handle node;
        std::string prop, text;
    };
    // A `snapshot@1` record's `{high_water, nodes: [{handle, parent, node}…], streams: [{sid, node, prop, text}…]}`.
    Result reset(const DomWriter& w, const Json& data) {
        const auto high_water = data.find("high_water") ? data.find("high_water")->as_u64() : std::nullopt;
        const Json *nodes = data.find("nodes"), *streams = data.find("streams");
        if (!high_water || (nodes && !nodes->as_array()) || (streams && !streams->as_array())) return std::unexpected(bad("a snapshot"));
        std::map<Handle, Node> tree;
        for (const Json& n : kit::jx::items(data, "/nodes")) {
            std::optional<Handle> parent;
            auto h = handle_of(n.find("handle"));
            auto spec = h && opt_handle(n.find("parent"), parent) && n.find("node") ? Node::decode(*n.find("node"), parent) : std::nullopt;
            if (!spec) return std::unexpected(bad("a snapshot node"));
            tree.emplace(*h, std::move(*spec));
        }
        std::vector<SnapshotStream> snapshot_streams;
        for (const Json& st : kit::jx::items(data, "/streams")) {
            auto sid = st.find("sid") ? st.find("sid")->as_u64() : std::nullopt;
            auto h = handle_of(st.find("node"));
            auto prop = kit::jx::opt(st, "/prop"), text = kit::jx::opt(st, "/text");
            if (!sid || *sid > std::numeric_limits<std::uint32_t>::max() || !h || !prop || !text) return std::unexpected(bad("a snapshot stream"));
            snapshot_streams.push_back({static_cast<std::uint32_t>(*sid), *h, prop_from_wire(*prop), std::move(*text)});
        }
        high_water_ = *high_water;
        tree_ = std::move(tree);
        if (!tree_.contains(ROOT)) return std::unexpected(bad("a snapshot without the session root"));
        seed_.clear();
        for (const auto& stream : snapshot_streams) seed_.insert_or_assign({stream.node, stream.prop}, stream.text);
        streams_.clear();
        erase_where(open_, [](const auto& kv) { return !kv.second; });
        std::unordered_set<Id> stale;
        for (auto [h, id] : ids_) if (!tree_.contains(h)) stale.insert(id);
        for (auto id : stale) {
            auto it = back_.find(id);
            if (it == back_.end() || !under(it->second.second, stale)) LOA_CHECK(w.remove(id));
        }
        std::unordered_set<Id> gone;
        for (auto [id, pair] : back_) if (under(id, stale)) gone.insert(id);
        for (auto id : gone) {
            if (auto it = back_.find(id); it != back_.end()) {
                ids_.erase(it->second.first);
                back_.erase(it);
            }
        }
        forget(gone);
        LOA_CHECK(reconcile(w, ROOT));
        for (const auto& s : snapshot_streams) {
            LOA_BIND(t, stream_target(s.node, s.prop, s.text));
            if (auto* text = std::get_if<TextStream>(&*t); text && element_id(s.node, Element::Block)) open_.insert_or_assign(text->id, false);
            streams_.insert_or_assign(s.sid, std::move(*t));
        }
        seed_.clear();
        return {};
    }
    Result reconcile(const DomWriter& w, Handle h) {
        Target target;
        if (auto it = ids_.find(h); it == ids_.end()) {
            if (h != ROOT) return materialize(w, h, false);
            target = {TargetKind::Root, {}, {}};
        } else {
            LOA_BIND(resolved, rule_of(h));
            if (resolved->rule == Rule::Element) target = {TargetKind::Node, it->second, resolved->element};
            else if (resolved->rule == Rule::Assistant) target = {TargetKind::Assistant, {}, {}};
            else target = {TargetKind::Node, it->second, {}};
        }
        set_target(h, target);
        auto props = tree_.at(h).props;
        auto children = tree_.at(h).kids;
        for (const auto& [prop, value] : props) LOA_CHECK(on_set(w, h, prop, value));
        if (target.kind == TargetKind::Node && target.element) {
            auto e = *target.element;
            if (e == Element::Turn) turn_seen(target.id);
            for (const auto& [prop, value] : props) {
                if (dest(e, prop) == TEXT) {
                    if (auto it = seed_.find({h, prop}); it != seed_.end()) LOA_CHECK(w.set_text(target.id, it->second));
                } else if (dest(e, prop) == attr::CALL_ID && value.as_string())
                    calls_.insert_or_assign(*value.as_string(), target.id);
            }
        }
        for (auto child : children) LOA_CHECK(reconcile(w, child));
        return {};
    }

    loa::Result<std::optional<Json>> answer(Id decision, const contracts::Answer& answer, const DomWriter& w) {
        auto it = decisions_.find(decision);
        if (it == decisions_.end()) return std::unexpected(::loa::Error(::loa::Errc::not_found, "unknown decision " + ::loa::core::to_string(decision)));
        Pending pending = std::move(it->second);
        decisions_.erase(it);
        Object reply;
        if (auto* approval = std::get_if<Approval>(&pending)) {
            auto choice = answer.values.empty() ? std::string_view{} : std::string_view(answer.values.front());
            bool approved = choice == core::answer::ALLOW_ONCE || choice == core::answer::ALLOW_SESSION;
            std::string_view scope = choice == core::answer::ALLOW_SESSION && approval->allow_session ? "session" : "once";
            reply = {{"type", "approve"}, {"promptId", std::move(approval->prompt_id)}, {"approved", approved}, {"scope", scope}};
            if (answer.reason) reply.emplace_back("reason", *answer.reason);
        } else {
            auto& select = std::get<Select>(pending);
            std::vector<std::string> values;
            std::optional<std::string> custom;
            for (const auto& v : answer.values) {
                if (std::ranges::find(select.options, v) != select.options.end()) values.push_back(v);
                else if (custom) *custom += '\n' + v;
                else custom = v;
            }
            reply = {{"type", "extension_ui_response"}, {"id", std::move(select.id)}, {"values", Array(values.begin(), values.end())}};
            if (custom) reply.emplace_back("customInput", std::move(*custom));
        }
        LOA_CHECK(w.set(decision, attr::ANSWER, answer.values));
        LOA_CHECK(w.set(decision, attr::BY, answer.by));
        if (answer.reason) LOA_CHECK(w.set(decision, attr::REASON, *answer.reason));
        LOA_CHECK(w.close(decision, DecisionStatus::Answered));
        ledger_.answered(decision);
        if (decisions_.empty() && turn_) LOA_CHECK(w.set(*turn_, attr::STATUS, TurnStatus::Running));
        return std::optional<Json>{Json(std::move(reply))};
    }
};

Omp2Mapper::Omp2Mapper(Id root) : impl_(std::make_unique<Impl>(kit::TurnLedger<std::string>(root))) {}
Omp2Mapper::Omp2Mapper(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Omp2Mapper::Omp2Mapper(Omp2Mapper&&) noexcept = default;
Omp2Mapper& Omp2Mapper::operator=(Omp2Mapper&&) noexcept = default;
Omp2Mapper::~Omp2Mapper() = default;

Omp2Mapper Omp2Mapper::from_dom(const Dom& dom) {
    auto impl = std::make_unique<Impl>(kit::TurnLedger<std::string>::from_dom(dom));
    for (const auto& node : dom.iter()) {
        if (auto handle = node.int_attr(HANDLE_ATTR); handle && *handle >= 0)
            impl->bind(Handle{static_cast<std::uint64_t>(*handle)}, node.id, node.parent);
        if (node.kind == ElementKind::Call) if (auto id = node.str_attr(attr::CALL_ID)) impl->calls_.emplace(*id, node.id);
    }
    if (const auto* root = dom.root()) {
        auto turns = dom.children_of_kind(root->id, ElementKind::Turn);
        if (!turns.empty()) impl->turn_ = turns.back()->id;
    }
    return Omp2Mapper(std::move(impl));
}

loa::Result<NodeId> Omp2Mapper::begin(const DomWriter& w, const contracts::Prompt& prompt) { return impl_->begin(w, prompt); }
loa::Result<> Omp2Mapper::finish(const DomWriter& w, TurnStatus status) { return impl_->finish(w, status); }
loa::Result<> Omp2Mapper::apply(const Json& msg, const DomWriter& w) {
    if (auto kind = kit::jx::sv(msg, "/kind")) return impl_->dom(w, msg, *kind);
    if (auto type = kit::jx::sv(msg, "/type")) return impl_->frame(w, msg, *type);
    return fail(Errc::parse, "data did not match any variant of untagged enum Input");
}
loa::Result<std::optional<Json>> Omp2Mapper::answer(NodeId decision, const contracts::Answer& answer, const DomWriter& w) {
    return impl_->answer(decision, answer, w);
}
const kit::TurnLedger<std::string>& Omp2Mapper::ledger() const { return impl_->ledger_; }
kit::TurnLedger<std::string>& Omp2Mapper::ledger_mut() { return impl_->ledger_; }

} // namespace loa::harness::omp2
