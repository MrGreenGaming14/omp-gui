#pragma once

// The session DOM: a typed tree that only changes by applying patches. A `Draft` is a wanted
// change; the session's single writer (a `PatchSink`) orders it into a `Patch` (seq, ts, new id).

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "loa/core/schema.hpp"
#include "loa/core/value.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/time.hpp"

namespace loa::core {

namespace op {
// Add a node under `parent` at `index` among its children (`nullopt` appends).
// `parent` is `NodeId::DOCUMENT` for the root.
struct Insert {
    NodeId parent;
    std::optional<std::uint32_t> index;
    ElementKind kind;
    Attrs attrs;
    std::string text;
    friend bool operator==(const Insert&, const Insert&) = default;
};
// Set an attribute, or clear it with `nullopt`. The name `TEXT` replaces the node text.
struct Set {
    std::string name;
    std::optional<Value> value;
    friend bool operator==(const Set&, const Set&) = default;
};
// Append to the node text (streaming tokens).
struct Append {
    std::string text;
    friend bool operator==(const Append&, const Append&) = default;
};
// Remove the node and its subtree.
struct Remove {
    friend bool operator==(const Remove&, const Remove&) = default;
};
} // namespace op

using Op = std::variant<op::Insert, op::Set, op::Append, op::Remove>;

// One committed change. `seq` starts at 1 and has no gaps within a journal.
struct Patch {
    std::uint64_t seq = 0;
    // The node the patch acts on; for `Insert` the id of the new node.
    NodeId node;
    std::int64_t ts = 0; // unix ms
    Op op;
    friend bool operator==(const Patch&, const Patch&) = default;
};

// A change that has not been ordered yet: the op plus the node it targets (the parent for inserts).
struct Draft {
    NodeId node;
    Op op;

    [[nodiscard]] static Draft insert(NodeId parent, ElementKind kind, Attrs attrs = {}, std::string text = {});
    [[nodiscard]] static Draft insert_at(NodeId parent, std::uint32_t index, ElementKind kind, Attrs attrs = {},
                                         std::string text = {});
    [[nodiscard]] static Draft set(NodeId node, std::string name, Value value);
    [[nodiscard]] static Draft clear(NodeId node, std::string name);
    [[nodiscard]] static Draft set_text(NodeId node, std::string text);
    [[nodiscard]] static Draft append(NodeId node, std::string text);
    [[nodiscard]] static Draft remove(NodeId node);

    friend bool operator==(const Draft&, const Draft&) = default;
};

// One element. Read only outside this library.
struct Node {
    NodeId id;
    ElementKind kind;
    NodeId parent; // `NodeId::DOCUMENT` for the root
    std::vector<NodeId> children;
    Attrs attrs;
    std::string text;

    [[nodiscard]] const Value* attr(std::string_view name) const;
    [[nodiscard]] std::optional<std::string_view> str_attr(std::string_view name) const;
    [[nodiscard]] std::optional<std::int64_t> int_attr(std::string_view name) const;
    [[nodiscard]] std::optional<bool> bool_attr(std::string_view name) const;

    friend bool operator==(const Node&, const Node&) = default;
};

class Dom;

// Parents before children, document order. Single pass.
class Descendants {
  public:
    class iterator {
      public:
        using value_type = Node;
        using difference_type = std::ptrdiff_t;
        iterator() = default;
        const Node& operator*() const { return *cur_; }
        const Node* operator->() const { return cur_; }
        iterator& operator++() {
            cur_ = owner_->next();
            return *this;
        }
        void operator++(int) { ++*this; }
        friend bool operator==(const iterator& it, std::default_sentinel_t) { return it.cur_ == nullptr; }

      private:
        friend class Descendants;
        iterator(Descendants* owner, const Node* cur) : owner_(owner), cur_(cur) {}
        Descendants* owner_ = nullptr;
        const Node* cur_ = nullptr;
    };

    iterator begin() { return {this, next()}; }
    std::default_sentinel_t end() const { return {}; }
    const Node* next();

  private:
    friend class Dom;
    Descendants(const Dom& dom, std::vector<NodeId> stack) : dom_(&dom), stack_(std::move(stack)) {}
    const Dom* dom_;
    std::vector<NodeId> stack_;
};

class Dom {
  public:
    Dom() = default;

    // Rebuilds a DOM from snapshot data. Fails with `corrupt` on a broken tree.
    [[nodiscard]] static Result<Dom> from_parts(std::vector<Node> nodes, NodeId next_id, std::uint64_t seq);

