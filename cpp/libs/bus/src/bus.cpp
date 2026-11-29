#include "loa/bus/bus.hpp"

#include <algorithm>
#include <format>

#include "bus.pb.h"

namespace loa::bus {

// ---------------------------------------------------------------- subscriber queues

struct Queue {
    Queue(Policy p, std::function<void()> w) : policy{std::max<std::size_t>(p.capacity, 1), p.coalesce_appends}, wake(std::move(w)) {}

    std::optional<Event> take() {
        if (!items.empty()) {
            Event item = std::move(items.front());
            items.pop_front();
            return item;
        }
        if (lagged) {
            const auto from = *std::exchange(lagged, std::nullopt);
            closed = true;
            return event::Lagged{from};
        }
        return std::nullopt;
    }

    const Policy policy;
    std::function<void()> wake;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Event> items;
    std::optional<std::uint64_t> lagged; // first seq not delivered
    bool closed = false, receiver_gone = false;
};

namespace {

// Merges an append into the last queued event when both act on `node` with adjacent seqs.
bool coalesce(Event& last, const core::Patch& p, std::string_view text) {
    if (auto* prev = std::get_if<event::Patch>(&last)) {
        const auto* a = std::get_if<core::op::Append>(&prev->patch->op);
        if (!a || prev->patch->node != p.node || prev->patch->seq + 1 != p.seq) return false;
        last = Appends{p.node, prev->patch->seq, p.seq, p.ts, a->text + std::string(text)};
        return true;
    }
    if (auto* a = std::get_if<Appends>(&last); a && a->node == p.node && a->last_seq + 1 == p.seq) {
        a->text.append(text);
        a->last_seq = p.seq;
        a->ts = p.ts;
        return true;
    }
    return false;
}

// Offers `patch` without waiting; `false` once the queue takes no more (lagged, closed, dropped).
bool push(Queue& q, const std::shared_ptr<const core::Patch>& patch) {
    {
        std::scoped_lock lock(q.mutex);
        if (q.receiver_gone || q.closed || q.lagged) return false;
        const auto* append = std::get_if<core::op::Append>(&patch->op);
        if (q.policy.coalesce_appends && append && !q.items.empty() && coalesce(q.items.back(), *patch, append->text))
            return true; // the receiver was already woken for the event this merged into
        if (q.items.size() >= q.policy.capacity) q.lagged = patch->seq;
        else q.items.push_back(event::Patch{patch});
    }
    q.cv.notify_all();
    if (q.wake) q.wake();
    std::scoped_lock lock(q.mutex);
    return !q.lagged;
}

void close_queue(Queue& q) {
    {
        std::scoped_lock lock(q.mutex);
        q.closed = true;
    }
    q.cv.notify_all();
    if (q.wake) q.wake();
}

} // namespace

Result<bool> apply_to(Event&& event, core::Dom& dom) {
    if (auto* p = std::get_if<event::Patch>(&event)) {
        if (auto ok = dom.apply(*p->patch); !ok) return std::unexpected(ok.error());
        return true;
    }
    if (auto* a = std::get_if<Appends>(&event)) {
        if (auto ok = dom.apply(core::Patch{a->first_seq, a->node, a->ts, core::op::Append{std::move(a->text)}}); !ok)
            return std::unexpected(ok.error());
        // The other seqs carry no text: empty appends advance the mirror's seq.
        for (auto seq = a->first_seq + 1; seq <= a->last_seq; ++seq)
            if (auto ok = dom.apply(core::Patch{seq, a->node, a->ts, core::op::Append{}}); !ok)
                return std::unexpected(ok.error());
        return true;
    }
    return false;
}

Subscription& Subscription::operator=(Subscription&& other) noexcept {
    if (this != &other) {
        this->~Subscription();
        new (this) Subscription(std::move(other));
    }
    return *this;
}

Subscription::~Subscription() {
    if (!queue_) return;
    std::scoped_lock lock(queue_->mutex);
    queue_->receiver_gone = true;
    queue_->items.clear();
    queue_->wake = nullptr;
}

std::optional<Event> Subscription::try_recv() {
    std::scoped_lock lock(queue_->mutex);
    return queue_->take();
}

std::optional<Event> Subscription::recv(std::optional<std::chrono::milliseconds> timeout) {
    std::unique_lock lock(queue_->mutex);
    auto ready = [&] { return !queue_->items.empty() || queue_->lagged || queue_->closed; };
    if (timeout) queue_->cv.wait_for(lock, *timeout, ready);
    else queue_->cv.wait(lock, ready);
    return queue_->take();
}

bool Subscription::ended() const {
    std::scoped_lock lock(queue_->mutex);
    return queue_->closed && queue_->items.empty() && !queue_->lagged;
}

std::size_t Subscription::pending() const {
    std::scoped_lock lock(queue_->mutex);
    return queue_->items.size();
}

// ---------------------------------------------------------------- writer

SessionWriter::SessionWriter(WriterConfig c)
    : session_(std::move(c.session)), owner_(c.owner), local_(c.local), authorize_(std::move(c.authorize)),
      dom_(std::move(c.dom)), journal_(std::move(c.journal)) {}

SessionWriter::~SessionWriter() { close(); }

std::uint64_t SessionWriter::seq() const {
    std::scoped_lock lock(mutex_);
    return dom_.seq();
}

Subscription SessionWriter::attach(Policy policy, std::function<void()> wake) {
    auto queue = std::make_shared<Queue>(policy, std::move(wake));
    if (closed_) queue->closed = true;
    else subs_.push_back(queue);
    return Subscription(std::move(queue));
}

std::pair<core::Dom, Subscription> SessionWriter::subscribe(Policy policy, std::function<void()> wake) {
    std::scoped_lock lock(mutex_);
    auto sub = attach(policy, std::move(wake));
    return {dom_, std::move(sub)};
}

std::pair<std::uint64_t, Subscription> SessionWriter::subscribe_seq(Policy policy, std::function<void()> wake) {
    std::scoped_lock lock(mutex_);
    auto sub = attach(policy, std::move(wake));
    return {dom_.seq(), std::move(sub)};
}

Result<core::Patch> SessionWriter::request(const NodeKey& requester, std::optional<std::uint64_t> expected_seq,
                                           core::Draft draft, std::int64_t ts) {
    std::scoped_lock lock(mutex_);
    if (auto w = writable(); !w) return std::unexpected(w.error());
    if (expected_seq && *expected_seq != dom_.seq())
        return fail(Errc::conflict, std::format("stale session revision: expected {}, actual {}", *expected_seq, dom_.seq()));
    if (!authorize_) return fail(Errc::permission_denied, "request denied: peers can't write this session");
    if (auto ok = authorize_(session_, requester, draft, dom_); !ok)
        return fail(Errc::permission_denied, "request denied: " + ok.error().msg);
    auto patch = dom_.prepare(std::move(draft), ts);
    if (auto s = store(patch); !s) return std::unexpected(s.error());
    return std::move(*publish(std::move(patch), true));
}

Result<> SessionWriter::replicate(core::Patch patch) {
    if (is_writer()) return fail(Errc::unsupported, "this node owns the session");
    std::scoped_lock lock(mutex_);
    if (closed_) return fail(Errc::closed, "the session is closed");
    if (auto s = store(patch); !s) return s;
    publish(std::move(patch), false);
    return {};
}

Result<core::Patch> SessionWriter::commit_at(core::Draft draft, std::int64_t ts) {
    std::scoped_lock lock(mutex_);
    if (auto w = writable(); !w) return std::unexpected(w.error());
    auto patch = dom_.prepare(std::move(draft), ts);
    if (auto s = store(patch); !s) return std::unexpected(s.error());
    return std::move(*publish(std::move(patch), true));
}

void SessionWriter::close() {
    std::scoped_lock lock(mutex_);
    shut();
}

void SessionWriter::shut() {
    if (closed_) return;
    closed_ = true;
    for (auto& queue : subs_) close_queue(*queue);
    subs_.clear();
    if (journal_) (void)journal_->sync();
}

Result<> SessionWriter::writable() const {
    if (closed_) return fail(Errc::closed, "the session is closed");
    if (!is_writer()) return fail(Errc::permission_denied, "only the owner node writes this session");
    return {};
}

Result<> SessionWriter::store(const core::Patch& patch) {
    if (auto c = dom_.check(patch); !c) return c;
    if (journal_)
        if (auto ok = journal_->append(patch); !ok) return fail(Errc::io, "journal write failed: " + ok.error().msg);
    (void)dom_.apply(patch); // checked above
    // The patch is durable; a failed snapshot only costs replay time on the next open.
    if (journal_ && journal_->snapshot_every && dom_.seq() % journal_->snapshot_every == 0)
        (void)journal_->snapshot(dom_);
    return {};
}

std::optional<core::Patch> SessionWriter::publish(core::Patch patch, bool keep) {
    if (subs_.empty()) return keep ? std::optional(std::move(patch)) : std::nullopt;
    auto shared = std::make_shared<core::Patch>(std::move(patch));
    std::shared_ptr<const core::Patch> view = shared;
    std::erase_if(subs_, [&](const auto& queue) { return !push(*queue, view); });
    view.reset();
    if (!keep) return std::nullopt;
    if (shared.use_count() == 1) return std::move(*shared);
    return *shared;
}

// ---------------------------------------------------------------- bus

Result<std::shared_ptr<SessionWriter>> Bus::open(WriterConfig config) {
    std::scoped_lock lock(mutex_);
    if (sessions_.contains(config.session))
        return fail(Errc::already_exists, std::format("session {} is already open", config.session.as_str()));
    auto id = config.session;
    auto writer = std::make_shared<SessionWriter>(std::move(config));
    sessions_.emplace(std::move(id), writer);
    return writer;
}

std::shared_ptr<SessionWriter> Bus::get(std::string_view session) const {
    std::scoped_lock lock(mutex_);
    auto it = sessions_.find(session);
    return it == sessions_.end() ? nullptr : it->second;
}

std::vector<SessionId> Bus::ids() const {
    std::scoped_lock lock(mutex_);
    std::vector<SessionId> out;
    for (const auto& [id, _] : sessions_) out.push_back(id);
    return out;
}

std::shared_ptr<SessionWriter> Bus::close(std::string_view session) {
    std::shared_ptr<SessionWriter> writer;
    {
        std::scoped_lock lock(mutex_);
        auto it = sessions_.find(session);
        if (it == sessions_.end()) return nullptr;
        writer = std::move(it->second);
        sessions_.erase(it);
    }
    writer->close();
    return writer;
}

// ---------------------------------------------------------------- protobuf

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
                // Touch the list even when empty: an empty list must still set the oneof.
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

Bytes bytes_of(const google::protobuf::MessageLite& m) {
    const auto s = m.SerializeAsString();
    return {s.begin(), s.end()};
}

Result<core::Value> from_pb(const pb::Value& m) {
    switch (m.kind_case()) {
    case pb::Value::kB: return core::Value(m.b());
    case pb::Value::kI: return core::Value(std::int64_t{m.i()});
    case pb::Value::kF: return core::Value(m.f());
    case pb::Value::kS: return core::Value(m.s());
    case pb::Value::kRaw: return core::Value(core::Value::Bytes(m.raw().begin(), m.raw().end()));
    case pb::Value::kList: {
        core::Value::List items;
        for (const auto& item : m.list().items()) {
            auto v = from_pb(item);
            if (!v) return v;
            items.push_back(std::move(*v));
        }
        return core::Value(std::move(items));
    }
    // Journals written before the empty-list fix stored `[]` with no variant; nothing else could.
    default: return core::Value(core::Value::List{});
    }
}

Result<core::Attrs> attrs_from(const PbAttrs& attrs) {
    core::Attrs out;
    for (const auto& a : attrs) {
        auto v = from_pb(a.value());
        if (!v) return std::unexpected(v.error());
        if (!out.emplace(a.name(), std::move(*v)).second) return fail(Errc::parse, "attribute `" + a.name() + "` appears twice");
    }
    return out;
}

Result<core::ElementKind> kind_from(const std::string& kind) {
    if (auto k = core::parse<core::ElementKind>(kind)) return *k;
    return fail(Errc::parse, "unknown element kind `" + kind + "`");
}

template <class M>
Result<M> parse(std::span<const std::uint8_t> data) {
    M m;
    if (!m.ParseFromArray(data.data(), static_cast<int>(data.size()))) return fail(Errc::parse, "invalid " + m.GetTypeName());
    return m;
}

Result<core::Op> op_from(const pb::Patch& m) {
    const auto& o = m.op();
    switch (o.kind_case()) {
    case pb::Op::kInsert: {
        const auto& i = o.insert();
        auto kind = kind_from(i.kind());
        auto attrs = attrs_from(i.attrs());
        if (!kind || !attrs) return std::unexpected(kind ? attrs.error() : kind.error());
        return core::op::Insert{core::NodeId{i.parent()}, i.has_index() ? std::optional(i.index()) : std::nullopt, *kind,
                                std::move(*attrs), i.text()};
    }
    case pb::Op::kPut: {
        if (!o.put().has_value()) return core::op::Set{o.put().name(), std::nullopt};
        auto v = from_pb(o.put().value());
        if (!v) return std::unexpected(v.error());
        return core::op::Set{o.put().name(), std::move(*v)};
    }
    case pb::Op::kAppend: return core::op::Append{o.append().text()};
    case pb::Op::kRemove: return core::op::Remove{};
    default: return fail(Errc::parse, std::format("patch {} has no op", m.seq()));
    }
}

} // namespace

