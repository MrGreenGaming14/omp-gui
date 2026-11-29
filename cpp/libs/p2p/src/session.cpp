// `omp/session/1`: local sessions as peers see them, filtered projections, remote mirrors and forks.

#include <algorithm>
#include <atomic>
#include <format>
#include <future>
#include <limits>

#include "loa/bus/bus.hpp"
#include "loa/bus/journal.hpp"
#include "loa/bus/store.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/time.hpp"
#include "wire.hpp"

namespace loa::p2p {
namespace json = runtime::json;
namespace attr = core::attr;
using core::Draft;
using core::ElementKind;
using runtime::time::now_ms;
using trust::Action;

// ---------------------------------------------------------------- local sessions

namespace {

std::string preview(const core::Dom& dom, core::NodeId turn) {
    std::string_view text;
    for (const auto& n : dom.descendants(turn))
        if (n.kind == ElementKind::Message && n.str_attr(attr::ROLE) == "user") {
            text = n.text;
            const auto first = text.find_first_not_of(" \t\n\r\f\v");
            text = first == std::string_view::npos ? std::string_view() : text.substr(first, text.find_last_not_of(" \t\n\r\f\v") - first + 1);
            break;
        }
    std::size_t chars = 0, end = 0;
    for (; end < text.size() && chars < PREVIEW_CHARS; ++chars) {
        const auto lead = static_cast<unsigned char>(text[end]);
        end += lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    }
    end = std::min(end, text.size());
    return std::string(text.substr(0, end)) + (end < text.size() ? "\u2026" : "");
}

} // namespace

std::optional<LocalSession> LocalSession::from_dom(const core::Dom& dom) {
    auto facts = trust::SessionFacts::from_dom(dom);
    const auto* root = dom.root();
    if (!facts || !root) return std::nullopt;
    LocalSession out{std::move(*facts), std::string(root->str_attr(attr::TITLE).value_or("")),
                     std::string(root->str_attr(attr::HARNESS).value_or("")), dom.seq(), {}};
    for (const auto* turn : dom.children_of_kind(root->id, ElementKind::Turn)) out.turns.push_back({turn->id, preview(dom, turn->id)});
    return out;
}

std::string LocalSession::label() const {
    if (!title.empty()) return title;
    if (!turns.empty() && !turns.front().preview.empty()) return turns.front().preview;
    return facts.id;
}

std::vector<LocalSession> BusSessions::sessions() const {
    std::vector<LocalSession> out;
    for (const auto& id : bus_->ids()) {
        auto writer = bus_->get(id.as_str());
        if (!writer || !writer->is_writer()) continue;
        if (auto session = writer->with_dom([](const core::Dom& dom) { return LocalSession::from_dom(dom); }))
            out.push_back(std::move(*session));
    }
    std::ranges::sort(out, [](const LocalSession& a, const LocalSession& b) {
        return a.facts.created_ms != b.facts.created_ms ? a.facts.created_ms > b.facts.created_ms : a.facts.id < b.facts.id;
    });
    return out;
}

std::shared_ptr<bus::SessionWriter> BusSessions::writer(std::string_view id) const {
    auto writer = bus_->get(id);
    return writer && writer->is_writer() ? writer : nullptr;
}

namespace {

// ---------------------------------------------------------------- drafts as JSON (the `Drive` payload)

constexpr std::array<std::string_view, 14> KIND_NAMES = {"Session", "Turn",    "Message", "Call",    "Input",
                                                          "Result",  "Usage",   "Decision", "Job",    "Todo",
                                                          "Surface", "Compaction", "Digest", "Ext"};

json::Value tagged(std::string_view tag, json::Value inner) { return json::Object{{std::string(tag), std::move(inner)}}; }

json::Value value_json(const core::Value& value) {
    return tagged(core::debug_name(value.type()), std::visit(
        [](const auto& v) -> json::Value {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, core::Value::Bytes> || std::is_same_v<V, core::Value::List>) {
                json::Array items;
                for (const auto& item : v) {
                    if constexpr (std::is_same_v<V, core::Value::Bytes>) items.emplace_back(std::int64_t{item});
                    else items.push_back(value_json(item));
                }
                return items;
            } else {
                return v;
            }
        },
        value.variant()));
}

json::Value draft_json(const Draft& draft) {
    return std::visit(
        [](const auto& d) -> json::Value {
            using D = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<D, Draft::Insert>) {
                json::Object attrs;
                for (const auto& [name, value] : d.attrs) attrs.emplace_back(name, value_json(value));
                return tagged("Insert", json::Object{{"parent", d.parent.value},
                                                     {"index", d.index ? json::Value(std::uint64_t{*d.index}) : json::Value()},
                                                     {"kind", std::string(KIND_NAMES[static_cast<std::size_t>(d.kind)])},
                                                     {"attrs", std::move(attrs)},
                                                     {"text", d.text}});
            } else if constexpr (std::is_same_v<D, Draft::Set>) {
                return tagged("Set", json::Object{{"node", d.node.value}, {"name", d.name},
                                                  {"value", d.value ? value_json(*d.value) : json::Value()}});
            } else if constexpr (std::is_same_v<D, Draft::Append>) {
                return tagged("Append", json::Object{{"node", d.node.value}, {"text", d.text}});
            } else {
                return tagged("Remove", json::Object{{"node", d.node.value}});
            }
        },
        draft.v);
}

