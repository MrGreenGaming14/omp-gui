#include "loa/bus/proto.hpp"

#include <bit>
#include <format>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "loa/runtime/proto.hpp"
#include "loa/runtime/text_utf8.hpp"

namespace loa::bus::proto {

namespace wire = loa::runtime::proto;
using wire::put_msg;
using wire::put_str;
using wire::put_u64;
using wire::WireType;

std::string to_string(const ProtoError& e) {
    namespace pe = proto_error;
    return std::visit(
        [](const auto& v) -> std::string {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, pe::Decode>) return "failed to decode Protobuf message: " + v.description;
            else if constexpr (std::is_same_v<T, pe::MissingOp>) return std::format("patch {} has no op", v.seq);
            else if constexpr (std::is_same_v<T, pe::MissingValue>) return "a value has no variant";
            else if constexpr (std::is_same_v<T, pe::UnknownKind>) return std::format("unknown element kind \"{}\"", v.kind);
            else if constexpr (std::is_same_v<T, pe::DuplicateAttr>)
                return std::format("attribute \"{}\" appears twice", v.name);
            else return core::to_string(v.error);
        },
        e);
}

loa::Error to_error(const ProtoError& e) { return loa::Error(ErrorCode::parse, to_string(e)); }

namespace {

void encode_attrs(const core::Attrs& attrs, std::uint32_t field, Bytes& out) {
    for (const auto& [name, value] : attrs) {
        put_msg(out, field, [&](Bytes& b) {
            put_str(b, 1, name);
            put_msg(b, 2, [&](Bytes& v) { encode(value, v); });
        });
    }
}

} // namespace

void encode(const core::Value& value, Bytes& out) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>) {
                wire::put_tag(out, 1, WireType::varint);
                wire::put_varint(out, v ? 1 : 0);
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                wire::put_tag(out, 2, WireType::varint);
                wire::put_varint(out, wire::zigzag_encode(v));
            } else if constexpr (std::is_same_v<T, double>) {
                wire::put_tag(out, 3, WireType::fixed64);
                wire::put_fixed64(out, std::bit_cast<std::uint64_t>(v));
            } else if constexpr (std::is_same_v<T, std::string>) {
                wire::put_tag(out, 4, WireType::len);
                wire::put_len(out, std::string_view(v));
            } else if constexpr (std::is_same_v<T, core::Value::Bytes>) {
                wire::put_tag(out, 5, WireType::len);
                wire::put_len(out, std::span<const std::uint8_t>(v));
            } else {
                put_msg(out, 6, [&](Bytes& list) {
                    for (const auto& item : v) put_msg(list, 1, [&](Bytes& b) { encode(item, b); });
                });
            }
        },
        value.variant());
}

void encode(const core::Patch& patch, Bytes& out) {
    put_u64(out, 1, patch.seq);
    put_u64(out, 2, patch.node.value);
    put_u64(out, 3, static_cast<std::uint64_t>(patch.ts));
    put_msg(out, 4, [&](Bytes& op) {
        std::visit(
            [&](const auto& o) {
                using T = std::decay_t<decltype(o)>;
                if constexpr (std::is_same_v<T, core::op::Insert>) {
                    put_msg(op, 1, [&](Bytes& b) {
                        put_u64(b, 1, o.parent.value);
                        if (o.index) {
                            wire::put_tag(b, 2, WireType::varint);
                            wire::put_varint(b, *o.index);
                        }
                        put_str(b, 3, core::as_str(o.kind));
                        encode_attrs(o.attrs, 4, b);
                        put_str(b, 5, o.text);
                    });
                } else if constexpr (std::is_same_v<T, core::op::Set>) {
                    put_msg(op, 2, [&](Bytes& b) {
                        put_str(b, 1, o.name);
                        if (o.value) put_msg(b, 2, [&](Bytes& v) { encode(*o.value, v); });
                    });
                } else if constexpr (std::is_same_v<T, core::op::Append>) {
                    put_msg(op, 3, [&](Bytes& b) { put_str(b, 1, o.text); });
                } else {
                    put_msg(op, 4, [](Bytes&) {});
                }
            },
            patch.op);
    });
}

void encode(const core::Node& node, Bytes& out) {
    put_u64(out, 1, node.id.value);
    put_str(out, 2, core::as_str(node.kind));
    put_u64(out, 3, node.parent.value);
    if (!node.children.empty()) {
        Bytes packed;
        for (auto c : node.children) wire::put_varint(packed, c.value);
        wire::put_tag(out, 4, WireType::len);
        wire::put_len(out, std::span<const std::uint8_t>(packed));
    }
    encode_attrs(node.attrs, 5, out);
    put_str(out, 6, node.text);
}

void encode(const core::Dom& dom, Bytes& out) {
    put_u64(out, 1, dom.seq());
    put_u64(out, 2, dom.next_id().value);
    for (const auto& node : dom.iter()) put_msg(out, 3, [&](Bytes& b) { encode(node, b); });
}

Bytes encode_patch(const core::Patch& patch) {
    Bytes out;
    encode(patch, out);
    return out;
}

