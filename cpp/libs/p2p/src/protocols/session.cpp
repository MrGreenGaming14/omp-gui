#include "loa/p2p/protocols/session.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <format>
#include <future>
#include <mutex>
#include <thread>

#include "loa/bus/writer.hpp"
#include "loa/p2p/auth.hpp"
#include "loa/p2p/protocols/projection.hpp"
#include "loa/p2p/sessions.hpp"
#include "loa/runtime/time.hpp"

namespace loa::p2p {

namespace json = runtime::json;
using runtime::time::now_ms;
using trust::Action;
using K = NodeError::Kind;

namespace {

constexpr std::array<std::string_view, 14> KIND_NAMES = {"Session", "Turn",   "Message", "Call",    "Input",
                                                          "Result",  "Usage",  "Decision", "Job",    "Todo",
                                                          "Surface", "Compaction", "Digest", "Ext"};

json::Value tagged(std::string_view tag, json::Value inner) { return json::Object{{std::string(tag), std::move(inner)}}; }

json::Value value_to_json(const core::Value& value) {
    return std::visit(
        [](const auto& v) -> json::Value {
            using V = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<V, bool>) return tagged("Bool", v);
            else if constexpr (std::is_same_v<V, std::int64_t>) return tagged("Int", v);
            else if constexpr (std::is_same_v<V, double>) return tagged("Float", v);
            else if constexpr (std::is_same_v<V, std::string>) return tagged("Str", v);
            else if constexpr (std::is_same_v<V, core::Value::Bytes>) {
                json::Array bytes;
                for (auto b : v) bytes.emplace_back(std::int64_t{b});
                return tagged("Bytes", std::move(bytes));
            } else {
                json::Array items;
                for (const auto& item : v) items.push_back(value_to_json(item));
                return tagged("List", std::move(items));
            }
        },
        value.variant());
}

[[noreturn]] void bad(std::string what) { raise(K::decode, std::move(what)); }

const std::pair<std::string, json::Value>* tag_of(const json::Value& value) {
    const auto* object = value.as_object();
    return object && object->size() == 1 ? &object->front() : nullptr;
}

core::Value value_of(const json::Value& value) {
    const auto* tag = tag_of(value);
    if (!tag) bad("expected a tagged value");
    const auto& [name, inner] = *tag;
    if (name == "Bool" && inner.as_bool()) return core::Value(*inner.as_bool());
    if (name == "Int" && inner.as_i64()) return core::Value(*inner.as_i64());
    if (name == "Float" && inner.as_f64()) return core::Value(*inner.as_f64());
    if (name == "Str" && inner.as_string()) return core::Value(*inner.as_string());
    if (name == "Bytes" && inner.as_array()) {
        core::Value::Bytes bytes;
        for (const auto& b : *inner.as_array()) {
            auto n = b.as_u64();
            if (!n || *n > 255) bad("invalid byte");
            bytes.push_back(static_cast<std::uint8_t>(*n));
        }
        return core::Value(std::move(bytes));
    }
    if (name == "List" && inner.as_array()) {
        core::Value::List items;
        for (const auto& item : *inner.as_array()) items.push_back(value_of(item));
        return core::Value(std::move(items));
    }
    bad("unknown variant `" + name + "`");
}

core::NodeId node_field(const json::Value& object, std::string_view field) {
    const auto* v = object.find(field);
    auto n = v ? v->as_u64() : std::nullopt;
    if (!n) bad(std::format("missing or invalid field `{}`", field));
    return core::NodeId{*n};
}

std::string string_field(const json::Value& object, std::string_view field) {
    const auto* v = object.find(field);
    if (!v || !v->as_string()) bad(std::format("missing or invalid field `{}`", field));
    return *v->as_string();
}

core::Draft draft_of(const json::Value& value) {
    const auto* tag = tag_of(value);
    if (!tag || !tag->second.is_object()) bad("expected a tagged draft");
    const auto& [name, body] = *tag;
    if (name == "Insert") {
        core::Draft::Insert insert{node_field(body, "parent"), std::nullopt, core::ElementKind::Session, {}, {}};
        if (const auto* index = body.find("index"); index && !index->is_null()) {
            auto n = index->as_u64();
            if (!n || *n > UINT32_MAX) bad("invalid field `index`");
            insert.index = static_cast<std::uint32_t>(*n);
        }
        const auto kind = string_field(body, "kind");
        auto found = std::ranges::find(KIND_NAMES, kind);
        if (found == KIND_NAMES.end()) bad("unknown variant `" + kind + "`");
        insert.kind = static_cast<core::ElementKind>(found - KIND_NAMES.begin());
        const auto* attrs = body.find("attrs");
        if (!attrs || !attrs->as_object()) bad("missing or invalid field `attrs`");
        for (const auto& [attr, v] : *attrs->as_object()) insert.attrs.insert_or_assign(attr, value_of(v));
        insert.text = string_field(body, "text");
        return core::Draft{std::move(insert)};
    }
    const auto node = node_field(body, "node");
    if (name == "Set") {
        auto attr = string_field(body, "name");
        std::optional<core::Value> v;
        if (const auto* raw = body.find("value"); raw && !raw->is_null()) v = value_of(*raw);
        return core::Draft{core::Draft::Set{node, std::move(attr), std::move(v)}};
    }
    if (name == "Append") return core::Draft{core::Draft::Append{node, string_field(body, "text")}};
    if (name == "Remove") return core::Draft{core::Draft::Remove{node}};
    bad("unknown variant `" + name + "`");
}

} // namespace

