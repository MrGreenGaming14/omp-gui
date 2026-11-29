#include "loa/core/dom.hpp"

#include <algorithm>
#include <format>
#include <unordered_set>

namespace loa::core {

namespace {
template <class... F>
struct overloaded : F... {
    using F::operator()...;
};
} // namespace

const Value* Node::attr(std::string_view name) const {
    auto it = attrs.find(name);
    return it == attrs.end() ? nullptr : &it->second;
}
std::optional<std::string_view> Node::str_attr(std::string_view name) const {
    const Value* v = attr(name);
    return v ? v->as_str() : std::nullopt;
}
std::optional<std::int64_t> Node::int_attr(std::string_view name) const {
    const Value* v = attr(name);
    return v ? v->as_int() : std::nullopt;
}
std::optional<bool> Node::bool_attr(std::string_view name) const {
    const Value* v = attr(name);
    return v ? v->as_bool() : std::nullopt;
}

const Node* Descendants::next() {
    while (!stack_.empty()) {
        const NodeId id = stack_.back();
        stack_.pop_back();
        const Node* node = dom_->get(id);
        if (!node) return nullptr;
        stack_.insert(stack_.end(), node->children.rbegin(), node->children.rend());
        return node;
    }
    return nullptr;
}

Result<Dom> Dom::from_parts(std::vector<Node> nodes, NodeId next_id, std::uint64_t seq) {
    Dom dom;
    dom.nodes_.reserve(nodes.size());
    for (Node& node : nodes) {
        const NodeId id = node.id;
        if (!dom.nodes_.try_emplace(id, std::move(node)).second) return fail(Errc::corrupt, std::format("node {} appears twice", id.value));
    }
    std::size_t roots = 0;
    for (const auto& [id, node] : dom.nodes_) {
        if (node.parent != NodeId::DOCUMENT) continue;
        if (roots++ == 0) dom.root_ = id;
    }
    if (roots > 1 || (roots == 0 && !dom.nodes_.empty())) return fail(Errc::corrupt, std::format("expected one root, found {}", roots));
    // Every listed child must exist, name its lister and be listed once.
    std::unordered_set<NodeId> seen;
    seen.reserve(dom.nodes_.size());
    std::vector<NodeId> stack;
    if (dom.root_) {
        stack.push_back(*dom.root_);
        seen.insert(*dom.root_);
    }
    while (!stack.empty()) {
        const NodeId parent = stack.back();
        stack.pop_back();
        for (NodeId child : dom.nodes_.at(parent).children) {
            auto it = dom.nodes_.find(child);
            const bool linked = it != dom.nodes_.end() && it->second.parent == parent && seen.insert(child).second;
            if (!linked) return fail(Errc::corrupt, std::format("node {} has a broken link to child {}", parent.value, child.value));
            stack.push_back(child);
        }
    }
    NodeId max = NodeId::DOCUMENT;
    for (const auto& [id, node] : dom.nodes_) {
        if (!seen.contains(id)) return fail(Errc::corrupt, std::format("node {} is unreachable", id.value));
        max = std::max(max, id);
    }
    if (next_id <= max) return fail(Errc::corrupt, std::format("next id {} is not above node {}", next_id.value, max.value));
    dom.last_id_ = next_id.value - 1;
    dom.seq_ = seq;
    return dom;
}

const Node* Dom::root() const { return root_ ? get(*root_) : nullptr; }

const Node* Dom::get(NodeId id) const {
    auto it = nodes_.find(id);
    return it == nodes_.end() ? nullptr : &it->second;
}

std::vector<const Node*> Dom::children(NodeId id) const {
    std::vector<const Node*> out;
    if (const Node* n = get(id)) {
        out.reserve(n->children.size());
        for (NodeId c : n->children)
            if (const Node* child = get(c)) out.push_back(child);
    }
    return out;
}

std::vector<const Node*> Dom::children_of_kind(NodeId id, ElementKind kind) const {
    auto out = children(id);
    std::erase_if(out, [kind](const Node* n) { return n->kind != kind; });
    return out;
}

Descendants Dom::descendants(NodeId id) const {
    std::vector<NodeId> stack;
    if (contains(id)) stack.push_back(id);
    return {*this, std::move(stack)};
}

Descendants Dom::iter() const {
    std::vector<NodeId> stack;
    if (root_) stack.push_back(*root_);
    return {*this, std::move(stack)};
}

std::vector<const Node*> Dom::ancestors(NodeId id) const {
    std::vector<const Node*> out;
    const Node* n = get(id);
    while (n && (n = get(n->parent))) out.push_back(n);
    return out;
}

Patch Dom::prepare(Draft draft, std::int64_t ts) const {
    const NodeId id = std::holds_alternative<op::Insert>(draft.op) ? next_id() : draft.node;
    return Patch{seq_ + 1, id, ts, std::move(draft.op)};
}

Result<Patch> Dom::commit(Draft draft, std::int64_t ts) {
    Patch patch = prepare(std::move(draft), ts);
    if (auto ok = apply(patch); !ok) return std::unexpected(std::move(ok.error()));
    return patch;
}

Result<> Dom::apply(const Patch& patch) {
    if (auto ok = check(patch); !ok) return ok;
    mutate(patch);
    return {};
}

Result<> Dom::check(const Patch& patch) const {
    if (patch.seq != seq_ + 1) return fail(Errc::invalid_argument, std::format("patch seq {} applied to a DOM that expects {}", patch.seq, seq_ + 1));
    const NodeId id = patch.node;
    return std::visit(
        overloaded{
            [&](const op::Insert& o) -> Result<> {
                if (id.value <= last_id_) return fail(Errc::invalid_argument, std::format("node id {} was used before", id.value));
                std::optional<ElementKind> parent_kind;
                if (o.parent == NodeId::DOCUMENT) {
                    if (root_) return fail(Errc::invalid_argument, "the document already has a root");
                } else {
                    const Node* p = get(o.parent);
                    if (!p) return fail(Errc::not_found, std::format("node {} doesn't exist", o.parent.value));
                    if (o.index && *o.index > p->children.size())
                        return fail(Errc::invalid_argument, std::format("index {} is past the children of node {}", *o.index, o.parent.value));
                    parent_kind = p->kind;
                }
                return (validate_insert(parent_kind, o.kind, o.attrs));
            },
            [&](const op::Set& o) -> Result<> {
                const Node* n = get(id);
                if (!n) return fail(Errc::not_found, std::format("node {} doesn't exist", id.value));
                return (validate_set(n->kind, o.name, o.value ? &*o.value : nullptr));
            },
            [&](const auto&) -> Result<> {
                if (!contains(id)) return fail(Errc::not_found, std::format("node {} doesn't exist", id.value));
                return {};
            },
        },
        patch.op);
}

void Dom::mutate(const Patch& patch) {
    const NodeId id = patch.node;
    std::visit(overloaded{
                   [&](const op::Insert& o) {
                       if (auto it = nodes_.find(o.parent); it != nodes_.end()) {
                           auto& ch = it->second.children;
                           ch.insert(ch.begin() + (o.index ? *o.index : ch.size()), id);
                       } else {
                           root_ = id;
                       }
                       nodes_.insert_or_assign(id, Node{id, o.kind, o.parent, {}, o.attrs, o.text});
                       last_id_ = id.value;
                   },
                   [&](const op::Set& o) {
                       Node& node = nodes_.at(id);
                       if (o.name == TEXT) {
                           auto text = o.value ? o.value->as_str() : std::nullopt;
                           if (text) node.text.assign(*text);
                           else node.text.clear();
                       } else if (o.value) {
                           node.attrs.insert_or_assign(o.name, *o.value);
                       } else {
                           node.attrs.erase(o.name);
                       }
                   },
                   [&](const op::Append& o) { nodes_.at(id).text += o.text; },
                   [&](const op::Remove&) {
                       const NodeId parent = nodes_.at(id).parent;
                       std::vector<NodeId> doomed;
                       for (const Node& n : descendants(id)) doomed.push_back(n.id);
                       for (NodeId gone : doomed) nodes_.erase(gone);
                       if (auto it = nodes_.find(parent); it != nodes_.end()) std::erase(it->second.children, id);
                       else root_.reset();
                   },
               },
               patch.op);
    seq_ = patch.seq;
}

Draft Draft::insert(NodeId parent, ElementKind kind, Attrs attrs, std::string text) {
    return {parent, op::Insert{parent, std::nullopt, kind, std::move(attrs), std::move(text)}};
}
Draft Draft::insert_at(NodeId parent, std::uint32_t index, ElementKind kind, Attrs attrs, std::string text) {
    return {parent, op::Insert{parent, index, kind, std::move(attrs), std::move(text)}};
}
Draft Draft::set(NodeId node, std::string name, Value value) { return {node, op::Set{std::move(name), std::move(value)}}; }
Draft Draft::clear(NodeId node, std::string name) { return {node, op::Set{std::move(name), std::nullopt}}; }
Draft Draft::set_text(NodeId node, std::string text) { return set(node, std::string(TEXT), Value(std::move(text))); }
Draft Draft::append(NodeId node, std::string text) { return {node, op::Append{std::move(text)}}; }
Draft Draft::remove(NodeId node) { return {node, op::Remove{}}; }

Dom MemorySink::dom() const {
    std::scoped_lock lock(mutex_);
    return dom_;
}

std::vector<Patch> MemorySink::patches() const {
    std::scoped_lock lock(mutex_);
    return patches_;
}

Result<Patch> MemorySink::commit_at(Draft draft, std::int64_t ts) {
    std::scoped_lock lock(mutex_);
    auto patch = dom_.commit(std::move(draft), ts);
    if (patch) patches_.push_back(*patch);
    return patch;
}

Result<NodeId> DomWriter::commit(Draft draft) const {
    auto patch = sink_->commit_at(std::move(draft), now());
    if (!patch) return std::unexpected(std::move(patch.error()));
    return patch->node;
}

namespace {
Result<> drop(Result<NodeId> r) {
    if (!r) return std::unexpected(std::move(r.error()));
    return {};
}
} // namespace

Result<NodeId> DomWriter::insert(NodeId parent, ElementKind kind, Attrs attrs, std::string text) const {
    return commit(Draft::insert(parent, kind, std::move(attrs), std::move(text)));
}
Result<> DomWriter::set(NodeId node, std::string_view name, Value value) const {
    return drop(commit(Draft::set(node, std::string(name), std::move(value))));
}
Result<> DomWriter::clear(NodeId node, std::string_view name) const {
    return drop(commit(Draft::clear(node, std::string(name))));
}
Result<> DomWriter::remove(NodeId node) const { return drop(commit(Draft::remove(node))); }
Result<> DomWriter::append(NodeId node, std::string text) const {
    return drop(commit(Draft::append(node, std::move(text))));
}
Result<> DomWriter::set_text(NodeId node, std::string text) const {
    return drop(commit(Draft::set_text(node, std::move(text))));
}
Result<> DomWriter::close(NodeId node, Value status) const {
    if (auto ok = set(node, attr::STATUS, std::move(status)); !ok) return ok;
    return set(node, attr::ENDED, now());
}
Result<NodeId> DomWriter::ext(NodeId parent, std::string_view harness, std::string_view kind, std::string raw) const {
    Attrs attrs{{std::string(attr::HARNESS), Value(harness)}, {std::string(attr::TYPE), Value(kind)}};
    return insert(parent, ElementKind::Ext, std::move(attrs), std::move(raw));
}

} // namespace loa::core