Bytes encode_dom(const core::Dom& dom) {
    Bytes out;
    encode(dom, out);
    return out;
}

// Decoding follows prost: unknown fields are skipped, a repeated sub-message
// field merges, the last scalar wins, and conversion checks run afterwards.
// Failures unwind as `Fail` to the public entry points.
namespace {

using Span = std::span<const std::uint8_t>;
using wire::Reader;
using wire::Tag;

struct Fail {
    ProtoError error;
};

[[noreturn]] void fail(ProtoError e) { throw Fail{std::move(e)}; }
[[noreturn]] void bad(std::string description) { fail(proto_error::Decode{std::move(description)}); }

template <class T>
T ok(std::expected<T, loa::Error> v) {
    if (!v) bad(v.error().message());
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}

void want(Tag t, WireType type) {
    if (t.type != type)
        bad(std::format("invalid wire type: {} (expected {})", static_cast<int>(t.type), static_cast<int>(type)));
}

std::uint64_t u64(Reader& r, Tag t) {
    want(t, WireType::varint);
    return ok(r.varint());
}

Span bytes(Reader& r, Tag t) {
    want(t, WireType::len);
    return ok(r.len());
}

std::string str(Reader& r, Tag t) {
    const auto b = bytes(r, t);
    if (!loa::runtime::text::valid_utf8(b)) bad("invalid string value: data is not UTF-8 encoded");
    return {b.begin(), b.end()};
}

// Runs `field(reader, tag)` for every field; unknown ones (false) are skipped.
template <class F>
void fields(Span data, F&& field) {
    Reader r(data);
    while (!r.done()) {
        const auto tag = ok(r.tag());
        if (!field(r, tag)) ok(r.skip(tag));
    }
}

// A decoded `Value`: `kind` empty without a variant; `missing_inner` marks a
// list holding a variant-less item.
struct PValue {
    std::optional<core::Value> kind;
    bool missing_inner = false;
};

void merge_value(Span data, PValue& into) {
    fields(data, [&](Reader& r, Tag t) {
        std::optional<core::Value> v;
        bool missing = false;
        switch (t.field) {
        case 1: v = core::Value(u64(r, t) != 0); break;
        case 2: v = core::Value(wire::zigzag_decode(u64(r, t))); break;
        case 3:
            want(t, WireType::fixed64);
            v = core::Value(std::bit_cast<double>(ok(r.fixed64())));
            break;
        case 4: v = core::Value(str(r, t)); break;
        case 5: {
            const auto b = bytes(r, t);
            v = core::Value(core::Value::Bytes(b.begin(), b.end()));
            break;
        }
        case 6: {
            const auto b = bytes(r, t);
            core::Value::List items;
            // A repeated List field merges into the list already set.
            if (into.kind && into.kind->type() == core::ValueType::List) {
                auto existing = into.kind->as_list();
                items.assign(existing->begin(), existing->end());
                missing = into.missing_inner;
            }
            fields(b, [&](Reader& r2, Tag t2) {
                if (t2.field != 1) return false;
                PValue item;
                merge_value(bytes(r2, t2), item);
                if (!item.kind || item.missing_inner) {
                    missing = true;
                    items.emplace_back(false);
                } else {
                    items.push_back(std::move(*item.kind));
                }
                return true;
            });
            v = core::Value(std::move(items));
            break;
        }
        default: return false;
        }
        into.kind = std::move(v);
        into.missing_inner = missing;
        return true;
    });
}

// An optional `Value` field: present (even without a variant) or not.
struct OptValue {
    bool present = false;
    PValue value;
};

void merge_opt(Reader& r, Tag t, OptValue& into) {
    const auto b = bytes(r, t);
    into.present = true;
    merge_value(b, into.value);
}

std::optional<core::Value> convert(OptValue v) {
    if (!v.present) return std::nullopt;
    if (!v.value.kind || v.value.missing_inner) fail(proto_error::MissingValue{});
    return std::move(v.value.kind);
}

struct PAttr {
    std::string name;
    OptValue value;
};

bool push_attr(Reader& r, Tag t, std::vector<PAttr>& attrs) {
    PAttr a;
    fields(bytes(r, t), [&](Reader& r2, Tag t2) {
        if (t2.field == 1) a.name = str(r2, t2);
        else if (t2.field == 2) merge_opt(r2, t2, a.value);
        else return false;
        return true;
    });
    attrs.push_back(std::move(a));
    return true;
}

core::Attrs attrs_from(std::vector<PAttr> attrs) {
    core::Attrs out;
    for (auto& a : attrs) {
        if (!a.value.present) fail(proto_error::MissingValue{});
        auto v = convert(std::move(a.value));
        if (out.contains(a.name)) fail(proto_error::DuplicateAttr{a.name});
        out.emplace(std::move(a.name), std::move(*v));
    }
    return out;
}

core::ElementKind kind_from(std::string kind) {
    if (auto k = core::parse<core::ElementKind>(kind)) return *k;
    fail(proto_error::UnknownKind{std::move(kind)});
}

// `Op`: which oneof variant is set (0 none, else its tag) and its fields.
struct POp {
    std::uint32_t which = 0;
    std::uint64_t parent = 0;
    std::optional<std::uint32_t> index;
    std::string kind, name, text;
    std::vector<PAttr> attrs;
    OptValue value;
};

void merge_op(Span data, POp& op) {
    fields(data, [&](Reader& r, Tag t) {
        if (t.field < 1 || t.field > 4) return false;
        const auto b = bytes(r, t);
        if (op.which != t.field) op = POp{t.field};
        fields(b, [&](Reader& r2, Tag t2) {
            const auto is = [&](std::uint32_t which, std::uint32_t field) { return op.which == which && t2.field == field; };
            if (is(1, 1)) op.parent = u64(r2, t2);
            else if (is(1, 2)) op.index = static_cast<std::uint32_t>(u64(r2, t2));
            else if (is(1, 3)) op.kind = str(r2, t2);
            else if (is(1, 4)) push_attr(r2, t2, op.attrs);
            else if (is(1, 5) || is(3, 1)) op.text = str(r2, t2);
            else if (is(2, 1)) op.name = str(r2, t2);
            else if (is(2, 2)) merge_opt(r2, t2, op.value);
            else return false;
            return true;
        });
        return true;
    });
}

core::Op op_from(POp op, std::uint64_t seq) {
    switch (op.which) {
    case 1: {
        auto kind = kind_from(std::move(op.kind));
        return core::op::Insert{core::NodeId{op.parent}, op.index, kind, attrs_from(std::move(op.attrs)), std::move(op.text)};
    }
    case 2: return core::op::Set{std::move(op.name), convert(std::move(op.value))};
    case 3: return core::op::Append{std::move(op.text)};
    case 4: return core::op::Remove{};
    default: fail(proto_error::MissingOp{seq});
    }
}

struct PNode {
    std::uint64_t id = 0, parent = 0;
    std::string kind, text;
    std::vector<core::NodeId> children;
    std::vector<PAttr> attrs;
};

PNode decode_node(Span data) {
    PNode n;
    fields(data, [&](Reader& r, Tag t) {
        switch (t.field) {
        case 1: n.id = u64(r, t); return true;
        case 3: n.parent = u64(r, t); return true;
        case 2: n.kind = str(r, t); return true;
        case 6: n.text = str(r, t); return true;
        case 4: {
            // Packed or one by one, as prost accepts both.
            if (t.type == WireType::varint) {
                n.children.push_back(core::NodeId{ok(r.varint())});
                return true;
            }
            Reader packed(bytes(r, t));
            while (!packed.done()) n.children.push_back(core::NodeId{ok(packed.varint())});
            return true;
        }
        case 5: return push_attr(r, t, n.attrs);
        default: return false;
        }
    });
    return n;
}

template <class F>
auto guarded(F&& f) -> std::expected<decltype(f()), ProtoError> {
    try {
        return f();
    } catch (Fail& e) {
        return std::unexpected(std::move(e.error));
    }
}

} // namespace

