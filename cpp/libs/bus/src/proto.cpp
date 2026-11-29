#include "loa/bus/proto.hpp"

#include <format>
#include <optional>
#include <type_traits>
#include <utility>

#include "bus.pb.h"

namespace loa::bus::proto {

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

using PbAttrs = google::protobuf::RepeatedPtrField<pb::Attr>;

void to_pb(const core::Value& value, pb::Value& m) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, bool>) m.set_b(v);
            else if constexpr (std::is_same_v<T, std::int64_t>) m.set_i(v);
            else if constexpr (std::is_same_v<T, double>) m.set_f(v);
            else if constexpr (std::is_same_v<T, std::string>) m.set_s(v);
            else if constexpr (std::is_same_v<T, core::Value::Bytes>) m.set_raw(std::string(v.begin(), v.end()));
            else {
                auto* list = m.mutable_list();
                for (const auto& item : v) to_pb(item, *list->add_items());
            }
        },
        value.variant());
}

void to_pb(const core::Attrs& attrs, PbAttrs& out) {
    for (const auto& [name, value] : attrs) {
        auto* a = out.Add();
        a->set_name(name);
        to_pb(value, *a->mutable_value());
    }
}

void append(const google::protobuf::MessageLite& m, Bytes& out) {
    const auto s = m.SerializeAsString();
    out.insert(out.end(), s.begin(), s.end());
}

} // namespace

void encode(const core::Value& value, Bytes& out) {
    pb::Value m;
    to_pb(value, m);
    append(m, out);
}

void encode(const core::Patch& patch, Bytes& out) {
    pb::Patch m;
    m.set_seq(patch.seq);
    m.set_node(patch.node.value);
    m.set_ts(patch.ts);
    auto* op = m.mutable_op();
    std::visit(
        [&](const auto& o) {
            using T = std::decay_t<decltype(o)>;
            if constexpr (std::is_same_v<T, core::op::Insert>) {
                auto* i = op->mutable_insert();
                i->set_parent(o.parent.value);
                if (o.index) i->set_index(*o.index);
                i->set_kind(std::string(core::as_str(o.kind)));
                to_pb(o.attrs, *i->mutable_attrs());
                i->set_text(o.text);
            } else if constexpr (std::is_same_v<T, core::op::Set>) {
                auto* s = op->mutable_put();
                s->set_name(o.name);
                if (o.value) to_pb(*o.value, *s->mutable_value());
            } else if constexpr (std::is_same_v<T, core::op::Append>) {
                op->mutable_append()->set_text(o.text);
            } else {
                op->mutable_remove();
            }
        },
        patch.op);
    append(m, out);
}

Bytes encode_patch(const core::Patch& patch) {
    Bytes out;
    encode(patch, out);
    return out;
}

Bytes encode_dom(const core::Dom& dom) {
    pb::Dom m;
    m.set_seq(dom.seq());
    m.set_next_id(dom.next_id().value);
    for (const auto& node : dom.iter()) {
        auto* n = m.add_nodes();
        n->set_id(node.id.value);
        n->set_kind(std::string(core::as_str(node.kind)));
        n->set_parent(node.parent.value);
        for (auto c : node.children) n->add_children(c.value);
        to_pb(node.attrs, *n->mutable_attrs());
        n->set_text(node.text);
    }
    Bytes out;
    append(m, out);
    return out;
}

// Conversion failures unwind as `Fail` to the public entry points.
namespace {

struct Fail {
    ProtoError error;
};

[[noreturn]] void fail(ProtoError e) { throw Fail{std::move(e)}; }

template <class M>
M parse(std::span<const std::uint8_t> data) {
    M m;
    if (!m.ParseFromArray(data.data(), static_cast<int>(data.size())))
        fail(proto_error::Decode{"invalid " + m.GetTypeName()});
    return m;
}

core::Value from_pb(const pb::Value& m) {
    switch (m.kind_case()) {
    case pb::Value::kB: return core::Value(m.b());
    case pb::Value::kI: return core::Value(std::int64_t{m.i()});
    case pb::Value::kF: return core::Value(m.f());
    case pb::Value::kS: return core::Value(m.s());
    case pb::Value::kRaw: return core::Value(core::Value::Bytes(m.raw().begin(), m.raw().end()));
    case pb::Value::kList: {
        core::Value::List items;
        for (const auto& item : m.list().items()) items.push_back(from_pb(item));
        return core::Value(std::move(items));
    }
    default: fail(proto_error::MissingValue{});
    }
}

core::Attrs attrs_from(const PbAttrs& attrs) {
    core::Attrs out;
    for (const auto& a : attrs) {
        if (!a.has_value()) fail(proto_error::MissingValue{});
        auto v = from_pb(a.value());
        if (out.contains(a.name())) fail(proto_error::DuplicateAttr{a.name()});
        out.emplace(a.name(), std::move(v));
    }
    return out;
}

core::ElementKind kind_from(const std::string& kind) {
    if (auto k = core::parse<core::ElementKind>(kind)) return *k;
    fail(proto_error::UnknownKind{kind});
}

core::Op op_from(const pb::Patch& m) {
    const auto& o = m.op();
    switch (o.kind_case()) {
    case pb::Op::kInsert: {
        const auto& i = o.insert();
        auto kind = kind_from(i.kind());
        return core::op::Insert{core::NodeId{i.parent()},
                                i.has_index() ? std::optional<std::uint32_t>(i.index()) : std::nullopt, kind,
                                attrs_from(i.attrs()), i.text()};
    }
    case pb::Op::kPut: {
        const auto& s = o.put();
        return core::op::Set{s.name(), s.has_value() ? std::optional<core::Value>(from_pb(s.value())) : std::nullopt};
    }
    case pb::Op::kAppend: return core::op::Append{o.append().text()};
    case pb::Op::kRemove: return core::op::Remove{};
    default: fail(proto_error::MissingOp{m.seq()});
    }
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
    return guarded([&] { return from_pb(parse<pb::Value>(data)); });
}

std::expected<core::Patch, ProtoError> decode_patch(std::span<const std::uint8_t> data) {
    return guarded([&] {
        const auto m = parse<pb::Patch>(data);
        if (!m.has_op()) fail(proto_error::MissingOp{m.seq()});
        return core::Patch{m.seq(), core::NodeId{m.node()}, m.ts(), op_from(m)};
    });
}

std::expected<core::Dom, ProtoError> decode_dom(std::span<const std::uint8_t> data) {
    return guarded([&] {
        const auto m = parse<pb::Dom>(data);
        std::vector<core::Node> nodes;
        nodes.reserve(m.nodes_size());
        for (const auto& n : m.nodes()) {
            auto kind = kind_from(n.kind());
            std::vector<core::NodeId> children;
            for (auto c : n.children()) children.push_back(core::NodeId{c});
            nodes.push_back(core::Node{core::NodeId{n.id()}, kind, core::NodeId{n.parent()}, std::move(children),
                                       attrs_from(n.attrs()), n.text()});
        }
        auto dom = core::Dom::from_parts(std::move(nodes), core::NodeId{m.next_id()}, m.seq());
        if (!dom) fail(proto_error::Parts{dom.error()});
        return std::move(*dom);
    });
}

} // namespace loa::bus::proto
