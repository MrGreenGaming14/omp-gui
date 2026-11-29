#include "loa/harness/codex/rollout.hpp"

#include <array>
#include <istream>
#include <limits>
#include <ostream>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "loa/core/writer.hpp"
#include "loa/harness/kit/residual.hpp"
#include "loa/runtime/time.hpp"
#include "../kit/json_util.hpp"

namespace loa::harness::codex::rollout {
namespace {
namespace json = loa::runtime::json;
namespace core = loa::core;
namespace attr = core::attr;
using namespace kit::jx;
using loa::contracts::AdapterError;
using loa::contracts::Result;
using core::ElementKind;
using core::NodeId;
using Attrs = core::Attrs;
constexpr std::string_view harness = "codex", x_line = "x-line", x_codex = "x-codex", x_parts = "x-codex-parts";
constexpr std::string_view x_line_end = "x-line-end", x_codex_end = "x-codex-end", x_implicit = "x-codex-implicit";
constexpr std::string_view x_raw = "x-codex-raw", x_raw_end = "x-codex-raw-end", reasoning_separator = "\n\n";

[[noreturn]] void fail(std::string detail) { throw AdapterError(AdapterError::Format{std::move(detail)}); }
template <typename T> T ok(std::expected<T, core::CommitError> r) {
    if (!r) throw AdapterError(AdapterError::Commit{r.error()});
    return std::move(*r);
}
void ok(std::expected<void, core::CommitError> r) {
    if (!r) throw AdapterError(AdapterError::Commit{r.error()});
}
std::optional<J> take(Obj& obj, std::string_view key) {
    auto it = std::ranges::find_if(obj, [&](const auto& p) { return p.first == key; });
    if (it == obj.end()) return std::nullopt;
    J value = std::move(it->second);
    obj.erase(it);
    return value;
}
std::optional<std::string> take_str(Obj& obj, std::string_view key) {
    if (auto* v = member(obj, key); v && v->as_string()) return *take(obj, key)->as_string();
    return std::nullopt;
}
Obj& payload(Obj& line) {
    auto* item = member(line, "payload");
    if (!item) { set_key(line, "payload", Obj{}); item = member(line, "payload"); }
    if (!item->as_object()) *item = Obj{};
    return *item->as_object();
}
bool is_text_part(const Obj& part) {
    const auto type = str_of(member(part, "type"));
    return type && (*type == "input_text" || *type == "output_text" || *type == "summary_text" || *type == "reasoning_text" || *type == "text");
}
template <typename F> void each_text_part(Obj& obj, std::initializer_list<std::string_view> keys, F&& f) {
    for (auto key : keys) {
        auto* v = member(obj, key);
        if (!v || !v->as_array()) continue;
        for (auto& part : *v->as_array())
            if (auto* p = part.as_object(); p && is_text_part(*p)) f(*p);
    }
}
std::pair<std::string, std::vector<core::Value>> take_parts(Obj& obj, std::initializer_list<std::string_view> keys,
                                                            std::string_view separator) {
    // Owned copies: views into erased values would dangle.
    std::vector<std::string> owned;
    each_text_part(obj, keys, [&](Obj& p) { if (auto text = take_str(p, "text")) owned.push_back(std::move(*text)); });
    std::vector<std::string_view> texts(owned.begin(), owned.end());
    return kit::residual::join_parts(texts, separator);
}
void restore_parts(Obj& obj, std::initializer_list<std::string_view> keys, std::string_view separator,
                   std::string_view text, std::span<const core::Value> lengths) {
    std::vector<Obj*> slots;
    each_text_part(obj, keys, [&](Obj& p) { if (!member(p, "text")) slots.push_back(&p); });
    auto pieces = kit::residual::split_parts(text, separator, lengths);
    if (pieces && pieces->size() != slots.size()) pieces.reset();
    for (std::size_t i = 0; i < slots.size(); ++i)
        set_key(*slots[i], "text", pieces ? J((*pieces)[i]) : J(i == 0 ? text : std::string_view{}));
}
std::span<const core::Value> lengths_of(const core::Node& n) {
    auto* lengths = n.attr(x_parts);
    auto list = lengths ? lengths->as_list() : std::nullopt;
    return list.value_or(std::span<const core::Value>{});
}

struct Line {
    std::int64_t at;
    Obj payload;
    Obj rest;
    std::string residual() && { set_key(rest, "payload", std::move(payload)); return canonical(J(std::move(rest))); }
};
enum class CallLine { Function, Custom, LocalShell };
struct Turn {
    NodeId node;
    std::optional<std::string> id;
    bool implicit = false, replied = false;
    std::vector<NodeId> open_calls;
};

class Importer {
  public:
    Importer(core::PatchSink& sink, std::string_view node) : sink_(sink), node_(node) {}
    void finish() {
        if (!session_) fail("the rollout has no session_meta line");
        close_turn(core::TurnStatus::Cancelled);
    }
    void line(std::size_t index, std::string_view raw) {
        raw_ = std::string(raw);
        const std::string where = "line " + std::to_string(index + 1) + ": ";
        auto parsed = json::parse(raw);
        if (!parsed) fail(where + parsed.error().message());
        auto* root = parsed->as_object();
        if (!root) fail(where + "not a JSON object");
        Obj rest = std::move(*root);
        if (auto stamp = str_of(member(rest, "timestamp")))
            if (auto ts = loa::runtime::time::parse_iso_ms(*stamp)) ts_ = *ts;
        const std::string kind(str_of(member(rest, "type")).value_or(""));
        std::optional<std::string> sub;
        if (auto type = str_at(member(rest, "payload"), "type")) sub = std::string(*type);
        const auto at = static_cast<std::int64_t>(
            std::min<std::size_t>(index, static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())));
        if (!session_) return session_meta(where, at, kind, std::move(rest));
        if (kind == "turn_context") turn_context(member(rest, "payload"));
        else if (auto data = take(rest, "payload"); data && data->as_object() &&
                 kept(kind, sub, Line{at, std::move(*data->as_object()), std::move(rest)}))
            return;
        ok(w().insert(turn_ ? turn_->node : *session_, ElementKind::Ext,
                      {{std::string(attr::HARNESS), std::string(harness)},
                       {std::string(attr::TYPE), sub ? kind + ":" + *sub : kind}, {std::string(x_line), at}},
                      std::string(raw)));
    }

