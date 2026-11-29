#pragma once

// omp2's wire shapes (oh-my-pi `omp2` branch, commit 2f92f3b5): `patch@1` DOM records and the RPC v1
// frames the mapper reads. `set_dom_subscription` is assumed: omp2's public RPC stream carries no DOM yet.

#include <compare>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "loa/runtime/json.hpp"

namespace loa::harness::omp2::wire {

using Json = loa::runtime::json::Value;

// A stable omp2 node id; 1 to 4 are the `<session><meta/><body/><queues/></session>` skeleton.
struct Handle {
    std::uint64_t value = 0;
    friend constexpr auto operator<=>(Handle, Handle) = default;
};

inline constexpr Handle ROOT{1};
inline constexpr Handle BODY{3};

// An element name; custom (tool) names carry a `tool:` prefix on the wire or aren't known.
struct Tag {
    std::string name;
    bool custom = false;
    [[nodiscard]] static Tag from_wire(std::string_view wire);
    [[nodiscard]] bool is(std::string_view n) const { return !custom && name == n; }
};

// A property name without the wire `custom:` prefix.
[[nodiscard]] std::string prop_from_wire(std::string_view wire);

struct NodeSpec {
    Tag tag;
    std::vector<std::pair<std::string, Json>> props;
    std::vector<Handle> kids;
    std::optional<std::string> content;
};

// `["ins", parent, after, node]`, `["rm", h]`, `["set", h, prop, value]` or `["mv", h, parent, after]`.
namespace op {
struct Ins { Handle parent; std::optional<Handle> after; NodeSpec node; };
struct Rm { Handle node; };
struct Set { Handle node; std::string prop; Json value; };
struct Mv { Handle node; Handle parent; std::optional<Handle> after; };
} // namespace op
using Op = std::variant<op::Ins, op::Rm, op::Set, op::Mv>;

struct Patch { std::vector<Op> ops; };

enum class StreamOp { Open, Append, Close };

struct SnapshotNode {
    Handle handle;
    std::optional<Handle> parent;
    NodeSpec node;
};

struct SnapshotStream {
    std::uint32_t sid = 0;
    Handle node;
    std::string prop;
    std::string text;
};

struct Snapshot {
    std::uint64_t high_water = 0;
    std::vector<SnapshotNode> nodes;
    std::vector<SnapshotStream> streams;
};

// `patch@1`, `stream@1` and `snapshot@1` records.
namespace dom_event {
struct Patch { wire::Patch data; };
struct Stream {
    std::uint32_t sid = 0;
    StreamOp op = StreamOp::Open;
    std::optional<Handle> node;
    std::optional<std::string> prop;
    std::optional<std::string> text;
};
struct Snapshot { wire::Snapshot data; };
} // namespace dom_event
using DomEvent = std::variant<dom_event::Patch, dom_event::Stream, dom_event::Snapshot>;

namespace frame {
struct AgentEnd {
    bool cancelled = false;
    std::optional<std::string> error;
};
struct ToolApprovalRequest {
    std::string prompt_id;
    std::optional<std::string> tool_call_id, title, body;
    std::optional<std::vector<std::string>> scopes;
    std::optional<std::int64_t> timeout_ms;
};
struct ExtensionUiRequest {
    Json id;
    std::string method;
    std::optional<std::string> title;
    std::vector<std::string> options;
    bool multi = false;
};
struct Other {};
} // namespace frame
using Frame = std::variant<frame::AgentEnd, frame::ToolApprovalRequest, frame::ExtensionUiRequest, frame::Other>;

// One stdout line: DOM records carry `kind`, RPC frames `type`.
using Input = std::variant<DomEvent, Frame>;
[[nodiscard]] std::expected<Input, std::string> decode_input(const Json& msg);

namespace reply {
// Scope is `once`, `call`, `turn`, `session` or `persist`.
struct Approve {
    std::string prompt_id;
    bool approved = false;
    std::string_view scope;
    std::optional<std::string> reason;
    friend bool operator==(const Approve&, const Approve&) = default;
};
// Answers a `select` UI request: picked labels plus typed text.
struct ExtensionUiResponse {
    Json id;
    std::vector<std::string> values;
    std::optional<std::string> custom_input;
    friend bool operator==(const ExtensionUiResponse&, const ExtensionUiResponse&) = default;
};
} // namespace reply
using Reply = std::variant<reply::Approve, reply::ExtensionUiResponse>;

[[nodiscard]] Json to_json(const Reply& reply);

struct ModelEntry {
    std::string id;
    std::string name;
    std::string provider;
    bool reasoning = false;
};

// Decodes the `models` array of `get_available_models`; errors are serde's messages.
[[nodiscard]] std::expected<std::vector<ModelEntry>, std::string> decode_models(const Json& models);

} // namespace loa::harness::omp2::wire

namespace loa::harness::omp2 {
using wire::Handle;
using wire::Input;
using wire::ModelEntry;
using wire::NodeSpec;
using wire::Op;
using wire::Patch;
using wire::Reply;
using wire::Tag;
} // namespace loa::harness::omp2
