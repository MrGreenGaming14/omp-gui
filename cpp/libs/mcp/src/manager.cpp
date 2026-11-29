#include "loa/mcp/manager.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>

#include "loa/runtime/log.hpp"
#include "rpc.hpp"

namespace loa::mcp {

using rpc::Connection;

std::chrono::milliseconds Backoff::delay(std::uint32_t attempt) const {
    const auto factor = std::int64_t{1} << std::min<std::uint32_t>(attempt, 16);
    const auto ms = initial.count();
    if (ms > 0 && factor > INT64_MAX / ms) return max; // saturating multiply, then the cap
    return std::min(std::chrono::milliseconds(ms * factor), max);
}

std::optional<contracts::surface::SurfaceUri> surface_uri(const model::Resource& resource) {
    auto uri = contracts::surface::SurfaceUri::parse(resource.uri);
    return uri ? std::optional(std::move(*uri)) : std::nullopt;
}

struct EventReceiver::State {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Event> queue;
};

std::optional<Event> EventReceiver::recv(std::chrono::milliseconds timeout) {
    std::unique_lock lock(state_->mutex);
    if (!state_->cv.wait_for(lock, timeout, [&] { return !state_->queue.empty(); })) return std::nullopt;
    Event event = std::move(state_->queue.front());
    state_->queue.pop_front();
    return event;
}

struct StatusWatch::State {
    std::mutex mutex;
    std::condition_variable cv;
    Status status = Status::stopped();
};

Status StatusWatch::current() const {
    std::lock_guard lock(state_->mutex);
    return state_->status;
}

std::optional<Status> StatusWatch::wait_for(const std::function<bool(const Status&)>& wanted, std::chrono::milliseconds timeout) const {
    std::unique_lock lock(state_->mutex);
    if (!state_->cv.wait_for(lock, timeout, [&] { return wanted(state_->status); })) return std::nullopt;
    return state_->status;
}

namespace {

struct Broadcast {
    std::mutex mutex;
    std::vector<std::weak_ptr<EventReceiver::State>> receivers;

    EventReceiver subscribe() {
        auto state = std::make_shared<EventReceiver::State>();
        std::lock_guard lock(mutex);
        receivers.push_back(state);
        return EventReceiver(state);
    }

    void send(const Event& event) {
        std::lock_guard lock(mutex);
        std::erase_if(receivers, [&](const std::weak_ptr<EventReceiver::State>& weak) {
            auto state = weak.lock();
            if (!state) return true;
            std::lock_guard inner(state->mutex);
            if (state->queue.size() >= 256) state->queue.pop_front();
            state->queue.push_back(event);
            state->cv.notify_all();
            return false;
        });
    }
};

void sleep_for(std::stop_token stop, std::chrono::milliseconds delay) {
    std::mutex m;
    std::unique_lock lock(m);
    std::condition_variable_any().wait_for(lock, stop, delay, [] { return false; });
}

// One registered server: its spec, what its supervisor publishes, and the supervisor thread.
struct Server {
    ServerSpec spec;
    std::shared_ptr<Broadcast> events;
    std::shared_ptr<StatusWatch::State> status = std::make_shared<StatusWatch::State>();
    std::mutex mutex;
    std::shared_ptr<Connection> peer;
    std::vector<model::Tool> tools;
    std::atomic<bool> finished{false};
    std::jthread thread; // last: joined before the rest is destroyed

    void set_status(Status next) {
        {
            std::lock_guard lock(status->mutex);
            status->status = next;
            status->cv.notify_all();
        }
        events->send(event::Status{spec.name, std::move(next)});
    }

    Result<std::shared_ptr<Connection>> connection() {
        std::lock_guard lock(mutex);
        if (!peer) return std::unexpected(Error::not_running(spec.name));
        return peer;
    }

    void start(const Options& options) {
        stop_thread();
        finished = false;
        thread = std::jthread([this, spec = spec, options](std::stop_token stop) {
            supervise(spec, options, stop);
            finished = true;
        });
    }

    void stop_thread() {
        thread.request_stop();
        if (thread.joinable()) thread.join();
    }

    // Keeps the server connected until stopped.
    void supervise(const ServerSpec& spec, const Options& options, std::stop_token stop) {
        for (std::uint32_t attempt = 0;;) {
            set_status(Status::starting());
            auto connected = Connection::open(spec, options.connect_timeout, stop);
            if (stop.stop_requested()) {
                if (connected) (*connected)->close();
                break;
            }
            std::string failure;
            if (connected) {
                const auto started = rpc::Clock::now();
                auto message = serve(*connected, stop);
                if (!message) break;
                if (rpc::Clock::now() - started >= options.backoff.max) attempt = 0;
                failure = std::move(*message);
            } else {
                failure = connected.error().to_string();
            }
            set_status(Status::error(std::move(failure)));
            const auto delay = options.backoff.delay(attempt);
            if (attempt != UINT32_MAX) ++attempt;
            runtime::log::info("loa_mcp", std::format("{}: restarting in {}ms", spec.name, delay.count()));
            sleep_for(stop, delay);
            if (stop.stop_requested()) break;
        }
        set_status(Status::stopped());
    }