  private:
    core::DomWriter w() { return core::DomWriter(sink_).at(ts_); }
    NodeId put(NodeId parent, ElementKind kind, Attrs attrs, std::string text, Line line) {
        attrs.emplace(x_line, line.at);
        attrs.emplace(x_raw, raw_);
        attrs.emplace(x_codex, std::move(line).residual());
        return ok(w().insert(parent, kind, std::move(attrs), std::move(text)));
    }
    void session_meta(const std::string& where, std::int64_t at, const std::string& kind, Obj rest) {
        if (kind != "session_meta") fail(where + "the rollout doesn't start with session_meta");
        auto data = take(rest, "payload");
        if (!data || !data->as_object()) fail(where + "session_meta without payload");
        Obj p = std::move(*data->as_object());
        auto created = str_of(member(p, "timestamp"));
        const auto created_ms = created ? loa::runtime::time::parse_iso_ms(*created).value_or(ts_) : ts_;
        auto id = take_str(p, "id");
        if (!id) fail(where + "session_meta without id");
        auto cwd = take_str(p, "cwd");
        Attrs attrs{{std::string(attr::ID), *id}, {std::string(attr::HARNESS), std::string(harness)},
                    {std::string(attr::NODE), std::string(node_)}, {std::string(attr::CREATED), created_ms},
                    {std::string(attr::SCHEMA), core::SCHEMA_VERSION}, {std::string(attr::NATIVE_ID), *id}};
        if (cwd) attrs.emplace(attr::CWD, std::move(*cwd));
        session_ = put(NodeId::DOCUMENT, ElementKind::Session, std::move(attrs), {}, {at, std::move(p), std::move(rest)});
    }
    bool kept(const std::string& kind, const std::optional<std::string>& sub, Line l) {
        if (kind == "response_item") {
            if (sub == "message" || sub == "reasoning") return message(std::move(l), sub == "reasoning");
            if (sub == "function_call") return call(std::move(l), CallLine::Function);
            if (sub == "custom_tool_call") return call(std::move(l), CallLine::Custom);
            if (sub == "local_shell_call") return call(std::move(l), CallLine::LocalShell);
            if (sub == "function_call_output" || sub == "custom_tool_call_output") return output(std::move(l));
        } else if (kind == "compacted") {
            return compacted(std::move(l));
        } else if (kind == "event_msg") {
            if (sub == "task_started" || sub == "turn_started") return task_started(std::move(l));
            if (sub == "turn_aborted") return task_end(std::move(l), core::TurnStatus::Cancelled);
            if (sub == "task_complete" || sub == "turn_complete") {
                const bool failed = str_at(member(l.rest, "x-loa"), "status") == "error";
                return task_end(std::move(l), failed ? core::TurnStatus::Error : core::TurnStatus::Done);
            }
            if (sub == "token_count") return token_count(std::move(l));
        }
        return false;
    }
    void close_turn(core::TurnStatus status) {
        if (!turn_) return;
        auto turn = std::move(*turn_);
        turn_.reset();
        for (auto id : turn.open_calls) ok(w().set(id, attr::STATUS, core::CallStatus::Cancelled));
        ok(w().set(turn.node, attr::STATUS, turn.implicit ? core::TurnStatus::Done : status));
    }
    NodeId turn_for(bool prompt, bool replied) {
        if (!turn_ || (prompt && turn_->implicit && turn_->replied)) {
            close_turn(core::TurnStatus::Done);
            auto id = ok(w().insert(*session_, ElementKind::Turn,
                                    {{std::string(attr::STATUS), core::TurnStatus::Running},
                                     {std::string(attr::STARTED), ts_}, {std::string(x_implicit), true}}));
            turns_.push_back(id);
            turn_ = Turn{id, {}, true, false, {}};
        }
        turn_->replied |= replied;
        return turn_->node;
    }
    bool message(Line l, bool thinking) {
        bool injected = false;
        if (auto* content = member(l.payload, "content"); content && content->as_array()) {
            bool any = false, all = true;
            constexpr std::array<std::string_view, 5> prefixes{"<environment_context>", "<user_instructions>", "# AGENTS.md instructions",
                                                               "<permissions instructions>", "<turn_aborted>"};
            for (const auto& part : *content->as_array()) if (auto text = str_at(&part, "text")) {
                any = true;
                all &= std::ranges::any_of(prefixes, [&](auto prefix) { return text->starts_with(prefix); });
            }
            injected = any && all;
        }
        auto [text, lengths] = thinking ? take_parts(l.payload, {"summary", "content"}, reasoning_separator)
                                        : take_parts(l.payload, {"content"}, "");
        const auto role_name = str_of(member(l.payload, "role"));
        auto role = core::Role::System;
        if (thinking || role_name == "assistant") role = core::Role::Assistant;
        else if (role_name == "user" && !injected) role = core::Role::User;
        auto id = take_str(l.payload, "id");
        const auto parent = turn_for(role == core::Role::User, role == core::Role::Assistant);
        Attrs attrs{{std::string(attr::ROLE), role}, {std::string(attr::STATUS), core::MessageStatus::Done},
                    {std::string(x_parts), core::Value(std::move(lengths))}};
        if (thinking) attrs.emplace(attr::KIND, core::MessageKind::Thinking);
        if (id) attrs.emplace(attr::ID, std::move(*id));
        put(parent, ElementKind::Message, std::move(attrs), std::move(text), std::move(l));
        return true;
    }
    bool call(Line l, CallLine kind) {
        std::string tool = "local_shell";
        std::optional<std::string> input, title;
        if (kind == CallLine::LocalShell) {
            if (auto action = take(l.payload, "action")) {
                if (const auto* commands = action->find("command"); commands && commands->as_array()) {
                    std::string joined;
                    for (const auto& command : *commands->as_array()) if (auto part = str_of(&command)) {
                        if (!joined.empty()) joined += ' ';
                        joined += *part;
                    }
                    title = std::move(joined);
                }
                input = canonical(std::move(*action));
            }
        } else {
            auto name = take_str(l.payload, "name");
            if (!name) return false;
            tool = std::move(*name);
            input = take_str(l.payload, kind == CallLine::Function ? "arguments" : "input");
        }
        auto call_id = take_str(l.payload, "call_id");
        auto key = call_id ? call_id : std::optional<std::string>(str_of(member(l.payload, "id")).value_or(""));
        if (key && key->empty()) key.reset();
        const auto parent = turn_for(false, true);
        Attrs attrs{{std::string(attr::TOOL), std::move(tool)}, {std::string(attr::STATUS), core::CallStatus::Running}};
        if (call_id) attrs.emplace(attr::CALL_ID, std::move(*call_id));
        if (title) attrs.emplace("title", std::move(*title));
        const auto node = put(parent, ElementKind::Call, std::move(attrs), {}, std::move(l));
        if (input) {
            Attrs args;
            if (kind == CallLine::Custom) args.emplace(attr::FORMAT, "text");
            ok(w().insert(node, ElementKind::Input, std::move(args), std::move(*input)));
        }
        if (key) calls_.insert_or_assign(std::move(*key), node);
        turn_->open_calls.push_back(node);
        return true;
    }
    bool output(Line l) {
        auto call_id = str_of(member(l.payload, "call_id"));
        if (!call_id) return false;
        const auto found = calls_.find(std::string(*call_id));
        if (found == calls_.end()) return false;
        const auto call = found->second;
        take(l.payload, "call_id");
        Attrs attrs;
        std::string text;
        if (auto* out = member(l.payload, "output")) {
            if (out->as_string()) text = *take_str(l.payload, "output");
            else if (out->as_array()) {
                auto parts = take_parts(l.payload, {"output"}, "");
                text = std::move(parts.first);
                attrs.emplace(x_parts, core::Value(std::move(parts.second)));
            } else text = canonical(*out);
        }
        const auto* extension = member(l.rest, "x-loa");
        const auto* is_error = extension ? extension->find("is_error") : nullptr;
        const bool failed = is_error && is_error->as_bool() && *is_error->as_bool();
        if (failed) attrs.emplace(attr::IS_ERROR, true);
        put(call, ElementKind::Result, std::move(attrs), std::move(text), std::move(l));
        ok(w().close(call, failed ? core::CallStatus::Error : core::CallStatus::Done));
        if (turn_) std::erase(turn_->open_calls, call);
        return true;
    }
    bool compacted(Line l) {
        auto summary = take_str(l.payload, "message").value_or("");
        core::Value::List covers;
        for (auto i = covered_; i < turns_.size(); ++i) covers.emplace_back(turns_[i]);
        covered_ = turns_.size();
        put(*session_, ElementKind::Compaction,
            {{std::string(attr::COVERS), core::Value(std::move(covers))}, {std::string(attr::CREATED), ts_}},
            std::move(summary), std::move(l));
        return true;
    }
    void turn_context(const J* p) {
        if (!p) return;
        for (auto [field, name, key] : {std::tuple{&model_, attr::MODEL, "model"}, std::tuple{&effort_, attr::EFFORT, "effort"}}) {
            if (auto value = str_at(p, key); value && field->value_or("") != *value) {
                *field = *value;
                ok(w().set(*session_, name, std::string(*value)));
            }
        }
        if (auto value = str_at(p->find("collaboration_mode"), "mode")) {
            auto mode = *value == "plan" ? core::SessionMode::Plan : core::SessionMode::Normal;
            if (!mode_ || *mode_ != mode) {
                mode_ = mode;
                ok(w().set(*session_, attr::MODE, mode));
            }
        }
    }
    bool task_started(Line l) {
        auto id = take_str(l.payload, "turn_id");
        close_turn(core::TurnStatus::Cancelled);
        Attrs attrs{{std::string(attr::STATUS), core::TurnStatus::Running}, {std::string(attr::STARTED), ts_}};
        if (id) attrs.emplace(attr::ID, *id);
        const auto node = put(*session_, ElementKind::Turn, std::move(attrs), {}, std::move(l));
        turns_.push_back(node);
        turn_ = Turn{node, std::move(id), false, false, {}};
        return true;
    }
    bool task_end(Line l, core::TurnStatus status) {
        if (!turn_) return false;
        if (auto actual = str_of(member(l.payload, "turn_id")); turn_->id && actual) {
            if (*turn_->id != *actual) return false;
            take(l.payload, "turn_id");
        }
        const auto at = l.at;
        ok(w().set(turn_->node, x_raw_end, raw_));
        ok(w().set(turn_->node, x_codex_end, std::move(l).residual()));
        ok(w().set(turn_->node, x_line_end, at));
        ok(w().set(turn_->node, attr::ENDED, ts_));
        close_turn(status);
        return true;
    }
    bool token_count(Line l) {
        const auto* info = member(l.payload, "info");
        const auto* usage = info ? info->find("last_token_usage") : nullptr;
        if (!usage || !turn_) return false;
        Attrs attrs;
        for (auto [field, name] : {std::pair{"input_tokens", attr::INPUT_TOKENS}, {"output_tokens", attr::OUTPUT_TOKENS},
                                   {"cached_input_tokens", attr::CACHE_READ_TOKENS}, {"cache_write_input_tokens", attr::CACHE_WRITE_TOKENS}}) {
            if (auto* count = usage->find(field)) if (auto n = count->as_i64()) attrs.emplace(name, *n);
        }
        put(turn_->node, ElementKind::Usage, std::move(attrs), {}, std::move(l));
        return true;
    }