[[noreturn]] void bad(std::string what) { raise(Errc::parse, std::move(what)); }

const std::pair<std::string, json::Value>& tag_of(const json::Value& value) {
    const auto* object = value.as_object();
    if (!object || object->size() != 1) bad("expected a tagged value");
    return object->front();
}

core::Value value_of(const json::Value& value) {
    const auto& [name, inner] = tag_of(value);
    if (name == "Bool" && inner.as_bool()) return core::Value(*inner.as_bool());
    if (name == "Int" && inner.as_i64()) return core::Value(*inner.as_i64());
    if (name == "Float" && inner.as_f64()) return core::Value(*inner.as_f64());
    if (name == "Str" && inner.as_string()) return core::Value(*inner.as_string());
    if ((name == "Bytes" || name == "List") && inner.as_array()) {
        core::Value::Bytes raw;
        core::Value::List items;
        for (const auto& item : *inner.as_array()) {
            if (name == "List") items.push_back(value_of(item));
            else if (const auto n = item.as_u64(); n && *n < 256) raw.push_back(static_cast<std::uint8_t>(*n));
            else bad("invalid byte");
        }
        return name == "List" ? core::Value(std::move(items)) : core::Value(std::move(raw));
    }
    bad("unknown variant `" + name + "`");
}

core::NodeId node_field(const json::Value& object, std::string_view field) {
    const auto* v = object.find(field);
    const auto n = v ? v->as_u64() : std::nullopt;
    if (!n) bad(std::format("missing or invalid field `{}`", field));
    return core::NodeId{*n};
}

std::string string_field(const json::Value& object, std::string_view field) {
    const auto* v = object.find(field);
    if (!v || !v->as_string()) bad(std::format("missing or invalid field `{}`", field));
    return *v->as_string();
}

Draft draft_of(const json::Value& value) {
    const auto& [name, body] = tag_of(value);
    if (name == "Insert") {
        Draft::Insert insert{node_field(body, "parent"), std::nullopt, ElementKind::Session, {}, string_field(body, "text")};
        if (const auto* index = body.find("index"); index && !index->is_null()) {
            const auto n = index->as_u64();
            if (!n || *n > UINT32_MAX) bad("invalid field `index`");
            insert.index = static_cast<std::uint32_t>(*n);
        }
        const auto kind = std::ranges::find(KIND_NAMES, string_field(body, "kind"));
        if (kind == KIND_NAMES.end()) bad("unknown element kind");
        insert.kind = static_cast<ElementKind>(kind - KIND_NAMES.begin());
        const auto* attrs = body.find("attrs");
        if (!attrs || !attrs->as_object()) bad("missing or invalid field `attrs`");
        for (const auto& [attr_name, v] : *attrs->as_object()) insert.attrs.insert_or_assign(attr_name, value_of(v));
        return Draft{std::move(insert)};
    }
    const auto node = node_field(body, "node");
    if (name == "Set") {
        std::optional<core::Value> v;
        if (const auto* raw = body.find("value"); raw && !raw->is_null()) v = value_of(*raw);
        return Draft{Draft::Set{node, string_field(body, "name"), std::move(v)}};
    }
    if (name == "Append") return Draft{Draft::Append{node, string_field(body, "text")}};
    if (name == "Remove") return Draft{Draft::Remove{node}};
    bad("unknown variant `" + name + "`");
}

// ---------------------------------------------------------------- projection: the owner's DOM as one peer may see it

template <class T, class E>
T applied(std::expected<T, E> r) {
    if (!r) raise(Errc::conflict, core::to_string(r.error()));
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}

bool root_attr_visible(std::string_view name, bool whole_session) {
    return name == attr::ID || name == attr::SCHEMA || name == attr::HARNESS || name == attr::NODE || name == attr::CREATED ||
           (whole_session && name == attr::TITLE);
}

