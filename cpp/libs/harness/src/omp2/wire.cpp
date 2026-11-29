#include "loa/harness/omp2/wire.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <limits>

namespace loa::harness::omp2::wire {
namespace {

using loa::runtime::json::Array;
using loa::runtime::json::Object;

constexpr std::array<std::string_view, 26> KNOWN_TAGS{
    "session", "meta", "body", "queues", "todo", "item", "jobs", "job", "directors", "director", "con", "var", "compaction",
    "turn", "user", "assistant", "developer", "notice", "steering", "prompts", "prompt", "subagent", "input", "result", "diag", "usage",
};

// DOM records and frames decode serde-style, but `decode_input` reports one fixed error, so
// failures carry no detail.
bool get(const Json& v, std::string& out) {
    const auto* s = v.as_string();
    if (s) out = *s;
    return s;
}
bool get(const Json& v, bool& out) {
    const auto* b = v.as_bool();
    if (b) out = *b;
    return b;
}
bool get(const Json& v, std::uint64_t& out) {
    auto u = v.as_u64();
    if (u) out = *u;
    return u.has_value();
}
bool get(const Json& v, std::int64_t& out) {
    auto i = v.as_i64();
    if (i) out = *i;
    return i.has_value();
}
bool get(const Json& v, std::uint32_t& out) {
    std::uint64_t u = 0;
    if (!get(v, u) || u > std::numeric_limits<std::uint32_t>::max()) return false;
    out = static_cast<std::uint32_t>(u);
    return true;
}
bool get(const Json& v, Handle& out) { return get(v, out.value); }
bool get(const Json& v, Json& out) {
    out = v;
    return true;
}
bool get(const Json& v, std::pair<std::string, Json>& out);
bool get(const Json& v, NodeSpec& out);
bool get(const Json& v, SnapshotNode& out);
bool get(const Json& v, SnapshotStream& out);
bool get(const Json& v, Op& out);

template <typename T> bool get(const Json& v, std::vector<T>& out);
template <typename T> bool get(const Json& v, std::optional<T>& out) {
    if (v.is_null()) return out.reset(), true;
    return get(v, out.emplace());
}
template <typename T> bool get(const Json& v, std::vector<T>& out) {
    const Array* a = v.as_array();
    if (!a) return false;
    for (const Json& item : *a)
        if (!get(item, out.emplace_back())) return false;
    return true;
}
template <typename T> constexpr bool is_optional = false;
template <typename T> constexpr bool is_optional<std::optional<T>> = true;

// A missing key is an error unless the field is optional or `defaulted`.
template <typename T> bool field(const Json& obj, std::string_view key, T& out, bool defaulted = false) {
    const Json* v = obj.find(key);
    if (!v) return defaulted || is_optional<T>;
    return get(*v, out);
}

bool get(const Json& v, std::pair<std::string, Json>& out) {
    const Array* kv = v.as_array();
    if (!kv || kv->size() != 2 || !get((*kv)[0], out.first)) return false;
    out.first = prop_from_wire(out.first);
    out.second = (*kv)[1];
    return true;
}
bool get(const Json& v, NodeSpec& out) {
    std::string tag;
    if (!v.is_object() || !field(v, "tag", tag)) return false;
    out.tag = Tag::from_wire(tag);
    return field(v, "props", out.props, true) && field(v, "kids", out.kids, true) && field(v, "content", out.content);
}
bool get(const Json& v, SnapshotNode& out) {
    return v.is_object() && field(v, "handle", out.handle) && field(v, "parent", out.parent) && field(v, "node", out.node);
}
bool get(const Json& v, SnapshotStream& out) {
    if (!v.is_object() || !field(v, "sid", out.sid) || !field(v, "node", out.node) || !field(v, "prop", out.prop) ||
        !field(v, "text", out.text)) return false;
    out.prop = prop_from_wire(out.prop);
    return true;
}
bool get(const Json& v, Snapshot& out) {
    return v.is_object() && field(v, "high_water", out.high_water) && field(v, "nodes", out.nodes, true) &&
           field(v, "streams", out.streams, true);
}
bool get(const Json& v, Op& out) {
    const Array* arr = v.as_array();
    if (!arr || arr->empty() || !(*arr)[0].as_string()) return false;
    const auto& a = *arr;
    const auto& code = *a[0].as_string();
    if (code == "ins" && a.size() == 4) {
        op::Ins o;
        if (!get(a[1], o.parent) || !get(a[2], o.after) || !get(a[3], o.node)) return false;
        out = std::move(o);
    } else if (code == "rm" && a.size() == 2) {
        op::Rm o;
        if (!get(a[1], o.node)) return false;
        out = o;
    } else if (code == "set" && a.size() == 4) {
        op::Set o;
        if (!get(a[1], o.node) || !get(a[2], o.prop)) return false;
        o.prop = prop_from_wire(o.prop);
        o.value = a[3];
        out = std::move(o);
    } else if (code == "mv" && a.size() == 4) {
        op::Mv o;
        if (!get(a[1], o.node) || !get(a[2], o.parent) || !get(a[3], o.after)) return false;
        out = o;
    } else return false;
    return true;
}

std::optional<DomEvent> decode_dom(const Json& msg) {
    const Json* kind = msg.find("kind");
    if (!msg.is_object() || !kind || !kind->as_string()) return {};
    const auto& k = *kind->as_string();
    if (k == "patch@1") {
        dom_event::Patch out;
        if (const Json* data = msg.find("data"); data && data->is_object() && field(*data, "ops", out.data.ops)) return out;
    } else if (k == "stream@1") {
        dom_event::Stream out;
        std::string op;
        constexpr std::array<std::string_view, 3> ops{"open", "append", "close"};
        if (!field(msg, "sid", out.sid) || !field(msg, "op", op) || !field(msg, "node", out.node) ||
            !field(msg, "prop", out.prop) || !field(msg, "text", out.text)) return {};
        auto it = std::ranges::find(ops, op);
        if (it == ops.end()) return {};
        out.op = static_cast<StreamOp>(it - ops.begin());
        if (out.prop) out.prop = prop_from_wire(*out.prop);
        return out;
    } else if (k == "snapshot@1") {
        dom_event::Snapshot out;
        if (const Json* data = msg.find("data"); data && get(*data, out.data)) return out;
    }
    return {};
}

std::optional<Frame> decode_frame(const Json& msg) {
    const Json* type = msg.find("type");
    if (!msg.is_object() || !type || !type->as_string()) return {};
    const auto& t = *type->as_string();
    if (t == "agent_end") {
        frame::AgentEnd out;
        if (field(msg, "cancelled", out.cancelled, true) && field(msg, "error", out.error)) return out;
        return {};
    }
    if (t == "tool_approval_request") {
        frame::ToolApprovalRequest out;
        if (field(msg, "promptId", out.prompt_id) && field(msg, "toolCallId", out.tool_call_id) && field(msg, "title", out.title) &&
            field(msg, "body", out.body) && field(msg, "scopes", out.scopes) && field(msg, "timeoutMs", out.timeout_ms))
            return out;
        return {};
    }
    if (t == "extension_ui_request") {
        frame::ExtensionUiRequest out;
        if (field(msg, "id", out.id) && field(msg, "method", out.method) && field(msg, "title", out.title) &&
            field(msg, "options", out.options, true) && field(msg, "multi", out.multi, true))
            return out;
        return {};
    }
    return frame::Other{};
}

// serde's `invalid type` error for `v`.
std::string invalid(const Json& v, std::string_view expected) {
    std::string got = "map";
    if (v.is_null()) got = "null";
    else if (const bool* b = v.as_bool()) got = std::format("boolean `{}`", *b);
    else if (auto i = v.as_i64(); i && *i < 0) got = std::format("integer `{}`", *i);
    else if (auto u = v.as_u64()) got = std::format("integer `{}`", *u);
    else if (v.is_number()) got = std::format("floating point `{}`", *v.as_f64());
    else if (const std::string* s = v.as_string()) got = std::format("string \"{}\"", *s);
    else if (v.is_array()) got = "sequence";
    return std::format("invalid type: {}, expected {}", got, expected);
}

} // namespace

Tag Tag::from_wire(std::string_view wire) {
    if (wire.starts_with("tool:")) return Tag{std::string(wire.substr(5)), true};
    return Tag{std::string(wire), std::ranges::find(KNOWN_TAGS, wire) == KNOWN_TAGS.end()};
}

std::string prop_from_wire(std::string_view wire) {
    return std::string(wire.starts_with("custom:") ? wire.substr(7) : wire);
}

std::expected<Input, std::string> decode_input(const Json& msg) {
    if (auto dom = decode_dom(msg)) return Input{std::move(*dom)};
    if (auto fr = decode_frame(msg)) return Input{std::move(*fr)};
    return std::unexpected(std::string("data did not match any variant of untagged enum Input"));
}

Json to_json(const Reply& value) {
    if (const auto* r = std::get_if<reply::Approve>(&value)) {
        Object out{{"type", "approve"}, {"promptId", r->prompt_id}, {"approved", r->approved}, {"scope", std::string(r->scope)}};
        if (r->reason) out.emplace_back("reason", *r->reason);
        return out;
    }
    const auto& r = std::get<reply::ExtensionUiResponse>(value);
    Array values(r.values.begin(), r.values.end());
    Object out{{"type", "extension_ui_response"}, {"id", r.id}, {"values", std::move(values)}};
    if (r.custom_input) out.emplace_back("customInput", *r.custom_input);
    return out;
}

std::expected<std::vector<ModelEntry>, std::string> decode_models(const Json& models) {
    const Array* arr = models.as_array();
    if (!arr) return std::unexpected(invalid(models, "a sequence"));
    std::vector<ModelEntry> out;
    for (const Json& m : *arr) {
        if (!m.is_object()) return std::unexpected(invalid(m, "struct ModelEntry"));
        if (!m.find("id")) return std::unexpected(std::string("missing field `id`"));
        auto& entry = out.emplace_back();
        for (auto [key, slot] : {std::pair{"id", &entry.id}, std::pair{"name", &entry.name}, std::pair{"provider", &entry.provider}})
            if (const Json* v = m.find(key); v && !get(*v, *slot)) return std::unexpected(invalid(*v, "a string"));
        if (const Json* r = m.find("reasoning"); r && !get(*r, entry.reasoning)) return std::unexpected(invalid(*r, "a boolean"));
    }
    return out;
}

} // namespace loa::harness::omp2::wire
