#include <cmath>
#include <fstream>
#include <limits>
#include <iterator>

#include "../kit.hpp"
#include "loa/core/base64.hpp"
#include "loa/runtime/log.hpp"
#include "transport.hpp"

namespace loa::harness {

namespace json = runtime::json;
using contracts::SessionState;

namespace {

// Whether the dialect's caps allow `command`.
bool allowed(const contracts::Caps& caps, const contracts::Command& command) {
    return std::visit(
        [&](const auto& c) {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, contracts::Interrupt>) return caps.interrupt;
            else if constexpr (std::is_same_v<T, contracts::Answer>) return caps.answer;
            else if constexpr (std::is_same_v<T, contracts::SetModel>) return caps.set_model;
            else if constexpr (std::is_same_v<T, contracts::SetMode>) return caps.set_mode;
            else if constexpr (std::is_same_v<T, contracts::SetEffort>) return caps.set_effort;
            else if constexpr (std::is_same_v<T, contracts::Compact>) return caps.compact;
            else if constexpr (std::is_same_v<T, contracts::SubagentSend>) return caps.subagents;
            else return true;
        },
        command);
}

constexpr std::string_view COMMAND_NAMES[] = {"prompts",   "interrupts",          "answers",   "set_model",
                                              "set_mode",  "set_effort",          "compact",   "messaging subagents"};

} // namespace

Engine::Engine(const Harness& harness, contracts::SessionConfig config, core::PatchSink& sink)
    : harness_(harness.meta.id), config_(std::move(config)), sink_(sink), dialect_(harness.dialect()) {}

Result<std::unique_ptr<Engine>> Engine::start(const Harness& harness, contracts::SessionConfig config,
                                              contracts::Mode mode, core::PatchSink& sink, const core::Dom& dom) {
    std::unique_ptr<Engine> engine(new Engine(harness, std::move(config), sink));
    Engine& e = *engine;
    auto launch = e.dialect_.launch(e.config_, mode, dom);
    if (!launch) return std::unexpected(launch.error());
    e.transport_ = std::make_unique<Transport>(std::move(*launch), e.dialect_.framing,
                                               [&e](std::optional<Json> frame, const Error* closed) { e.inbound(std::move(frame), closed); });
    if (auto ok = e.transport_->start(); !ok) return std::unexpected(ok.error());
    e.decoder_ = std::jthread([&e] { e.run_decoder(); });
    std::scoped_lock lock(e.dialect_mutex_);
    if (auto ok = e.dialect_.open(e, mode, dom); !ok) {
        e.shutdown();
        return std::unexpected(ok.error());
    }
    e.sync_state();
    return engine;
}

Engine::~Engine() { shutdown(); }

void Engine::inbound(std::optional<Json> frame, const Error* closed) {
    {
        std::scoped_lock lock(state_mutex_);
        queue_.emplace_back(std::move(frame), closed ? std::optional(*closed) : std::nullopt);
    }
    queue_cv_.notify_all();
}