core::Attrs root_attrs(const core::Attrs& attrs, bool whole) {
    core::Attrs out;
    for (const auto& [name, value] : attrs)
        if (root_attr_visible(name, whole)) out.insert_or_assign(name, value);
    return out;
}

// Filters the source session in order; source ids map to the ids the peer sees.
class Projection {
  public:
    Projection(NodeId peer, const GrantAccess& access) : peer_(peer), access_(&access) {}

    // The peer's view of `source`, as patches from 1.
    std::vector<core::Patch> seed(const core::Dom& source) {
        source_ = source;
        const bool whole = sees(std::nullopt);
        std::vector<core::Patch> patches;
        const auto* root = source.root();
        const std::int64_t ts = root ? root->int_attr(attr::CREATED).value_or(0) : 0;
        for (const auto& node : source.iter()) {
            Draft draft;
            if (node.kind == ElementKind::Session) {
                draft = Draft{Draft::Insert{core::NodeId::DOCUMENT, std::nullopt, node.kind, root_attrs(node.attrs, whole), {}}};
            } else {
                const auto parent = ids_.find(node.parent);
                if (parent == ids_.end() || !sees(node.id)) continue;
                draft = Draft{Draft::Insert{parent->second, std::nullopt, node.kind, node.attrs, node.text}};
            }
            auto patch = applied(visible_.commit(std::move(draft), ts));
            ids_.insert_or_assign(node.id, patch.node);
            patches.push_back(std::move(patch));
        }
        return patches;
    }

    [[nodiscard]] std::optional<core::NodeId> source_node(core::NodeId visible) const {
        for (const auto& [source, shown] : ids_)
            if (shown == visible) return source;
        return std::nullopt;
    }

    // A draft against the visible DOM, in the owner's ids; none when it names a hidden node.
    [[nodiscard]] std::optional<Draft> source_draft(Draft draft) const {
        if (auto* insert = std::get_if<Draft::Insert>(&draft.v)) {
            const auto parent = source_node(insert->parent);
            if (!parent) return std::nullopt;
            if (insert->index && *insert->index > 0) { // after the owner's copy of the visible sibling before it
                const auto* shown = visible_.get(insert->parent);
                const auto prev = shown && *insert->index - 1 < shown->children.size()
                                      ? source_node(shown->children[*insert->index - 1]) : std::nullopt;
                const auto* owner = source_.get(*parent);
                if (!prev || !owner) return std::nullopt;
                const auto it = std::ranges::find(owner->children, *prev);
                if (it == owner->children.end()) return std::nullopt;
                insert->index = static_cast<std::uint32_t>(it - owner->children.begin() + 1);
            }
            insert->parent = *parent;
            return draft;
        }
        auto& node = std::visit([](auto& d) -> core::NodeId& {
            if constexpr (requires { d.node; }) return d.node;
            else return d.parent;
        }, draft.v);
        const auto source = source_node(node);
        if (!source) return std::nullopt;
        node = *source;
        return draft;
    }

    // What `patch` of the owner changes in the peer's view; skipped ones still advance the sequence.
    std::optional<core::Patch> accept(const core::Patch& patch) {
        const bool is_remove = std::holds_alternative<core::op::Remove>(patch.op);
        std::vector<core::NodeId> removed;
        if (is_remove)
            for (const auto& node : source_.descendants(patch.node)) removed.push_back(node.id);
        const bool remove_allowed = is_remove && sees(patch.node);
        applied(source_.apply(patch));
        const auto old = ids_.find(patch.node);
        const bool old_visible = old != ids_.end();
        const bool allowed = remove_allowed || sees(patch.node);
        std::optional<core::Patch> out;
        const auto commit = [&](Draft draft) { out = applied(visible_.commit(std::move(draft), patch.ts)); };
        if (const auto* insert = std::get_if<core::op::Insert>(&patch.op)) {
            if (insert->kind == ElementKind::Session) {
                commit(Draft{Draft::Insert{core::NodeId::DOCUMENT, std::nullopt, insert->kind,
                                           root_attrs(insert->attrs, sees(std::nullopt)), {}}});
            } else {
                const auto parent = ids_.find(insert->parent);
                if (!allowed || parent == ids_.end()) return out;
                std::uint32_t preceding = 0;
                for (const auto* child : source_.children(insert->parent)) {
                    if (child->id == patch.node) break;
                    preceding += ids_.contains(child->id) ? 1 : 0;
                }
                commit(Draft{Draft::Insert{parent->second, preceding, insert->kind, insert->attrs, insert->text}});
            }
            ids_.insert_or_assign(patch.node, out->node);
        } else if (const auto* set = std::get_if<core::op::Set>(&patch.op)) {
            const auto* root = source_.root();
            const bool on_root = root && root->id == patch.node;
            if (old_visible && (on_root ? root_attr_visible(set->name, sees(std::nullopt)) : allowed))
                commit(Draft{Draft::Set{old->second, set->name, set->value}});
        } else if (const auto* append = std::get_if<core::op::Append>(&patch.op)) {
            if (allowed && old_visible) commit(Draft{Draft::Append{old->second, append->text}});
        } else if (old_visible) {
            const auto node = old->second;
            for (auto id : removed) ids_.erase(id);
            commit(Draft{Draft::Remove{node}});
        }
        return out;
    }