    [[nodiscard]] std::uint64_t seq() const noexcept { return seq_; }
    [[nodiscard]] NodeId next_id() const noexcept { return NodeId{last_id_ + 1}; }
    [[nodiscard]] const Node* root() const;
    [[nodiscard]] const Node* get(NodeId id) const;
    [[nodiscard]] bool contains(NodeId id) const { return nodes_.contains(id); }
    [[nodiscard]] std::size_t size() const noexcept { return nodes_.size(); }
    [[nodiscard]] bool empty() const noexcept { return nodes_.empty(); }

    [[nodiscard]] std::vector<const Node*> children(NodeId id) const;
    [[nodiscard]] std::vector<const Node*> children_of_kind(NodeId id, ElementKind kind) const;
    [[nodiscard]] Descendants descendants(NodeId id) const;
    [[nodiscard]] Descendants iter() const;
    // Parents of `id`, nearest first.
    [[nodiscard]] std::vector<const Node*> ancestors(NodeId id) const;

    // Orders `draft` as the next patch without applying it.
    [[nodiscard]] Patch prepare(Draft draft, std::int64_t ts) const;
    [[nodiscard]] Result<Patch> commit(Draft draft, std::int64_t ts);
    // Applies the next patch; on error the DOM is unchanged.
    [[nodiscard]] Result<> apply(const Patch& patch);
    // Every rule `apply` enforces, without applying.
    [[nodiscard]] Result<> check(const Patch& patch) const;

    friend bool operator==(const Dom&, const Dom&) = default;

  private:
    void mutate(const Patch& patch);

    std::unordered_map<NodeId, Node> nodes_;
    std::optional<NodeId> root_;
    std::uint64_t last_id_ = 0; // ids at or below it are never accepted again
    std::uint64_t seq_ = 0;
};

using loa::runtime::time::now_ms;

// The write side of a session. Two implementations: `MemorySink` and `bus::SessionWriter`.
class PatchSink {
  public:
    virtual ~PatchSink() = default;
    // Commits `draft` stamped `ts` (unix ms). Never blocks on subscribers.
    [[nodiscard]] virtual Result<Patch> commit_at(Draft draft, std::int64_t ts) = 0;
    [[nodiscard]] Result<Patch> commit(Draft draft) { return commit_at(std::move(draft), now_ms()); }
};

// Keeps the DOM and every patch in memory (imports, previews, tests).
class MemorySink final : public PatchSink {
  public:
    MemorySink() = default;
    explicit MemorySink(Dom dom) : dom_(std::move(dom)) {}

    [[nodiscard]] Dom dom() const;
    [[nodiscard]] std::vector<Patch> patches() const;
    template <class F>
    decltype(auto) with_dom(F&& read) const {
        std::scoped_lock lock(mutex_);
        return std::forward<F>(read)(static_cast<const Dom&>(dom_));
    }

    [[nodiscard]] Result<Patch> commit_at(Draft draft, std::int64_t ts) override;

  private:
    mutable std::mutex mutex_;
    Dom dom_;
    std::vector<Patch> patches_;
};

// Convention-shaped drafts every harness, sandbox and hub writes.
class DomWriter {
  public:
    explicit DomWriter(PatchSink& sink) : sink_(&sink) {}

    // A writer that stamps every patch, and `ended`, with `ts` (imports keep original times).
    [[nodiscard]] DomWriter at(std::int64_t ts) const {
        DomWriter w = *this;
        w.ts_ = ts;
        return w;
    }
    [[nodiscard]] std::int64_t now() const { return ts_ ? *ts_ : now_ms(); }

    Result<NodeId> commit(Draft draft) const;
    Result<NodeId> insert(NodeId parent, ElementKind kind, Attrs attrs = {}, std::string text = {}) const;
    Result<> set(NodeId node, std::string_view name, Value value) const;
    Result<> clear(NodeId node, std::string_view name) const;
    Result<> remove(NodeId node) const;
    Result<> append(NodeId node, std::string text) const;
    Result<> set_text(NodeId node, std::string text) const;
    // Ends a turn, call, job or decision: `status`, then `ended`.
    Result<> close(NodeId node, Value status) const;
    // An `<ext>` keeping harness data the schema has no place for.
    Result<NodeId> ext(NodeId parent, std::string_view harness, std::string_view kind, std::string raw) const;

  private:
    PatchSink* sink_;
    std::optional<std::int64_t> ts_;
};

} // namespace loa::core