void Engine::run_decoder() {
    for (;;) {
        std::pair<std::optional<Json>, std::optional<Error>> item;
        {
            std::unique_lock lock(state_mutex_);
            queue_cv_.wait(lock, [&] { return !queue_.empty() || stopping_; });
            if (queue_.empty()) return;
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        std::scoped_lock lock(dialect_mutex_);
        if (item.second) {
            if (dialect_.closed) dialect_.closed(*this, *item.second);
            std::scoped_lock state_lock(state_mutex_);
            gone_ = true;
        } else if (dialect_.decode) {
            dialect_.decode(*this, std::move(*item.first));
        }
        sync_state();
    }
}

void Engine::sync_state() {
    {
        std::scoped_lock lock(state_mutex_);
        state_ = gone_ || stopping_ ? SessionState::Closed : dialect_.state ? dialect_.state() : SessionState::Idle;
    }
    state_cv_.notify_all();
}

SessionState Engine::state() const {
    std::scoped_lock lock(state_mutex_);
    return state_;
}

Result<> Engine::send(contracts::Command command) {
    if (!allowed(dialect_.caps, command)) return kit::unsupported(harness_, COMMAND_NAMES[command.index()]);
    const auto now = state();
    if (now == SessionState::Closed) return kit::closed();
    if (std::holds_alternative<contracts::Prompt>(command) && now != SessionState::Idle && !dialect_.caps.queue)
        return kit::busy();
    std::scoped_lock lock(dialect_mutex_);
    auto ok = dialect_.send(*this, command);
    sync_state();
    return ok;
}

Result<std::vector<contracts::HarnessModel>> Engine::models() {
    if (!dialect_.caps.list_models || !dialect_.models) return kit::unsupported(harness_, "listing models");
    std::scoped_lock lock(dialect_mutex_);
    return dialect_.models(*this);
}

Result<contracts::SubagentTranscript> Engine::subagent(const std::string& id) {
    if (!dialect_.caps.subagents || !dialect_.subagent) return kit::unsupported(harness_, "reading subagent conversations");
    std::scoped_lock lock(dialect_mutex_);
    return dialect_.subagent(*this, id);
}

Result<> Engine::wait_idle(std::optional<ms> timeout) {
    std::unique_lock lock(state_mutex_);
    auto settled = [&] { return state_ == SessionState::Idle || state_ == SessionState::Closed; };
    if (!timeout) state_cv_.wait(lock, settled);
    else if (!state_cv_.wait_for(lock, *timeout, settled)) return fail(Errc::timeout, "the turn is still running");
    if (state_ == SessionState::Closed) return kit::closed();
    return {};
}

void Engine::shutdown() {
    {
        std::scoped_lock lock(state_mutex_);
        if (stopping_) return;
    }
    {
        std::scoped_lock lock(dialect_mutex_);
        if (dialect_.stop && transport_) dialect_.stop(*this);
    }
    {
        std::scoped_lock lock(state_mutex_);
        stopping_ = true;
    }
    if (transport_) transport_->stop(ms(3000));
    queue_cv_.notify_all();
    decoder_ = {};
    jobs_.clear();
    sync_state();
}

Result<Json> Engine::request(std::string_view method, Json params, ms timeout) {
    return transport_->request(method, std::move(params), timeout);
}

Result<> Engine::notify(std::string_view method, Json params) {
    Json frame = json::Object{{"method", method}};
    if (!params.is_null()) frame.set("params", std::move(params));
    if (dialect_.framing.jsonrpc_header) frame.set("jsonrpc", "2.0");
    return write(frame);
}

Result<> Engine::respond(const Json& id, Result<Json> result) {
    Json frame = json::Object{{"id", id}};
    if (result) frame.set("result", std::move(*result));
    else frame.set("error", json::Object{{"code", -32603}, {"message", result.error().msg}});
    if (dialect_.framing.jsonrpc_header) frame.set("jsonrpc", "2.0");
    return write(frame);
}

std::string Engine::next_request_id() const { return transport_->next_id(); }

Result<> Engine::write(const Json& frame) { return transport_->write(frame); }

Result<Json> Engine::http(std::string_view method, std::string_view path, const Json* body) {
    return transport_->http(method, path, body);
}

void Engine::listen(std::string path) { transport_->listen(std::move(path)); }

void Engine::spawn(std::function<void()> job) { jobs_.emplace_back(std::move(job)); }

void Engine::locked(const std::function<void()>& f) {
    std::scoped_lock lock(dialect_mutex_);
    f();
    sync_state();
}

// ---------------------------------------------------------------- kit

namespace kit {

std::optional<std::string> read_base64(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    const std::string bytes(std::istreambuf_iterator<char>{file}, {});
    return core::base64::encode(std::span(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

std::string utf8_lossy(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        const std::size_t need = c < 0x80 ? 0 : c >= 0xC2 && c <= 0xDF ? 1 : c >= 0xE0 && c <= 0xEF ? 2 : c >= 0xF0 && c <= 0xF4 ? 3 : 99;
        std::size_t len = 1;
        while (need != 99 && len <= need && i + len < s.size() && (static_cast<unsigned char>(s[i + len]) & 0xC0) == 0x80) ++len;
        if (need != 99 && len == need + 1) out.append(s.substr(i, len));
        else out.append("\xEF\xBF\xBD");
        i += need == 99 ? 1 : len;
    }
    return out;
}

void jx::sort_json(J& value) {
    if (auto* object = value.as_object()) {
        for (auto& [_, child] : *object) sort_json(child);
        std::ranges::sort(*object, {}, [](const auto& p) -> const std::string& { return p.first; });
    } else if (auto* array = value.as_array()) {
        for (auto& child : *array) sort_json(child);
    }
}

namespace {
std::string unescape(std::string_view token) {
    std::string out;
    for (std::size_t i = 0; i < token.size(); ++i) {
        if (token[i] == '~' && i + 1 < token.size() && (token[i + 1] == '0' || token[i + 1] == '1')) out += token[++i] == '0' ? '~' : '/';
        else out += token[i];
    }
    return out;
}
} // namespace

const jx::J* jx::at(const J& value, std::string_view pointer) {
    if (pointer.empty()) return &value;
    if (pointer.front() != '/') return nullptr;
    const J* current = &value;
    for (std::size_t pos = 1;;) {
        const auto end = pointer.find('/', pos);
        const auto key = unescape(pointer.substr(pos, end == std::string_view::npos ? end : end - pos));
        if (current->as_object()) current = current->find(key);
        else if (auto* array = current->as_array()) {
            if (key.empty() || (key.size() > 1 && key.front() == '0')) return nullptr;
            std::size_t index = 0;
            for (char c : key) {
                if (c < '0' || c > '9' || index > (std::numeric_limits<std::size_t>::max() - (c - '0')) / 10) return nullptr;
                index = index * 10 + (c - '0');
            }
            current = index < array->size() ? &(*array)[index] : nullptr;
        } else return nullptr;
        if (!current || end == std::string_view::npos) return current;
        pos = end + 1;
    }
}

std::optional<std::int64_t> jx::int_at(const J& value, std::string_view pointer) {
    auto* found = at(value, pointer);
    if (!found) return std::nullopt;
    if (auto i = found->as_i64()) return i;
    auto f = found->as_f64();
    if (f && std::isfinite(*f) && std::trunc(*f) == *f && *f >= -0x1p63 && *f < 0x1p63) return static_cast<std::int64_t>(*f);
    return std::nullopt;
}

jx::J jx::without(const J& value, std::span<const std::string_view> pointers) {
    J copy = value;
    for (auto pointer : pointers) {
        const auto slash = pointer.rfind('/');
        if (slash == std::string_view::npos) continue;
        auto* parent = const_cast<J*>(at(copy, pointer.substr(0, slash)));
        auto* object = parent ? parent->as_object() : nullptr;
        if (!object) continue;
        const auto key = pointer.substr(slash + 1);
        for (std::size_t i = 0; i < object->size(); ++i) {
            if ((*object)[i].first != key) continue;
            if (i + 1 != object->size()) (*object)[i] = std::move(object->back());
            object->pop_back();
            break;
        }
    }
    return copy;
}

std::string jx::rest(const J& value, std::span<const std::string_view> pointers) {
    J copy = without(value, pointers);
    if (auto* object = copy.as_object(); object && object->empty()) return {};
    return runtime::json::dump(copy);
}

void jx::put(J& value, std::string_view pointer, J leaf) {
    if (pointer.empty() || pointer.front() != '/') return;
    J* current = &value;
    for (std::size_t pos = 1;;) {
        auto end = pointer.find('/', pos);
        auto key = std::string(pointer.substr(pos, end == std::string_view::npos ? end : end - pos));
        if (!current->is_object()) *current = Obj{};
        if (end == std::string_view::npos) { current->set(key, std::move(leaf)); return; }
        auto* next = current->find(key);
        current = &current->set(key, next ? *next : J(Obj{}));
        pos = end + 1;
    }
}

Result<NodeId> insert_root(const core::DomWriter& w, std::string_view harness, const contracts::SessionConfig& config) {
    using namespace core;
    Attrs attrs{{std::string(attr::ID), Value(config.session_id)},
                {std::string(attr::HARNESS), Value(harness)},
                {std::string(attr::NODE), Value(config.node)},
                {std::string(attr::CREATED), Value(w.now())},
                {std::string(attr::SCHEMA), Value(static_cast<std::int64_t>(SCHEMA_VERSION))},
                {std::string(attr::CWD), Value(config.cwd.string())}};
    const std::pair<std::string_view, const std::optional<std::string>*> optional[] = {
        {attr::PROJECT, &config.project}, {attr::MODEL, &config.model}, {attr::MODEL_ROLE, &config.model_role},
        {attr::EFFORT, &config.effort}, {attr::PARENT_SESSION, &config.parent_session}};
    for (const auto& [name, value] : optional)
        if (*value) attrs.insert_or_assign(std::string(name), Value(**value));
    if (config.parent_session)
        attrs.insert_or_assign(std::string(attr::FORKED_AT), Value(static_cast<std::int64_t>(config.forked_at)));
    if (config.mode) attrs.insert_or_assign(std::string(attr::MODE), Value(*config.mode));
    return w.insert(NodeId::DOCUMENT, ElementKind::Session, std::move(attrs));
}

} // namespace kit

} // namespace loa::harness