  private:
    [[nodiscard]] bool sees(std::optional<core::NodeId> node) const { return access_->allows_in(peer_, source_, Action::view, node); }

    NodeId peer_;
    const GrantAccess* access_;
    core::Dom source_, visible_;
    std::unordered_map<core::NodeId, core::NodeId> ids_;
};

// ---------------------------------------------------------------- owner side

pb::Frame refused(std::string error) { return wire::ack<pb::Frame>(std::move(error)); }

std::vector<std::string> action_names(const std::vector<Action>& actions) {
    std::vector<std::string> out;
    for (auto a : actions) out.emplace_back(trust::as_str(a));
    return out;
}

void prompted(Parts& parts, const NodeId& peer, const pb::Prompt& prompt) {
    auto writer = parts.sessions->writer(prompt.session());
    if (!writer) raise(Errc::rejected, "no such session");
    if (!writer->with_dom([&](const core::Dom& dom) { return parts.access->allows_in(peer, dom, Action::drive, std::nullopt); }))
        raise(Errc::rejected, "the grant does not allow driving this session");
    if (prompt.text().find_first_not_of(" \t\n\r\f\v") == std::string::npos) raise(Errc::rejected, "empty prompt");
    parts.emit(PromptRequested{peer, prompt.session(), prompt.text()});
}

void answered(Parts& parts, const NodeId& peer, const std::string& session, const Projection& projection,
              const bus::SessionWriter& writer, const pb::Answer& answer) {
    if (answer.session() != session) raise(Errc::rejected, "an answer on this stream must name its session");
    const auto decision = projection.source_node(core::NodeId{answer.decision()});
    if (!decision) raise(Errc::rejected, "the decision is outside the grant");
    const auto [allowed, waiting] = writer.with_dom([&](const core::Dom& dom) {
        const auto* node = dom.get(*decision);
        return std::pair{parts.access->allows_in(peer, dom, Action::drive, *decision),
                         node && node->kind == ElementKind::Decision &&
                             node->str_attr(attr::STATUS) == core::as_str(core::DecisionStatus::Waiting)};
    });
    if (!allowed) raise(Errc::rejected, "the grant does not allow answering this decision");
    if (!waiting) raise(Errc::rejected, "the decision is no longer waiting");
    parts.emit(AnswerRequested{peer, session, *decision, {answer.values().begin(), answer.values().end()},
                               answer.has_reason() ? std::optional(answer.reason()) : std::nullopt});
}

pb::Frame driven(Parts& parts, bus::SessionWriter& writer, const Projection& projection, const NodeId& peer,
                 const pb::Drive& drive) {
    pb::Frame out;
    auto* result = out.mutable_drive_result();
    auto source = guard([&] { return projection.source_draft(draft_of(must(json::parse(drive.draft())))); });
    if (!source || !*source) {
        result->set_error(source ? "the change names a node outside the grant" : source.error().msg);
        return out;
    }
    const auto target_node = target(**source);
    if (!writer.with_dom([&](const core::Dom& dom) { return parts.access->allows_in(peer, dom, Action::drive, target_node); })) {
        result->set_error("no drive grant on " + writer.session().str());
        return out;
    }
    auto patch = writer.request(trust::to_bus(peer), drive.base_seq(), std::move(**source), now_ms());
    if (patch) result->set_patch(wire::to_wire(*patch));
    else if (const auto* conflict = std::get_if<bus::request_error::Conflict>(&patch.error())) {
        result->set_conflict_current(conflict->actual);
        result->set_error("the session moved on");
    } else result->set_error(bus::to_string(patch.error()));
    return out;
}