    core::PatchSink& sink_;
    std::string node_;
    std::int64_t ts_ = 0;
    std::optional<NodeId> session_;
    std::optional<Turn> turn_;
    std::unordered_map<std::string, NodeId> calls_;
    std::vector<NodeId> turns_;
    std::size_t covered_ = 0;
    std::optional<std::string> model_, effort_;
    std::string raw_;
    std::optional<core::SessionMode> mode_;
};

class Exporter {
  public:
    explicit Exporter(const core::Dom& dom) : dom_(dom) {}
    void run(std::ostream& out) {
        const auto* root = dom_.root();
        if (!root) fail("the DOM is empty");
        if (root->kind != ElementKind::Session) fail("the DOM root isn't a <session>");
        ts_ = root->int_attr(attr::CREATED).value_or(0);
        node(*root);
        std::ranges::stable_sort(lines_, {}, [](const auto& line) { return line.first; });
        for (const auto& [_, line] : lines_) out << line << '\n';
        if (!out) throw AdapterError::io("writing Codex rollout failed");
    }

  private:
    std::optional<Obj> residual(const core::Node& node, std::string_view name) const {
        auto source = node.str_attr(name);
        if (!source) return std::nullopt;
        auto parsed = json::parse(*source);
        if (!parsed || !parsed->as_object())
            fail("node " + core::to_string(node.id) + " has a malformed " + std::string(name));
        return std::move(*parsed->as_object());
    }
    Obj new_line(std::string_view kind, J p) const {
        return {{"timestamp", loa::runtime::time::format_iso_ms(ts_)}, {"type", std::string(kind)}, {"payload", std::move(p)}};
    }
    void push(std::optional<std::int64_t> at, std::string line) {
        key_ = std::max(key_, at.value_or(key_));
        lines_.emplace_back(at.value_or(key_), std::move(line));
    }
    void push_node(const core::Node& node, std::optional<std::int64_t> at, Obj line, std::string_view raw_name = x_raw) {
        if (auto raw = node.str_attr(raw_name)) {
            auto original = json::parse(*raw);
            if (original && canonical(*original) == canonical(J(line))) return push(at, std::string(*raw));
        }
        push(at, canonical(J(std::move(line))));
    }
    void stamp(const core::Node& n, std::string_view field) { if (auto ts = n.int_attr(field)) ts_ = *ts; }
    void node(const core::Node& n) {
        const auto at = n.int_attr(x_line);
        switch (n.kind) {
        case ElementKind::Session: {
            const auto id = n.str_attr(attr::NATIVE_ID).value_or(n.str_attr(attr::ID).value_or(""));
            Obj line = residual(n, x_codex).value_or(new_line("session_meta",
                Obj{{"session_id", id}, {"timestamp", loa::runtime::time::format_iso_ms(ts_)}, {"cwd", ""},
                    {"originator", "loa"}, {"cli_version", "0.5.0"}, {"source", "cli"}, {"model_provider", nullptr}}));
            set_key(payload(line), "id", id);
            if (auto cwd = n.str_attr(attr::CWD)) set_key(payload(line), "cwd", *cwd);
            push_node(n, at, std::move(line));
            for (auto* child : dom_.children(n.id)) node(*child);
            return;
        }
        case ElementKind::Turn: return turn(n);
        case ElementKind::Message: return message(n);
        case ElementKind::Call: return call(n);
        case ElementKind::Compaction: {
            stamp(n, attr::CREATED);
            auto line = residual(n, x_codex).value_or(new_line("compacted", Obj{}));
            set_key(payload(line), "message", n.text);
            return push_node(n, at, std::move(line));
        }
        case ElementKind::Usage: return usage(n);
        case ElementKind::Ext:
            if (at && n.str_attr(attr::HARNESS) == harness) push(at, n.text);
            return;
        default: return;
        }
    }
    void turn(const core::Node& n) {
        stamp(n, attr::STARTED);
        const auto id = n.str_attr(attr::ID);
        const auto turn_id = id ? std::string(*id) : "loa-turn-" + std::to_string(n.id.value);
        const bool implicit = n.bool_attr(x_implicit) == true;
        if (!implicit) {
            auto line = residual(n, x_codex).value_or(new_line("event_msg",
                Obj{{"type", "task_started"}, {"turn_id", turn_id}, {"model_context_window", nullptr}}));
            if (id) set_key(payload(line), "turn_id", *id);
            push_node(n, n.int_attr(x_line), std::move(line));
        }
        for (auto* child : dom_.children(n.id)) node(*child);
        stamp(n, attr::ENDED);
        std::optional<Obj> end = residual(n, x_codex_end);
        const auto status = n.str_attr(attr::STATUS);
        if (end) {
            if (id && !member(payload(*end), "turn_id")) set_key(payload(*end), "turn_id", *id);
        } else if (!implicit) {
            if (status == "done" || status == "error")
                end = new_line("event_msg", Obj{{"type", "task_complete"}, {"turn_id", turn_id}, {"last_agent_message", nullptr}});
            else if (status == "cancelled")
                end = new_line("event_msg", Obj{{"type", "turn_aborted"}, {"turn_id", turn_id}, {"reason", "interrupted"}});
        }
        if (!end) return;
        if (status == "error") set_key(*end, "x-loa", Obj{{"status", "error"}});
        push_node(n, n.int_attr(x_line_end), std::move(*end), x_raw_end);
    }
    void message(const core::Node& n) {
        const bool thinking = n.str_attr(attr::KIND) == "thinking";
        Obj line;
        if (auto imported = residual(n, x_codex)) {
            line = std::move(*imported);
            restore_parts(payload(line), {"summary", "content"}, thinking ? reasoning_separator : "", n.text, lengths_of(n));
        } else if (thinking) {
            json::Array summary;
            if (!n.text.empty()) summary.emplace_back(Obj{{"type", "summary_text"}, {"text", n.text}});
            line = new_line("response_item", Obj{{"type", "reasoning"}, {"summary", std::move(summary)},
                                                 {"content", nullptr}, {"encrypted_content", nullptr}});
        } else {
            const auto role = n.str_attr(attr::ROLE);
            const auto user = role == "user", assistant = role == "assistant";
            line = new_line("response_item", Obj{{"type", "message"},
                {"role", assistant ? "assistant" : user ? "user" : "developer"},
                {"content", json::Array{Obj{{"type", assistant ? "output_text" : "input_text"}, {"text", n.text}}}}});
        }
        if (auto id = n.str_attr(attr::ID)) set_key(payload(line), "id", *id);
        push_node(n, n.int_attr(x_line), std::move(line));
    }
    static std::string call_id(const core::Node& n) {
        if (auto id = n.str_attr(attr::CALL_ID)) return std::string(*id);
        return "call_loa_" + std::to_string(n.id.value);
    }
    void call(const core::Node& n) {
        stamp(n, attr::STARTED);
        const auto tool = n.str_attr(attr::TOOL).value_or("");
        auto inputs = dom_.children_of_kind(n.id, ElementKind::Input);
        const auto* input = inputs.empty() ? nullptr : inputs.front();
        auto imported = residual(n, x_codex);
        CallLine kind = CallLine::Function;
        if (imported) {
            const auto type = str_at(member(*imported, "payload"), "type");
            if (type == "custom_tool_call") kind = CallLine::Custom;
            else if (type == "local_shell_call") kind = CallLine::LocalShell;
        } else if (input && input->str_attr(attr::FORMAT) == "text") kind = CallLine::Custom;
        else if (tool == "local_shell" && input) {
            auto parsed = json::parse(input->text);
            if (parsed && parsed->as_object()) kind = CallLine::LocalShell;
        }
        const bool live = !imported;
        const auto type = kind == CallLine::Custom ? "custom_tool_call" : kind == CallLine::LocalShell ? "local_shell_call" : "function_call";
        const auto field = kind == CallLine::Custom ? "input" : kind == CallLine::LocalShell ? "action" : "arguments";
        Obj line = std::move(imported).value_or(new_line("response_item", Obj{{"type", type}}));
        auto& p = payload(line);
        if (live || n.attr(attr::CALL_ID)) set_key(p, "call_id", call_id(n));
        if (kind != CallLine::LocalShell) set_key(p, "name", tool);
        if (input && kind == CallLine::LocalShell) {
            auto parsed = json::parse(input->text);
            set_key(p, field, parsed ? std::move(*parsed) : J(input->text));
        } else if (input) set_key(p, field, input->text);
        else if (live && kind == CallLine::Function) set_key(p, field, "{}");
        if (live && kind != CallLine::Function) set_key(p, "status", "completed");
        push_node(n, n.int_attr(x_line), std::move(line));
        stamp(n, attr::ENDED);
        for (auto* result : dom_.children_of_kind(n.id, ElementKind::Result)) result_line(*result, n, kind);
    }
    void result_line(const core::Node& n, const core::Node& call, CallLine kind) {
        Obj line = residual(n, x_codex).value_or(new_line("response_item",
            Obj{{"type", kind == CallLine::Custom ? "custom_tool_call_output" : "function_call_output"}}));
        auto& p = payload(line);
        set_key(p, "call_id", call_id(call));
        auto* output = member(p, "output");
        if (n.attr(x_parts) && n.attr(x_parts)->as_list() && output && output->as_array())
            restore_parts(p, {"output"}, "", n.text, lengths_of(n));
        else if (!output) set_key(p, "output", n.text);
        if (n.bool_attr(attr::IS_ERROR) == true) {
            if (!member(line, "x-loa")) set_key(line, "x-loa", Obj{});
            if (auto* fields = member(line, "x-loa")->as_object()) set_key(*fields, "is_error", true);
        }
        push_node(n, n.int_attr(x_line), std::move(line));
    }
    void usage(const core::Node& n) {
        if (auto imported = residual(n, x_codex)) return push_node(n, n.int_attr(x_line), std::move(*imported));
        const auto* parent = dom_.get(n.parent);
        if (!parent || parent->kind != ElementKind::Turn) return;
        auto count = [&](std::string_view name) { return n.int_attr(name).value_or(0); };
        const auto input = count(attr::INPUT_TOKENS), output = count(attr::OUTPUT_TOKENS);
        Obj tokens{{"input_tokens", input}, {"cached_input_tokens", count(attr::CACHE_READ_TOKENS)},
                   {"output_tokens", output}, {"reasoning_output_tokens", 0}, {"total_tokens", input + output}};
        if (auto write = n.int_attr(attr::CACHE_WRITE_TOKENS)) set_key(tokens, "cache_write_input_tokens", *write);
        push(n.int_attr(x_line), canonical(J(new_line("event_msg", Obj{{"type", "token_count"},
            {"info", Obj{{"total_token_usage", tokens}, {"last_token_usage", std::move(tokens)}, {"model_context_window", nullptr}}},
            {"rate_limits", nullptr}}))));
    }

    const core::Dom& dom_;
    std::vector<std::pair<std::int64_t, std::string>> lines_;
    std::int64_t key_ = -1, ts_ = 0;
};

template <typename F> Result<> guarded(F&& f) {
    try {
        f();
        return {};
    } catch (const AdapterError& e) { return std::unexpected(e); }
}

} // namespace

Result<> import(std::istream& input, core::PatchSink& sink, std::string_view node) {
    return guarded([&] {
        Importer importer(sink, node);
        std::string line;
        for (std::size_t index = 0; std::getline(input, line); ++index)
            if (line.find_first_not_of(" \t\r\n") != std::string::npos) importer.line(index, line);
        if (input.bad()) throw AdapterError::io("reading Codex rollout failed");
        importer.finish();
    });
}

Result<> export_(const core::Dom& dom, std::ostream& output) { return guarded([&] { Exporter(dom).run(output); }); }

} // namespace loa::harness::codex::rollout