json::Value draft_to_json(const core::Draft& draft) {
    return std::visit(
        [](const auto& d) -> json::Value {
            using D = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<D, core::Draft::Insert>) {
                json::Object attrs;
                for (const auto& [name, value] : d.attrs) attrs.emplace_back(name, value_to_json(value));
                return tagged("Insert", json::Object{
                                            {"parent", d.parent.value},
                                            {"index", d.index ? json::Value(std::uint64_t{*d.index}) : json::Value()},
                                            {"kind", std::string(KIND_NAMES[static_cast<std::size_t>(d.kind)])},
                                            {"attrs", std::move(attrs)},
                                            {"text", d.text},
                                        });
            } else if constexpr (std::is_same_v<D, core::Draft::Set>) {
                return tagged("Set", json::Object{{"node", d.node.value},
                                                  {"name", d.name},
                                                  {"value", d.value ? value_to_json(*d.value) : json::Value()}});
            } else if constexpr (std::is_same_v<D, core::Draft::Append>) {
                return tagged("Append", json::Object{{"node", d.node.value}, {"text", d.text}});
            } else {
                return tagged("Remove", json::Object{{"node", d.node.value}});
            }
        },
        draft.v);
}

Result<core::Draft> draft_from_json(const json::Value& value) {
    return guard([&] { return draft_of(value); });
}