// An acknowledgement of `run`, or its error as the refusal.
template <class F>
pb::Frame acked(F&& run) {
    auto done = guard(run);
    return wire::ack<pb::Frame>(done ? std::nullopt : std::optional(done.error().msg));
}

// Requests read off a subscription stream by their own thread.
struct Inbox {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<pb::Frame> requests;
    bool ended = false;

    void read(std::shared_ptr<RecvHalf> rx) {
        for (;;) {
            auto frame = wire::recv<pb::Frame>(*rx);
            if (!frame || !*frame) break;
            std::scoped_lock lock(mutex);
            requests.push_back(std::move(**frame));
            changed.notify_all();
        }
        std::scoped_lock lock(mutex);
        ended = true;
        changed.notify_all();
    }
};

// The next request a subscriber sent; none when it is gone, `nullopt` inside when none waits yet.
std::optional<std::optional<pb::Frame>> next_request(Inbox& inbox) {
    std::unique_lock lock(inbox.mutex);
    if (inbox.requests.empty() && !inbox.ended) {
        inbox.changed.wait_for(lock, std::chrono::milliseconds(5));
        return std::optional<pb::Frame>();
    }
    if (inbox.requests.empty()) return std::nullopt;
    auto request = std::move(inbox.requests.front());
    inbox.requests.pop_front();
    return std::optional(std::move(request));
}

pb::Frame handle(Parts& parts, const NodeId& peer, const std::string& session, const Projection& projection,
                 bus::SessionWriter& writer, const pb::Frame& request) {
    if (request.has_drive()) return driven(parts, writer, projection, peer, request.drive());
    if (request.has_prompt() && request.prompt().session() != session)
        return refused("a prompt on this stream must name its session");
    if (request.has_prompt()) return acked([&] { prompted(parts, peer, request.prompt()); });
    if (request.has_answer()) return acked([&] { answered(parts, peer, session, projection, writer, request.answer()); });
    return refused("not a request on a subscription");
}

bool readable(const GrantAccess& access, const NodeId& peer, const core::Dom& dom) {
    if (access.allows_in(peer, dom, Action::view, std::nullopt)) return true;
    return std::ranges::any_of(dom.iter(), [&](const auto& n) {
        return n.kind == ElementKind::Turn && access.allows_in(peer, dom, Action::view, n.id);
    });
}

void subscription(Parts& parts, const NodeId& peer, const std::string& session, Stream stream) {
    auto& tx = *stream.send;
    auto writer = parts.sessions->writer(session);
    if (!writer || !writer->is_writer()) return must(wire::send(tx, refused("no such session")));
    if (!writer->with_dom([&](const core::Dom& dom) { return readable(*parts.access, peer, dom); }))
        return must(wire::send(tx, refused("no view grant on " + session)));
    auto [dom, events] = writer->subscribe(bus::Policy::every_patch(4096));
    Projection projection(peer, *parts.access);
    pb::Frame seed;
    seed.mutable_seed()->set_source_seq(dom.seq());
    if (auto facts = trust::SessionFacts::from_dom(dom))
        for (const auto& name : action_names(parts.access->session_actions(peer, *facts))) seed.mutable_seed()->add_actions(name);
    for (const auto& patch : projection.seed(dom)) seed.mutable_seed()->add_patches(wire::to_wire(patch));
    must(wire::send(tx, seed));
    dom = core::Dom();
    auto inbox = std::make_shared<Inbox>();
    std::thread([inbox, rx = std::shared_ptr<RecvHalf>(std::move(stream.recv))] { inbox->read(rx); }).detach();
    std::optional<std::string> ended;
    while (!ended) {
        std::optional<pb::Frame> answer;
        if (auto event = events.try_recv()) {
            if (const auto* patch = std::get_if<bus::event::Patch>(&*event)) {
                if (parts.access->live(peer, now_ms()).empty()) {
                    ended = "the grant ended";
                    break;
                }
                const auto shown = projection.accept(*patch->patch);
                answer.emplace().mutable_update()->set_source_seq(patch->patch->seq);
                if (shown) answer->mutable_update()->set_patch(wire::to_wire(*shown));
            } else {
                ended = std::holds_alternative<bus::event::Lagged>(*event) ? "fell behind; open the session again"
                                                                           : "every_patch subscribers get single patches";
            }
        } else if (event.error() == bus::TryRecvError::Closed) {
            ended = "the session closed";
        } else {
            auto request = next_request(*inbox);
            if (!request) break;
            if (*request) answer = handle(parts, peer, session, projection, *writer, **request);
        }
        if (answer) must(wire::send(tx, *answer));
    }
    if (ended) (void)wire::send(tx, refused(*ended));
    (void)tx.shutdown();
}