std::expected<core::Value, ProtoError> decode_value(std::span<const std::uint8_t> data) {
    return guarded([&] {
        OptValue v{true, {}};
        merge_value(data, v.value);
        return std::move(*convert(std::move(v)));
    });
}

std::expected<core::Patch, ProtoError> decode_patch(std::span<const std::uint8_t> data) {
    return guarded([&] {
        std::uint64_t seq = 0, node = 0, ts = 0;
        std::optional<POp> op;
        fields(data, [&](Reader& r, Tag t) {
            if (t.field >= 1 && t.field <= 3) {
                (t.field == 1 ? seq : t.field == 2 ? node : ts) = u64(r, t);
                return true;
            }
            if (t.field != 4) return false;
            const auto b = bytes(r, t);
            if (!op) op.emplace();
            merge_op(b, *op);
            return true;
        });
        if (!op) fail(proto_error::MissingOp{seq});
        auto converted = op_from(std::move(*op), seq);
        return core::Patch{seq, core::NodeId{node}, static_cast<std::int64_t>(ts), std::move(converted)};
    });
}

std::expected<core::Dom, ProtoError> decode_dom(std::span<const std::uint8_t> data) {
    return guarded([&] {
        std::uint64_t seq = 0, next_id = 0;
        std::vector<PNode> raw;
        fields(data, [&](Reader& r, Tag t) {
            if (t.field == 1 || t.field == 2) (t.field == 1 ? seq : next_id) = u64(r, t);
            else if (t.field == 3) raw.push_back(decode_node(bytes(r, t)));
            else return false;
            return true;
        });
        std::vector<core::Node> nodes;
        nodes.reserve(raw.size());
        for (auto& n : raw) {
            auto kind = kind_from(std::move(n.kind));
            nodes.push_back(core::Node{core::NodeId{n.id}, kind, core::NodeId{n.parent}, std::move(n.children),
                                       attrs_from(std::move(n.attrs)), std::move(n.text)});
        }
        auto dom = core::Dom::from_parts(std::move(nodes), core::NodeId{next_id}, seq);
        if (!dom) fail(proto_error::Parts{dom.error()});
        return std::move(*dom);
    });
}

} // namespace loa::bus::proto