Bytes encode_patch(const core::Patch& patch) {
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
    return bytes_of(m);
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
    return bytes_of(m);
}

Result<core::Patch> decode_patch(std::span<const std::uint8_t> data) {
    auto m = parse<pb::Patch>(data);
    if (!m) return std::unexpected(m.error());
    auto op = op_from(*m);
    if (!op) return std::unexpected(op.error());
    return core::Patch{m->seq(), core::NodeId{m->node()}, m->ts(), std::move(*op)};
}

Result<core::Dom> decode_dom(std::span<const std::uint8_t> data) {
    auto m = parse<pb::Dom>(data);
    if (!m) return std::unexpected(m.error());
    std::vector<core::Node> nodes;
    nodes.reserve(m->nodes_size());
    for (const auto& n : m->nodes()) {
        auto kind = kind_from(n.kind());
        auto attrs = attrs_from(n.attrs());
        if (!kind || !attrs) return std::unexpected(kind ? attrs.error() : kind.error());
        std::vector<core::NodeId> children;
        for (auto c : n.children()) children.push_back(core::NodeId{c});
        nodes.push_back({core::NodeId{n.id()}, *kind, core::NodeId{n.parent()}, std::move(children), std::move(*attrs), n.text()});
    }
    return core::Dom::from_parts(std::move(nodes), core::NodeId{m->next_id()}, m->seq());
}

} // namespace loa::bus