std::vector<Action> wire_actions(const google::protobuf::RepeatedPtrField<std::string>& names) {
    std::vector<Action> out;
    for (const auto& name : names)
        if (auto action = trust::parse_action(name)) out.push_back(*action);
    return out;
}

pb::Frame visible_sessions(Parts& parts, const NodeId& peer) {
    pb::Frame out;
    auto* list = out.mutable_sessions();
    for (const auto& s : parts.sessions->sessions()) {
        const auto actions = parts.access->session_actions(peer, s.facts);
        const bool partial = actions.empty() && std::ranges::any_of(s.turns, [&](const LocalTurn& t) {
                                 return parts.access->allows(peer, trust::Request::turn(Action::view, s.facts, t.id));
                             });
        if (actions.empty() && !partial) continue;
        auto* entry = list->add_sessions();
        entry->set_id(s.facts.id);
        if (std::ranges::find(actions, Action::view) != actions.end()) entry->set_title(s.label());
        entry->set_harness(s.harness);
        entry->set_created_ms(s.facts.created_ms);
        for (const auto& name : action_names(actions)) entry->add_actions(name);
        entry->set_partial(partial);
        entry->set_last_seq(s.last_seq);
    }
    return out;
}

// Dials `peer`, sends `request` and proves this node's grants.
std::pair<Connection, Stream> request(Parts& parts, const NodeId& peer, const pb::Frame& request) {
    auto conn = must(parts.dial(peer, wire::SESSION));
    auto stream = must(conn->open_stream());
    must(wire::send(*stream.send, request));
    must(present(parts, peer, stream));
    return {std::move(conn), std::move(stream)};
}

pb::Frame once(Parts& parts, const NodeId& peer, const pb::Frame& frame) {
    auto [conn, stream] = request(parts, peer, frame);
    auto answer = wire::expect<pb::Frame>(*stream.recv);
    conn->close(0, "done");
    return must(std::move(answer));
}

// The mirror's journal: keeps every patch for forking.
class Recorder final : public bus::Persist {
  public:
    Recorder(std::shared_ptr<std::mutex> mutex, std::shared_ptr<std::vector<core::Patch>> patches)
        : mutex_(std::move(mutex)), patches_(std::move(patches)) {}
    std::expected<void, bus::PersistError> append(const core::Patch& patch) override {
        std::scoped_lock lock(*mutex_);
        patches_->push_back(patch);
        return {};
    }

  private:
    std::shared_ptr<std::mutex> mutex_;
    std::shared_ptr<std::vector<core::Patch>> patches_;
};

// Mirrors take no requests: the owner orders the session.
class Refuse final : public bus::Authorize {
  public:
    std::expected<void, bus::Denied> authorize(const bus::SessionId&, const bus::NodeKey&, const core::Draft&,
                                               const core::Dom&) const override {
        return std::unexpected(bus::Denied{"this node does not own the session"});
    }
};

} // namespace

Result<> serve_session(Parts& parts, const Connection& conn, Stream stream) {
    return guard([&] {
        const auto peer = conn->remote();
        const auto first = must(wire::expect<pb::Frame>(*stream.recv));
        must(challenge(parts, peer, stream));
        auto& tx = *stream.send;
        if (first.has_list()) return must(wire::send(tx, visible_sessions(parts, peer)));
        if (first.has_prompt()) return must(wire::send(tx, acked([&] { prompted(parts, peer, first.prompt()); })));
        if (first.has_subscribe()) return subscription(parts, peer, first.subscribe().session(), std::move(stream));
        must(wire::send(tx, refused("not a request")));
    });
}

Result<std::vector<RemoteSession>> session_list(Parts& parts, const NodeId& peer) {
    return guard([&] {
        pb::Frame frame;
        frame.mutable_list();
        const auto answer = once(parts, peer, frame);
        if (!answer.has_sessions()) raise(Errc::protocol, "expected the session list");
        std::vector<RemoteSession> out;
        for (const auto& e : answer.sessions().sessions())
            out.push_back({peer, e.id(), e.title(), e.harness(), e.created_ms(), wire_actions(e.actions()), e.partial(), e.last_seq()});
        return out;
    });
}

Result<> session_prompt(Parts& parts, const NodeId& peer, std::string_view session, std::string_view text) {
    return guard([&] {
        pb::Frame frame;
        frame.mutable_prompt()->set_session(std::string(session));
        frame.mutable_prompt()->set_text(std::string(text));
        once(parts, peer, frame);
    });
}

// ---------------------------------------------------------------- requester side: the live mirror