namespace {

// Action names to actions, skipping unknown ones.
std::vector<Action> wire_actions(const std::vector<std::string>& names) {
    std::vector<Action> out;
    for (const auto& name : names)
        if (auto action = trust::parse_action(name)) out.push_back(*action);
    return out;
}

std::vector<std::string> action_names(const std::vector<Action>& actions) {
    std::vector<std::string> out;
    for (auto a : actions) out.emplace_back(trust::as_str(a));
    return out;
}

void send_body(SendHalf& tx, wire::Body body) { must(wire::send(tx, wire::Frame{std::move(body)})); }

wire::Body refused(std::string error) { return wire::Ack{std::move(error)}; }

// An acknowledgement of `run`, or its error as the refusal.
template <class F>
wire::Body ack(F&& run) {
    auto done = guard(run);
    return refused(done ? std::string() : done.error().to_string());
}

void refuse(std::string why) { raise(K::refused, std::move(why)); }

void prompted(NodeHost& host, const NodeId& peer, wire::Prompt prompt) {
    auto writer = host.local_sessions().writer(prompt.session);
    if (!writer) refuse("no such session");
    auto& access = *host.grants().access;
    const auto key = trust::to_bus(peer);
    if (!writer->with_dom([&](const core::Dom& dom) { return access.allows_in(key, dom, Action::drive, std::nullopt); }))
        refuse("the grant does not allow driving this session");
    if (prompt.text.find_first_not_of(" \t\n\r\f\v") == std::string::npos) refuse("empty prompt");
    host.prompt_requested({peer, std::move(prompt.session), std::move(prompt.text)});
}

void answered(NodeHost& host, const NodeId& peer, const std::string& session, const Projection& projection,
              const bus::SessionWriter& writer, wire::Answer answer) {
    if (answer.session != session) refuse("an answer on this stream must name its session");
    auto decision = projection.source_node(core::NodeId{answer.decision});
    if (!decision) refuse("the decision is outside the grant");
    auto& access = *host.grants().access;
    const auto key = trust::to_bus(peer);
    auto [allowed, waiting] = writer.with_dom([&](const core::Dom& dom) {
        const auto* node = dom.get(*decision);
        const bool waiting = node && node->kind == core::ElementKind::Decision &&
                             node->str_attr(core::attr::STATUS) == core::as_str(core::DecisionStatus::Waiting);
        return std::pair{access.allows_in(key, dom, Action::drive, *decision), waiting};
    });
    if (!allowed) refuse("the grant does not allow answering this decision");
    if (!waiting) refuse("the decision is no longer waiting");
    host.answer_requested({peer, session, *decision, std::move(answer.values), std::move(answer.reason)});
}

wire::DriveResult driven(bus::SessionWriter& writer, const Projection& projection, const Access& access,
                         const bus::NodeKey& peer, const wire::Drive& drive) {
    auto failed = [](std::string error) { return wire::DriveResult{std::nullopt, std::nullopt, std::move(error)}; };
    auto parsed = json::parse(std::string_view(reinterpret_cast<const char*>(drive.draft.data()), drive.draft.size()));
    if (!parsed) return failed(parsed.error().message());
    auto draft = draft_from_json(*parsed);
    if (!draft) return failed(draft.error().message());
    auto source = projection.source_draft(std::move(*draft));
    if (!source) return failed("the change names a node outside the grant");
    if (!writer.with_dom([&](const core::Dom& dom) { return access.allows(peer, dom, Action::drive, target(*source)); }))
        return failed("no drive grant on " + writer.session().str());
    auto patch = writer.request(peer, drive.base_seq, std::move(*source), now_ms());
    if (patch) return {wire::to_wire(*patch), std::nullopt, {}};
    if (const auto* conflict = std::get_if<bus::request_error::Conflict>(&patch.error()))
        return {std::nullopt, conflict->actual, "the session moved on"};
    return failed(bus::to_string(patch.error()));
}

// Requests read off a subscription stream by their own thread.
struct Inbox {
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<wire::Body> requests;
    bool ended = false;