    // Runs one connection until it ends: none when stopped, else why it failed.
    std::optional<std::string> serve(const std::shared_ptr<Connection>& c, std::stop_token stop) {
        auto list_tools = [&] { return c->list<model::Tool>("tools/list", "tools", rpc::Cancel{stop, std::nullopt}); };
        auto listed = list_tools();
        if (stop.stop_requested() || !listed) {
            c->close();
            if (stop.stop_requested()) return std::nullopt;
            return "listing tools: " + listed.error();
        }
        {
            std::lock_guard lock(mutex);
            tools = std::move(*listed);
            peer = c;
        }
        set_status(Status::running());
        auto wake = Connection::Wake::Notification;
        for (std::string method; (wake = c->wait(stop, method)) == Connection::Wake::Notification;) {
            if (method == "notifications/tools/list_changed") {
                if (auto relisted = list_tools()) {
                    {
                        std::lock_guard lock(mutex);
                        tools = std::move(*relisted);
                    }
                    events->send(event::ToolsChanged{spec.name});
                } else {
                    runtime::log::warn("loa_mcp", spec.name + ": relisting tools: " + relisted.error());
                }
            } else if (method == "notifications/resources/list_changed") {
                events->send(event::ResourcesChanged{spec.name});
            }
        }
        {
            std::lock_guard lock(mutex);
            peer.reset();
            tools.clear();
        }
        if (wake == Connection::Wake::Stopped) {
            c->close();
            return std::nullopt;
        }
        auto last = c->last_line();
        c->close();
        return last ? "the server exited: " + *last : std::string("the server closed the connection");
    }
};

} // namespace

struct Manager::Inner {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<Server>, std::less<>> servers;
    std::shared_ptr<Broadcast> events = std::make_shared<Broadcast>();
    Options options;

    Result<std::shared_ptr<Server>> find(std::string_view name) {
        std::lock_guard lock(mutex);
        auto it = servers.find(name);
        if (it == servers.end()) return std::unexpected(Error::unknown_server(std::string(name)));
        return it->second;
    }

    Result<std::shared_ptr<Connection>> connection(std::string_view name) {
        auto server = find(name);
        if (!server) return std::unexpected(std::move(server.error()));
        return (*server)->connection();
    }