struct RemoteView::Shared {
    std::shared_ptr<std::mutex> patches_mutex = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<core::Patch>> patches = std::make_shared<std::vector<core::Patch>>();
    std::atomic<std::uint64_t> source_seq{0};
    Connection conn;
    std::mutex send_mutex;
    std::unique_ptr<SendHalf> send;
    std::mutex mutex;
    std::deque<std::shared_ptr<std::promise<Result<pb::Frame>>>> pending;
    std::optional<std::string> ended;
};

namespace {

// Applies the owner's updates (gaps refused) and hands answers to waiting calls, until the stream ends; why.
std::string follow(RemoteView::Shared& shared, RecvHalf& rx, bus::SessionWriter& mirror) {
    for (;;) {
        auto frame = wire::recv<pb::Frame>(rx);
        if (!frame) return frame.error().msg;
        if (!*frame || (*frame)->body_case() == pb::Frame::BODY_NOT_SET) return "the owner closed the session";
        auto& body = **frame;
        if (body.has_update()) {
            const auto seq = shared.source_seq.load();
            if (body.update().source_seq() != seq + 1)
                return std::format("patch {} is not next after {}", body.update().source_seq(), seq);
            if (body.update().has_patch()) {
                auto patch = wire::patch(body.update().patch());
                if (!patch) return patch.error().msg;
                if (auto r = mirror.replicate(std::move(*patch)); !r) return bus::to_string(r.error());
            }
            shared.source_seq.store(body.update().source_seq());
            continue;
        }
        std::shared_ptr<std::promise<Result<pb::Frame>>> waiter;
        {
            std::scoped_lock lock(shared.mutex);
            if (shared.pending.empty()) return "unexpected answer";
            waiter = std::move(shared.pending.front());
            shared.pending.pop_front();
        }
        if (body.has_ack() && !body.ack().error().empty()) waiter->set_value(fail(Errc::rejected, body.ack().error()));
        else waiter->set_value(std::move(body));
    }
}

void pump(std::shared_ptr<RemoteView::Shared> shared, std::unique_ptr<RecvHalf> rx, std::shared_ptr<bus::SessionWriter> mirror) {
    const auto reason = follow(*shared, *rx, *mirror);
    {
        std::scoped_lock lock(shared->mutex);
        shared->ended = reason;
        for (auto& waiter : shared->pending) waiter->set_value(fail(Errc::rejected, reason));
        shared->pending.clear();
    }
    mirror->close();
}

pb::Frame call(RemoteView::Shared& shared, const pb::Frame& frame) {
    auto waiter = std::make_shared<std::promise<Result<pb::Frame>>>();
    auto answer = waiter->get_future();
    {
        std::scoped_lock send_lock(shared.send_mutex);
        {
            std::scoped_lock lock(shared.mutex);
            if (shared.ended) raise(Errc::rejected, *shared.ended);
            shared.pending.push_back(waiter);
        }
        must(wire::send(*shared.send, frame));
    }
    return must(answer.get());
}

} // namespace

RemoteView::RemoteView(NodeId peer, std::string session, std::vector<Action> actions,
                       std::shared_ptr<bus::SessionWriter> writer, std::shared_ptr<Shared> shared)
    : peer_(peer), session_(std::move(session)), actions_(std::move(actions)), writer_(std::move(writer)),
      shared_(std::move(shared)) {}

RemoteView::~RemoteView() { shared_->conn->close(0, "closed"); }

bool RemoteView::can(Action action) const { return std::ranges::find(actions_, action) != actions_.end(); }

std::uint64_t RemoteView::source_seq() const { return shared_->source_seq.load(); }

std::optional<std::string> RemoteView::ended() const {
    std::scoped_lock lock(shared_->mutex);
    return shared_->ended;
}

std::vector<core::Patch> RemoteView::patches() const {
    std::scoped_lock lock(*shared_->patches_mutex);
    return *shared_->patches;
}

Result<DriveOutcome> RemoteView::drive(core::Draft draft, std::optional<std::uint64_t> base_seq) {
    return guard([&] {
        pb::Frame frame;
        auto* drive = frame.mutable_drive();
        drive->set_session(session_);
        drive->set_base_seq(base_seq.value_or(source_seq()));
        drive->set_draft(json::dump(draft_json(draft)));
        drive->set_ts(now_ms());
        const auto answer = call(*shared_, frame);
        if (!answer.has_drive_result()) raise(Errc::protocol, "expected a drive result");
        const auto& result = answer.drive_result();
        if (result.has_conflict_current()) return DriveOutcome{true, result.conflict_current()};
        if (!result.has_patch()) raise(Errc::rejected, result.error());
        return DriveOutcome{false, must(wire::patch(result.patch())).seq};
    });
}