    void read(std::shared_ptr<RecvHalf> rx) {
        while (true) {
            auto frame = wire::recv<wire::Frame>(*rx);
            if (!frame || !*frame || !(*frame)->body) break;
            std::scoped_lock lock(mutex);
            requests.push_back(std::move(*(*frame)->body));
            changed.notify_all();
        }
        std::scoped_lock lock(mutex);
        ended = true;
        changed.notify_all();
    }
};

void subscription(NodeHost& host, const NodeId& peer, const wire::Subscribe& subscribe, Stream stream) {
    auto& tx = *stream.send;
    auto access = host.grants().access;
    const auto key = trust::to_bus(peer);
    auto writer = host.local_sessions().writer(subscribe.session);
    if (!writer || !writer->is_writer()) return send_body(tx, refused("no such session"));
    const bool readable = writer->with_dom([&](const core::Dom& dom) {
        if (access->allows_in(key, dom, Action::view, std::nullopt)) return true;
        for (const auto& n : dom.iter())
            if (n.kind == core::ElementKind::Turn && access->allows_in(key, dom, Action::view, n.id)) return true;
        return false;
    });
    if (!readable) return send_body(tx, refused("no view grant on " + subscribe.session));

    auto [dom, events] = writer->subscribe(bus::Policy::every_patch(SUBSCRIBER_QUEUE));
    std::vector<Action> actions;
    if (auto facts = trust::SessionFacts::from_dom(dom)) actions = access->session_actions(key, *facts);
    auto [projection, seed] = must(Projection::seeded(key, dom, *access));
    wire::Seed message{dom.seq(), {}, action_names(actions)};
    for (const auto& patch : seed) message.patches.push_back(wire::to_wire(patch));
    send_body(tx, std::move(message));
    dom = core::Dom();

    auto inbox = std::make_shared<Inbox>();
    std::thread([inbox, rx = std::shared_ptr<RecvHalf>(std::move(stream.recv))] { inbox->read(rx); }).detach();

    std::optional<std::string> ended;
    while (!ended) {
        std::optional<wire::Body> answer;
        if (auto event = events.try_recv()) {
            if (auto* patch = std::get_if<bus::event::Patch>(&*event)) {
                if (access->live_grants(key, now_ms()).empty()) {
                    ended = "the grant ended";
                    break;
                }
                auto update = must(projection.accept(*patch->patch, *access));
                answer = wire::WireUpdate{update.source_seq,
                                          update.patch ? std::optional(wire::to_wire(*update.patch)) : std::nullopt};
            } else if (std::holds_alternative<bus::event::Lagged>(*event)) {
                ended = "fell behind; open the session again";
            } else {
                ended = "every_patch subscribers get single patches";
            }
        } else if (event.error() == bus::TryRecvError::Closed) {
            ended = "the session closed";
        } else {
            std::unique_lock lock(inbox->mutex);
            if (inbox->requests.empty() && !inbox->ended) {
                inbox->changed.wait_for(lock, std::chrono::milliseconds(5));
                continue;
            }
            if (inbox->requests.empty()) break;
            auto request = std::move(inbox->requests.front());
            inbox->requests.pop_front();
            lock.unlock();
            if (auto* drive = std::get_if<wire::Drive>(&request))
                answer = driven(*writer, projection, *access, key, *drive);
            else if (auto* prompt = std::get_if<wire::Prompt>(&request))
                answer = prompt->session != subscribe.session
                             ? refused("a prompt on this stream must name its session")
                             : ack([&] { prompted(host, peer, std::move(*prompt)); });
            else if (auto* reply = std::get_if<wire::Answer>(&request))
                answer = ack([&] { answered(host, peer, subscribe.session, projection, *writer, std::move(*reply)); });
            else answer = refused("not a request on a subscription");
        }
        if (answer) send_body(tx, std::move(*answer));
    }
    if (ended) (void)wire::send(tx, wire::Frame{refused(*ended)});
    (void)tx.shutdown();
}

// Dials `peer`, sends `body` and proves this node's grants.
std::pair<Connection, Stream> request(NodeHost& host, const NodeId& peer, wire::Body body) {
    auto conn = must(host.dial(peer, wire::SESSION));
    auto stream = must(conn->open_stream());
    send_body(*stream.send, std::move(body));
    must(host.grants().present(peer, stream));
    return {std::move(conn), std::move(stream)};
}

std::optional<wire::Body> once(NodeHost& host, const NodeId& peer, wire::Body body) {
    auto [conn, stream] = request(host, peer, std::move(body));
    auto answer = wire::expect<wire::Frame>(*stream.recv);
    conn->close(0, "done");
    return must(std::move(answer)).body;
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

} // namespace

struct RemoteView::Shared {
    std::shared_ptr<std::mutex> patches_mutex = std::make_shared<std::mutex>();
    std::shared_ptr<std::vector<core::Patch>> patches = std::make_shared<std::vector<core::Patch>>();
    std::atomic<std::uint64_t> source_seq{0};
    std::mutex send_mutex;
    std::unique_ptr<SendHalf> send;
    std::mutex mutex;
    std::deque<std::shared_ptr<std::promise<Result<wire::Body>>>> pending;
    std::optional<std::string> ended;
};

namespace {

// Applies the owner's updates and hands answers to waiting calls, until the stream ends; why it ended.
std::string follow(RemoteView::Shared& shared, RecvHalf& rx, Mirror& mirror) {
    while (true) {
        auto frame = wire::recv<wire::Frame>(rx);
        if (!frame) return frame.error().to_string();
        if (!*frame || !(*frame)->body) return "the owner closed the session";
        auto body = std::move(*(*frame)->body);
        if (auto* update = std::get_if<wire::WireUpdate>(&body)) {
            auto applied = guard([&] {
                std::optional<core::Patch> patch;
                if (update->patch) patch = std::move(must(wire::patches(std::span(&*update->patch, 1))).front());
                must(mirror.receive(Update{update->source_seq, std::move(patch)}));
            });
            if (!applied) return applied.error().to_string();
            shared.source_seq.store(mirror.source_seq(), std::memory_order_release);
            continue;
        }
        auto answer = wire::into_ack(wire::Frame{std::move(body)});
        std::shared_ptr<std::promise<Result<wire::Body>>> waiter;
        {
            std::scoped_lock lock(shared.mutex);
            if (!shared.pending.empty()) {
                waiter = std::move(shared.pending.front());
                shared.pending.pop_front();
            }
        }
        if (!waiter) return answer ? "unexpected answer" : answer.error().to_string();
        waiter->set_value(std::move(answer).transform([](wire::Frame f) { return std::move(*f.body); }));
    }
}

void pump(std::shared_ptr<RemoteView::Shared> shared, std::unique_ptr<RecvHalf> rx, Mirror mirror) {
    const auto reason = follow(*shared, *rx, mirror);
    {
        std::scoped_lock lock(shared->mutex);
        shared->ended = reason;
        for (auto& waiter : shared->pending) waiter->set_value(fail(K::refused, reason));
        shared->pending.clear();
    }
    mirror.writer()->close();
}

} // namespace

RemoteView::~RemoteView() { conn_->close(0, "closed"); }

bool RemoteView::can(Action action) const { return std::ranges::find(actions_, action) != actions_.end(); }

std::uint64_t RemoteView::source_seq() const { return shared_->source_seq.load(std::memory_order_acquire); }

std::optional<std::string> RemoteView::ended() const {
    std::scoped_lock lock(shared_->mutex);
    return shared_->ended;
}

std::vector<core::Patch> RemoteView::patches() const {
    std::scoped_lock lock(*shared_->patches_mutex);
    return *shared_->patches;
}

wire::Body RemoteView::call(wire::Body body) {
    auto waiter = std::make_shared<std::promise<Result<wire::Body>>>();
    auto answer = waiter->get_future();
    {
        std::scoped_lock send_lock(shared_->send_mutex);
        {
            std::scoped_lock lock(shared_->mutex);
            if (shared_->ended) raise(K::refused, *shared_->ended);
            shared_->pending.push_back(waiter);
        }
        send_body(*shared_->send, std::move(body));
    }
    return must(answer.get());
}

Result<DriveOutcome> RemoteView::drive_at(std::uint64_t base_seq, core::Draft draft) {
    return guard([&]() -> DriveOutcome {
        const auto text = json::dump(draft_to_json(draft));
        auto answer = call(wire::Drive{session_, base_seq, Bytes(text.begin(), text.end()), now_ms()});
        auto* result = std::get_if<wire::DriveResult>(&answer);
        if (!result) raise(K::protocol, "expected a drive result");
        if (result->conflict_current) return drive_outcome::Conflict{*result->conflict_current};
        if (!result->patch) raise(K::refused, result->error);
        return drive_outcome::Applied{must(wire::patches(std::span(&*result->patch, 1))).front().seq};
    });
}

Result<> RemoteView::prompt(std::string_view text) {
    return guard([&] { call(wire::Prompt{session_, std::string(text)}); });
}

Result<> RemoteView::answer(core::NodeId decision, std::vector<std::string> values, std::optional<std::string> reason) {
    return guard([&] { call(wire::Answer{session_, decision.value, std::move(values), std::move(reason)}); });
}

namespace session {

namespace {

// The entries `peer`'s live grants reach, with partial ones for turn grants.
std::vector<wire::SessionEntry> visible(NodeHost& host, const NodeId& peer) {
    auto& access = *host.grants().access;
    const auto key = trust::to_bus(peer);
    std::vector<wire::SessionEntry> out;
    for (auto& s : host.local_sessions().sessions()) {
        auto actions = access.session_actions(key, s.facts);
        const bool partial = actions.empty() && std::ranges::any_of(s.turns, [&](const LocalTurn& t) {
                                 return access.turn_visible(key, s.facts, t.id);
                             });
        if (actions.empty() && !partial) continue;
        const bool view = std::ranges::find(actions, Action::view) != actions.end();
        out.push_back(wire::SessionEntry{.id = s.facts.id,
                                         .title = view ? s.label() : std::string(),
                                         .harness = s.harness,
                                         .created_ms = s.facts.created_ms,
                                         .actions = action_names(actions),
                                         .partial = partial,
                                         .last_seq = s.last_seq});
    }
    return out;
}

} // namespace

Result<> serve(NodeHost& host, const Connection& conn, Stream stream) {
    return guard([&] {
        const auto peer = conn->remote();
        auto first = must(wire::expect<wire::Frame>(*stream.recv));
        must(host.grants().challenge(peer, stream));
        auto& tx = *stream.send;
        if (!first.body) return send_body(tx, refused("not a request"));
        auto& body = *first.body;
        if (std::holds_alternative<wire::ListSessions>(body)) return send_body(tx, wire::SessionList{visible(host, peer)});
        if (auto* prompt = std::get_if<wire::Prompt>(&body))
            return send_body(tx, ack([&] { prompted(host, peer, std::move(*prompt)); }));
        if (auto* subscribe = std::get_if<wire::Subscribe>(&body)) {
            auto request = std::move(*subscribe);
            return subscription(host, peer, request, std::move(stream));
        }
        send_body(tx, refused("not a request"));
    });
}

Result<std::vector<RemoteSession>> list(NodeHost& host, const NodeId& peer) {
    return guard([&] {
        auto answer = once(host, peer, wire::ListSessions{});
        auto* sessions = answer ? std::get_if<wire::SessionList>(&*answer) : nullptr;
        if (!sessions) raise(K::protocol, "expected the session list");
        std::vector<RemoteSession> out;
        for (auto& entry : sessions->sessions)
            out.push_back(RemoteSession{.peer = peer,
                                        .id = std::move(entry.id),
                                        .title = std::move(entry.title),
                                        .harness = std::move(entry.harness),
                                        .created_ms = entry.created_ms,
                                        .actions = wire_actions(entry.actions),
                                        .partial = entry.partial,
                                        .last_seq = entry.last_seq});
        return out;
    });
}

Result<> prompt(NodeHost& host, const NodeId& peer, std::string_view session, std::string_view text) {
    return guard([&] { once(host, peer, wire::Prompt{std::string(session), std::string(text)}); });
}

Result<std::unique_ptr<RemoteView>> open(NodeHost& host, const NodeId& peer, std::string_view session) {
    return guard([&] {
        auto [conn, stream] = request(host, peer, wire::Subscribe{std::string(session), 0});
        auto first = must(wire::expect<wire::Frame>(*stream.recv));
        auto* seed = first.body ? std::get_if<wire::Seed>(&*first.body) : nullptr;
        if (!seed) raise(K::protocol, "expected the session seed");
        auto shared = std::make_shared<RemoteView::Shared>();
        bus::WriterConfig config{bus::SessionId(session), trust::to_bus(peer), trust::to_bus(host.key()), core::Dom(),
                                 std::make_unique<Recorder>(shared->patches_mutex, shared->patches),
                                 std::make_shared<Refuse>()};
        auto writer = std::make_shared<bus::SessionWriter>(std::move(config));
        auto mirror = must(Mirror::seeded(writer, seed->source_seq, must(wire::patches(seed->patches))));
        shared->source_seq.store(seed->source_seq);
        shared->send = std::move(stream.send);
        std::thread(pump, shared, std::move(stream.recv), std::move(mirror)).detach();
        return std::unique_ptr<RemoteView>(new RemoteView(peer, std::string(session), wire_actions(seed->actions),
                                                          std::move(writer), std::move(shared), std::move(conn)));
    });
}

} // namespace session
} // namespace loa::p2p