    // Without `Manager::shutdown`, supervisors still close their children.
    ~Inner() {
        for (auto& [name, server] : servers) server->thread.request_stop();
    }
};

Result<Manager> Manager::make(Options options) {
    if (auto ok = rpc::init_http(); !ok) return std::unexpected(Error::http_client(ok.error()));
    auto inner = std::make_shared<Inner>();
    inner->options = options;
    return Manager(std::move(inner));
}

EventReceiver Manager::events() const { return inner_->events->subscribe(); }

Result<> Manager::add(ServerSpec spec) const {
    if (auto ok = spec.validate(); !ok) return ok;
    std::lock_guard lock(inner_->mutex);
    if (inner_->servers.contains(spec.name)) return std::unexpected(Error::name_taken(spec.name));
    auto server = std::make_shared<Server>(std::move(spec), inner_->events);
    if (server->spec.enabled) server->start(inner_->options);
    inner_->servers.emplace(server->spec.name, server);
    return {};
}

Result<ServerSpec> Manager::remove(std::string_view name) const {
    std::shared_ptr<Server> server;
    {
        std::lock_guard lock(inner_->mutex);
        auto it = inner_->servers.find(name);
        if (it == inner_->servers.end()) return std::unexpected(Error::unknown_server(std::string(name)));
        server = std::move(it->second);
        inner_->servers.erase(it);
    }
    server->stop_thread();
    inner_->events->send(event::Removed{std::string(name)});
    return server->spec;
}

Result<> Manager::replace(std::string_view name, ServerSpec spec) const {
    if (auto ok = spec.validate(); !ok) return ok;
    if (spec.name != name) {
        std::lock_guard lock(inner_->mutex);
        if (inner_->servers.contains(spec.name)) return std::unexpected(Error::name_taken(spec.name));
    }
    auto removed = remove(name);
    if (!removed && removed.error().kind != Error::Kind::UnknownServer) return std::unexpected(std::move(removed.error()));
    return add(std::move(spec));
}

Result<> Manager::start(std::string_view name) const {
    std::lock_guard lock(inner_->mutex);
    auto it = inner_->servers.find(name);
    if (it == inner_->servers.end()) return std::unexpected(Error::unknown_server(std::string(name)));
    auto& server = *it->second;
    server.spec.enabled = true;
    if (!server.thread.joinable() || server.finished) server.start(inner_->options);
    return {};
}

Result<> Manager::stop(std::string_view name) const {
    std::jthread thread;
    {
        std::lock_guard lock(inner_->mutex);
        auto it = inner_->servers.find(name);
        if (it == inner_->servers.end()) return std::unexpected(Error::unknown_server(std::string(name)));
        it->second->spec.enabled = false;
        thread = std::move(it->second->thread);
    }
    thread.request_stop();
    if (thread.joinable()) thread.join();
    return {};
}

Result<> Manager::restart(std::string_view name) const {
    if (auto ok = stop(name); !ok) return ok;
    return start(name);
}

void Manager::shutdown() const {
    std::vector<std::jthread> threads;
    {
        std::lock_guard lock(inner_->mutex);
        for (auto& [name, server] : inner_->servers)
            if (server->thread.joinable()) threads.push_back(std::move(server->thread));
    }
    for (auto& thread : threads) thread.request_stop();
    for (auto& thread : threads) thread.join();
}

std::vector<ServerSpec> Manager::specs() const {
    std::lock_guard lock(inner_->mutex);
    std::vector<ServerSpec> out;
    for (const auto& [name, server] : inner_->servers) out.push_back(server->spec);
    return out;
}

std::optional<Status> Manager::status(std::string_view name) const {
    auto watch = this->watch(name);
    return watch ? std::optional(watch->current()) : std::nullopt;
}

std::optional<StatusWatch> Manager::watch(std::string_view name) const {
    auto server = inner_->find(name);
    return server ? std::optional(StatusWatch((*server)->status)) : std::nullopt;
}

std::vector<ServerView> Manager::view(const ToolFilter& filter) const {
    std::lock_guard lock(inner_->mutex);
    std::vector<ServerView> out;
    for (const auto& [name, server] : inner_->servers) {
        ServerView view{server->spec, StatusWatch(server->status).current(), {}};
        std::lock_guard tools_lock(server->mutex);
        for (const auto& tool : server->tools) view.tools.push_back(ToolView{tool, filter(name, tool.name)});
        out.push_back(std::move(view));
    }
    return out;
}

Result<std::vector<model::Tool>> Manager::tools(std::string_view name, const ToolFilter& filter) const {
    auto server = inner_->find(name);
    if (!server) return std::unexpected(std::move(server.error()));
    std::lock_guard lock((*server)->mutex);
    std::vector<model::Tool> out;
    std::ranges::copy_if((*server)->tools, std::back_inserter(out), [&](const model::Tool& tool) { return filter(name, tool.name); });
    return out;
}

Result<model::CallToolResult> Manager::call_tool(std::string_view server, std::string_view tool, std::optional<model::JsonObject> arguments,
                                                 const ToolFilter& filter) const {
    if (!filter(server, tool)) return std::unexpected(Error::not_allowed(std::string(server), std::string(tool)));
    auto c = inner_->connection(server);
    if (!c) return std::unexpected(std::move(c.error()));
    auto result = (*c)->call_tool(tool, std::move(arguments));
    if (!result) return std::unexpected(Error::service(std::string(server), result.error()));
    return std::move(*result);
}

Result<std::vector<model::Resource>> Manager::list_resources(std::string_view server) const {
    auto c = inner_->connection(server);
    if (!c) return std::unexpected(std::move(c.error()));
    if (!(*c)->capabilities().find("resources")) return std::vector<model::Resource>{};
    auto resources = (*c)->list<model::Resource>("resources/list", "resources");
    if (!resources) return std::unexpected(Error::service(std::string(server), resources.error()));
    return std::move(*resources);
}

Result<std::vector<model::ResourceContents>> Manager::read_resource(std::string_view server, std::string_view uri) const {
    auto c = inner_->connection(server);
    if (!c) return std::unexpected(std::move(c.error()));
    auto contents = (*c)->read_resource(uri);
    if (!contents) return std::unexpected(Error::service(std::string(server), contents.error()));
    return std::move(*contents);
}

Result<std::vector<std::pair<contracts::surface::SurfaceUri, model::Resource>>> Manager::surfaces(std::string_view server) const {
    auto resources = list_resources(server);
    if (!resources) return std::unexpected(std::move(resources.error()));
    std::vector<std::pair<contracts::surface::SurfaceUri, model::Resource>> out;
    for (auto& resource : *resources)
        if (auto uri = surface_uri(resource)) out.emplace_back(std::move(*uri), std::move(resource));
    return out;
}

Result<std::vector<model::Tool>> Manager::probe(const ServerSpec& spec) const {
    if (auto ok = spec.validate(); !ok) return std::unexpected(std::move(ok.error()));
    auto c = Connection::open(spec, inner_->options.connect_timeout, {});
    if (!c) return std::unexpected(std::move(c.error()));
    auto tools = (*c)->list<model::Tool>("tools/list", "tools");
    (*c)->close();
    if (!tools) return std::unexpected(Error::service(spec.name, tools.error()));
    return std::move(*tools);
}

} // namespace loa::mcp