Result<> RemoteView::prompt(std::string_view text) {
    return guard([&] {
        pb::Frame frame;
        frame.mutable_prompt()->set_session(session_);
        frame.mutable_prompt()->set_text(std::string(text));
        call(*shared_, frame);
    });
}

Result<> RemoteView::answer(core::NodeId decision, std::vector<std::string> values, std::optional<std::string> reason) {
    return guard([&] {
        pb::Frame frame;
        auto* answer = frame.mutable_answer();
        answer->set_session(session_);
        answer->set_decision(decision.value);
        for (auto& v : values) answer->add_values(std::move(v));
        if (reason) answer->set_reason(*reason);
        call(*shared_, frame);
    });
}

Result<std::unique_ptr<RemoteView>> session_open(Parts& parts, const NodeId& peer, std::string_view session) {
    return guard([&] {
        pb::Frame frame;
        frame.mutable_subscribe()->set_session(std::string(session));
        auto [conn, stream] = request(parts, peer, frame);
        const auto first = must(wire::expect<pb::Frame>(*stream.recv));
        if (!first.has_seed()) raise(Errc::protocol, "expected the session seed");
        auto shared = std::make_shared<RemoteView::Shared>();
        auto writer = std::make_shared<bus::SessionWriter>(bus::WriterConfig{
            bus::SessionId(session), trust::to_bus(peer), trust::to_bus(parts.key()), core::Dom(),
            std::make_unique<Recorder>(shared->patches_mutex, shared->patches), std::make_shared<Refuse>()});
        for (const auto& wire_patch : first.seed().patches())
            if (auto r = writer->replicate(must(wire::patch(wire_patch))); !r) raise(Errc::protocol, bus::to_string(r.error()));
        shared->source_seq.store(first.seed().source_seq());
        shared->conn = conn;
        shared->send = std::move(stream.send);
        std::thread(pump, shared, std::move(stream.recv), writer).detach();
        return std::make_unique<RemoteView>(peer, std::string(session), wire_actions(first.seed().actions()), std::move(writer),
                                            std::move(shared));
    });
}

// ---------------------------------------------------------------- forks

namespace {

// Replays `patches` into `journal`, then re-roots the session as a fork owned by `local_node`.
void build_fork(bus::Journal& journal, std::span<const core::Patch> patches, std::string_view new_id,
                std::string_view local_node) {
    const auto journaled = [](const auto& r) {
        if (!r) raise(Errc::io, bus::to_string(r.error()));
    };
    core::Dom dom;
    for (const auto& patch : patches) {
        applied(dom.apply(patch));
        journaled(journal.append(patch));
    }
    const auto* root = dom.root();
    if (!root) raise(Errc::unsupported, "session has no root");
    const auto root_id = root->id;
    const std::string source(root->str_attr(attr::ID).value_or(""));
    const auto forked_at = static_cast<std::int64_t>(std::min<std::uint64_t>(dom.seq(), std::numeric_limits<std::int64_t>::max()));
    Draft drafts[] = {Draft::set(root_id, std::string(attr::ID), core::Value(new_id)),
                      Draft::set(root_id, std::string(attr::PARENT_SESSION), core::Value(source)),
                      Draft::set(root_id, std::string(attr::FORKED_AT), core::Value(forked_at)),
                      Draft::set(root_id, std::string(attr::NODE), core::Value(local_node))};
    for (auto& draft : drafts) {
        const auto patch = applied(dom.commit(std::move(draft), now_ms()));
        journaled(journal.append_applied(patch, dom));
    }
    journaled(journal.write_snapshot(dom));
    journaled(journal.sync());
}

} // namespace

Result<> fork_into_store(const Parts& parts, std::span<const core::Patch> patches, std::string_view new_id) {
    const auto& store = *parts.config.sessions;
    auto created = store.create(new_id);
    if (!created) {
        const bool untouched = std::holds_alternative<bus::journal_error::InvalidSessionId>(created.error()) ||
                               std::holds_alternative<bus::journal_error::Exists>(created.error());
        if (!untouched) (void)store.remove(new_id);
        return fail(Errc::io, bus::to_string(created.error()));
    }
    auto built = guard([&] { build_fork(*created, patches, new_id, parts.key().to_string()); });
    { auto drop = std::move(*created); }
    if (!built) (void)store.remove(new_id);
    return built;
}

} // namespace loa::p2p
