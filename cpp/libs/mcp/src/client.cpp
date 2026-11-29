// The MCP client: JSON-RPC over a child's stdio (`runtime::Process`) or streamable HTTP (libcurl: a
// POST per message with a JSON or SSE reply, a GET stream for server notifications, a DELETE ending
// the session), the `Manager` supervising the registered servers, and `HostTools`.

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <mutex>
#include <thread>

#include "loa/core/base64.hpp"
#include "loa/mcp/mcp.hpp"
#include "loa/mcp/server.hpp"
#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/proc.hpp"

namespace loa::mcp {

namespace json = runtime::json;
using namespace protocol;
using Clock = std::chrono::steady_clock;

namespace {

const std::string* str(const Json* object, std::string_view key) {
    const auto* value = object ? object->find(key) : nullptr;
    return value ? value->as_string() : nullptr;
}

// Splits complete lines off `buffer` (dropping a trailing `\r`), handing each to `line`.
template <typename F>
void each_line(std::string& buffer, F&& line) {
    std::size_t start = 0;
    for (auto nl = buffer.find('\n'); nl != std::string::npos; nl = buffer.find('\n', start)) {
        std::string_view text(buffer.data() + start, nl - start);
        if (text.ends_with('\r')) text.remove_suffix(1);
        line(text);
        start = nl + 1;
    }
    buffer.erase(0, start);
}

// When an operation gives up: on a stop request or past the deadline.
struct Cancel {
    std::stop_token stop;
    std::optional<Clock::time_point> deadline;
    [[nodiscard]] bool expired() const { return stop.stop_requested() || (deadline && Clock::now() >= *deadline); }
};

struct Sink {
    std::function<void(std::string_view)> message;
    std::function<void()> closed;
};

// A client transport; stdio and HTTP.
class Wire {
  public:
    explicit Wire(Sink sink) : sink(std::move(sink)) {}
    virtual ~Wire() = default;
    // Sends one message; HTTP hands the reply to the sink before returning (`synchronous`).
    [[nodiscard]] virtual Result<> send(const std::string& message, const Cancel& cancel) = 0;
    [[nodiscard]] virtual bool synchronous() const noexcept { return false; }
    virtual void initialized(std::string /*version*/) {}
    virtual void close() = 0; // idempotent
    // The child's last non-empty stderr line.
    [[nodiscard]] virtual std::string last_line() { return {}; }
    Sink sink;
};

class StdioWire final : public Wire {
  public:
    StdioWire(runtime::Process process, Sink sink) : Wire(std::move(sink)), process_(std::move(process)) {
        reader_ = std::thread([this] { read_out(); });
        err_reader_ = std::thread([this] { read_err(); });
    }
    ~StdioWire() override { close(); }

    Result<> send(const std::string& message, const Cancel&) override {
        std::lock_guard lock(write_mutex_);
        if (closing_) return fail(Errc::closed, "Transport closed");
        auto wrote = process_.write(message + "\n");
        return wrote ? Result<>() : std::unexpected(wrote.error());
    }

    void close() override {
        std::call_once(closed_, [this] {
            {
                std::lock_guard lock(write_mutex_);
                closing_ = true;
            }
            process_.kill_tree(); // the whole group: `npx` runs the server as a grandchild
            for (auto* t : {&reader_, &err_reader_}) {
                if (t->get_id() == std::this_thread::get_id()) t->detach();
                else if (t->joinable()) t->join();
            }
            (void)process_.wait();
        });
    }

    std::string last_line() override {
        std::unique_lock lock(err_mutex_);
        err_done_cv_.wait_for(lock, std::chrono::seconds(1), [&] { return err_done_; });
        return err_tail_;
    }

  private:
    void read_out() {
        std::string buffer;
        char chunk[65536];
        for (;;) {
            auto n = process_.read_out(chunk);
            if (!n || *n == 0) break;
            buffer.append(chunk, *n);
            each_line(buffer, [&](std::string_view line) {
                if (!line.empty()) sink.message(line);
            });
        }
        sink.closed();
    }

    void read_err() {
        std::string buffer;
        char chunk[4096];
        for (;;) {
            auto n = process_.read_err(chunk);
            if (!n || *n == 0) break;
            buffer.append(chunk, *n);
            each_line(buffer, [&](std::string_view line) {
                if (line.find_first_not_of(" \t\r\f\v") == std::string_view::npos) return;
                std::lock_guard lock(err_mutex_);
                err_tail_ = runtime::text::lossy(line);
            });
        }
        std::lock_guard lock(err_mutex_);
        if (buffer.find_first_not_of(" \t\r\f\v") != std::string::npos) err_tail_ = runtime::text::lossy(buffer);
        err_done_ = true;
        err_done_cv_.notify_all();
    }

    runtime::Process process_;
    std::mutex write_mutex_, err_mutex_;
    std::condition_variable err_done_cv_;
    std::string err_tail_;
    bool closing_ = false, err_done_ = false;
    std::once_flag closed_;
    std::thread reader_, err_reader_;
};

using OnEvent = std::function<void(std::string_view data, const std::string& id)>;

// One HTTP exchange's state, filled by curl's callbacks; SSE replies are parsed as they stream.
struct Exchange {
    long status = 0;
    std::string content_type, session_id, body, line_buffer, data, event_id;
    bool started = false, sse = false, has_data = false;
    OnEvent on_event;
    std::function<bool()> abort;

    void sse_line(std::string_view line) {
        if (line.empty()) {
            if (has_data) on_event(data, event_id);
            data.clear();
            has_data = false;
            return;
        }
        if (line.front() == ':') return;
        const auto colon = line.find(':');
        const auto field = line.substr(0, colon);
        std::string_view value = colon == std::string_view::npos ? std::string_view() : line.substr(colon + 1);
        if (value.starts_with(' ')) value.remove_prefix(1);
        if (field == "data") {
            if (has_data) data.push_back('\n');
            data.append(value);
            has_data = true;
        } else if (field == "id") {
            event_id = std::string(value);
        }
    }
};

std::string trimmed(std::string_view s, bool lower) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    std::string out(s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1));
    if (lower) std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

size_t on_header(char* data, size_t size, size_t count, void* user) {
    auto* x = static_cast<Exchange*>(user);
    const std::string_view line(data, size * count);
    if (const auto colon = line.find(':'); colon != std::string_view::npos) {
        const auto name = trimmed(line.substr(0, colon), true);
        if (name == "content-type") x->content_type = trimmed(line.substr(colon + 1), true);
        else if (name == "mcp-session-id") x->session_id = trimmed(line.substr(colon + 1), false);
    }
    return size * count;
}

size_t on_body(char* data, size_t size, size_t count, void* user) {
    auto* x = static_cast<Exchange*>(user);
    if (!x->started) x->started = true, x->sse = x->content_type.starts_with("text/event-stream");
    if (!x->sse) return x->body.append(data, size * count), size * count;
    x->line_buffer.append(data, size * count);
    each_line(x->line_buffer, [&](std::string_view line) { x->sse_line(line); });
    return size * count;
}

int on_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* x = static_cast<Exchange*>(user);
    return x->abort && x->abort() ? 1 : 0;
}

struct Curl {
    CURL* easy = curl_easy_init();
    curl_slist* headers = nullptr;
    ~Curl() {
        curl_slist_free_all(headers);
        if (easy) curl_easy_cleanup(easy);
    }
    void header(const std::string& line) { headers = curl_slist_append(headers, line.c_str()); }
};

// A header value as is, or `=?base64?…?=` when it can't travel as is.
std::string header_value(std::string_view value) {
    const auto edge = [](char c) { return c == ' ' || c == '\t'; };
    const bool plain = value.empty() || (!edge(value.front()) && !edge(value.back()) && !value.starts_with("=?base64?") &&
                                         std::ranges::all_of(value, [](unsigned char c) { return c >= 0x20 && c <= 0x7e; }));
    if (plain) return std::string(value);
    return "=?base64?" + core::base64::encode(std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size())) + "?=";
}

// The 2026-07-28 `Mcp-Method`/`Mcp-Name` headers of an outgoing message.
std::vector<std::string> standard_headers(const Json& message) {
    std::vector<std::string> out;
    const auto* method = str(&message, "method");
    if (!method) return out;
    out.push_back("Mcp-Method: " + *method);
    std::string_view key;
    if (*method == "tools/call" || *method == "prompts/get") key = "name";
    else if (method->starts_with("resources/") && *method != "resources/list") key = "uri";
    else if (method->starts_with("tasks/")) key = "taskId";
    if (const auto* name = key.empty() ? nullptr : str(message.find("params"), key)) out.push_back("Mcp-Name: " + header_value(*name));
    return out;
}

class HttpWire final : public Wire {
  public:
    HttpWire(HttpSpec spec, Sink sink) : Wire(std::move(sink)), spec_(std::move(spec)) {}
    ~HttpWire() override { close(); }
    bool synchronous() const noexcept override { return true; }

    void initialized(std::string version) override {
        {
            std::lock_guard lock(mutex_);
            version_ = std::move(version);
        }
        listener_ = std::jthread([this](std::stop_token stop) { listen(stop); });
    }

    Result<> send(const std::string& message, const Cancel& cancel) override {
        if (closing_) return fail(Errc::closed, "Transport closed");
        Exchange x;
        x.abort = [&] { return closing_.load() || cancel.expired(); };
        x.on_event = [this](std::string_view data, const std::string&) { sink.message(data); };
        Curl curl;
        const std::string version = prepare(curl, x, "text/event-stream, application/json");
        curl.header("Content-Type: application/json");
        if (!version.empty() && !has_initialize(version))
            if (auto parsed = json::parse(message))
                for (const auto& line : standard_headers(*parsed)) curl.header(line);
        curl_easy_setopt(curl.easy, CURLOPT_HTTPHEADER, curl.headers);
        curl_easy_setopt(curl.easy, CURLOPT_POSTFIELDS, message.c_str());
        curl_easy_setopt(curl.easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(message.size()));
        if (const auto rc = curl_easy_perform(curl.easy); rc != CURLE_OK)
            return fail(cancel.expired() ? Errc::timeout : Errc::io, std::string("HTTP: ") + curl_easy_strerror(rc));
        curl_easy_getinfo(curl.easy, CURLINFO_RESPONSE_CODE, &x.status);
        if (x.status < 200 || x.status >= 300) return fail(Errc::rejected, "HTTP status " + std::to_string(x.status));
        if (!x.session_id.empty()) {
            std::lock_guard lock(mutex_);
            session_id_ = x.session_id;
        }
        if (x.sse) x.sse_line(std::exchange(x.line_buffer, {})), x.sse_line("");
        else if (!trimmed(x.body, false).empty()) sink.message(x.body);
        return {};
    }

    void close() override {
        if (closing_.exchange(true)) return;
        if (listener_.joinable()) listener_.request_stop(), listener_.join();
        bool has_session = false;
        {
            std::lock_guard lock(mutex_);
            has_session = !session_id_.empty();
        }
        if (Curl curl; has_session) { // best effort: end the session on the server
            Exchange x;
            prepare(curl, x, {});
            curl_easy_setopt(curl.easy, CURLOPT_HTTPHEADER, curl.headers);
            curl_easy_setopt(curl.easy, CURLOPT_CUSTOMREQUEST, "DELETE");
            curl_easy_setopt(curl.easy, CURLOPT_TIMEOUT_MS, 2000L);
            (void)curl_easy_perform(curl.easy);
        }
        sink.closed();
    }

  private:
    // The url, callbacks and headers: the user's, `Accept`, session, version and (`resume`) the last event
    // seen. No redirects, which would replay the headers. Returns the agreed version.
    std::string prepare(Curl& curl, Exchange& x, std::string_view accept, bool resume = false) {
        for (const auto& [name, value] : spec_.headers) curl.header(name + ": " + value);
        if (!accept.empty()) curl.header("Accept: " + std::string(accept));
        std::lock_guard lock(mutex_);
        if (!session_id_.empty()) curl.header("Mcp-Session-Id: " + session_id_);
        if (!version_.empty()) curl.header("Mcp-Protocol-Version: " + version_);
        if (resume && !last_event_id_.empty()) curl.header("Last-Event-Id: " + last_event_id_);
        auto* e = curl.easy;
        curl_easy_setopt(e, CURLOPT_URL, spec_.url.c_str());
        curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L);
        curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(e, CURLOPT_FORBID_REUSE, 1L);
        curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, &on_header);
        curl_easy_setopt(e, CURLOPT_HEADERDATA, &x);
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, &on_body);
        curl_easy_setopt(e, CURLOPT_WRITEDATA, &x);
        curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, &on_progress);
        curl_easy_setopt(e, CURLOPT_XFERINFODATA, &x);
        return version_;
    }

    // The GET stream of server notifications, resumed after a drop; a server without one (404/405) ends it.
    void listen(std::stop_token stop) {
        while (!stop.stop_requested() && !closing_) {
            Exchange x;
            x.abort = [&] { return stop.stop_requested() || closing_.load(); };
            x.on_event = [this](std::string_view data, const std::string& id) {
                if (!id.empty()) {
                    std::lock_guard lock(mutex_);
                    last_event_id_ = id;
                }
                sink.message(data);
            };
            Curl curl;
            prepare(curl, x, "text/event-stream", true);
            curl_easy_setopt(curl.easy, CURLOPT_HTTPHEADER, curl.headers);
            (void)curl_easy_perform(curl.easy);
            curl_easy_getinfo(curl.easy, CURLINFO_RESPONSE_CODE, &x.status);
            if (x.status == 405 || x.status == 404) return;
            std::mutex m;
            std::unique_lock lock(m);
            std::condition_variable_any().wait_for(lock, stop, std::chrono::seconds(1), [] { return false; });
        }
    }

    HttpSpec spec_;
    std::mutex mutex_;
    std::string session_id_, version_, last_event_id_;
    std::atomic<bool> closing_{false};
    std::jthread listener_;
};

// One client connection after its handshake; thread-safe.
class Connection {
  public:
    enum class Wake { Notification, Closed, Stopped };

    static Result<std::shared_ptr<Connection>> open(const ServerSpec& spec, std::chrono::milliseconds timeout, std::stop_token stop);
    ~Connection() { close(); }

    // A request's result, with the client's `_meta` once the version has no handshake.
    Result<Json> request(std::string_view method, Json params, const Cancel& cancel = {}) {
        json::Object meta;
        {
            std::lock_guard lock(mutex_);
            if (client_meta_) meta = *client_meta_;
            meta.emplace_back("progressToken", next_progress_++);
        }
        json::Object out{{"_meta", std::move(meta)}};
        if (auto* fields = params.as_object()) std::ranges::move(*fields, std::back_inserter(out));
        return exchange(method, std::move(out), cancel);
    }

    // Every page of `method`'s `key` list.
    template <typename T>
    Result<std::vector<T>> list(std::string_view method, std::string_view key, const Cancel& cancel = {}) {
        std::vector<T> out;
        std::optional<std::string> cursor;
        do {
            json::Object params;
            if (cursor) params.emplace_back("cursor", *cursor);
            auto result = request(method, std::move(params), cancel);
            if (!result) return std::unexpected(result.error());
            if (const auto* items = result->find(key); items && items->as_array())
                for (const auto& item : *items->as_array()) {
                    auto parsed = T::from_json(item);
                    if (!parsed) return std::unexpected(parsed.error());
                    out.push_back(std::move(*parsed));
                }
            const auto* next = str(&*result, "nextCursor");
            cursor = next ? std::optional(*next) : std::nullopt;
        } while (cursor);
        return out;
    }

    const Json& capabilities() const noexcept { return capabilities_; }

    // Blocks until a server notification (its method in `method`), the close, or `stop`.
    Wake wait(std::stop_token stop, std::string& method) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, stop, [&] { return closed_ || !notifications_.empty(); });
        if (closed_) return Wake::Closed;
        if (notifications_.empty()) return Wake::Stopped;
        method = std::move(notifications_.front());
        notifications_.pop_front();
        return Wake::Notification;
    }

    std::string last_line() { return wire_ ? wire_->last_line() : std::string(); }

    void close() {
        if (wire_) wire_->close();
        on_closed();
    }

  private:
    struct Pending {
        bool done = false;
        Result<Json> result;
    };

    Connection() = default;
    Result<Json> exchange(std::string_view method, Json params, const Cancel& cancel);
    void dispatch(const Json& message);

    void on_closed() {
        std::lock_guard lock(mutex_);
        closed_ = true;
        for (auto& [id, slot] : pending_)
            if (!slot->done) slot->result = fail(Errc::closed, "Transport closed"), slot->done = true;
        changed_.notify_all();
    }

    std::unique_ptr<Wire> wire_;
    Json capabilities_;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    std::int64_t next_id_ = 0, next_progress_ = 0;
    std::optional<json::Object> client_meta_;
    std::map<std::int64_t, std::shared_ptr<Pending>> pending_;
    std::deque<std::string> notifications_;
    bool closed_ = false;
};

Result<std::unique_ptr<Wire>> open_wire(const Transport& transport, Sink sink) {
    if (const auto* http = std::get_if<HttpSpec>(&transport)) return std::make_unique<HttpWire>(*http, std::move(sink));
    const auto& stdio = std::get<StdioSpec>(transport);
    auto process = runtime::Process::spawn(
        {.program = stdio.command, .args = stdio.args, .env = {stdio.env.begin(), stdio.env.end()}, .cwd = stdio.cwd, .in = runtime::Stdio::pipe});
    if (!process) return fail(process.error().code, "can't run `" + stdio.command + "`: " + process.error().msg);
    return std::make_unique<StdioWire>(std::move(*process), std::move(sink));
}

Result<std::shared_ptr<Connection>> Connection::open(const ServerSpec& spec, std::chrono::milliseconds timeout, std::stop_token stop) {
    auto failed = [&](Errc code, const std::string& message) { return fail(code, "couldn't connect to `" + spec.name + "`: " + message); };
    std::shared_ptr<Connection> c(new Connection());
    Sink sink{[raw = c.get()](std::string_view text) {
                  auto parsed = json::parse(text);
                  if (!parsed) return;
                  if (const auto* batch = parsed->as_array())
                      for (const auto& item : *batch) raw->dispatch(item);
                  else raw->dispatch(*parsed);
              },
              [raw = c.get()] { raw->on_closed(); }};
    auto wire = open_wire(spec.transport, std::move(sink));
    if (!wire) return failed(wire.error().code, wire.error().msg);
    c->wire_ = std::move(*wire);

    // `initialize` naming the newest version, without `_meta`; a modern server answers with its version.
    const Cancel cancel{stop, Clock::now() + timeout};
    json::Object client_info{{"name", "loa"}, {"version", "0.1.0"}};
    auto result = c->exchange(
        "initialize", json::Object{{"protocolVersion", MODERN}, {"capabilities", json::Object{}}, {"clientInfo", client_info}}, cancel);
    if (!result) {
        const bool timed_out = !stop.stop_requested() && cancel.expired();
        std::string message = timed_out ? "no handshake within " + std::to_string(timeout.count()) + "ms" : result.error().msg;
        if (auto last = timed_out ? std::string() : c->last_line(); !last.empty()) message += ": " + last;
        c->close();
        return failed(timed_out ? Errc::timeout : Errc(result.error().code), message);
    }
    if (const auto* caps = result->find("capabilities")) c->capabilities_ = *caps;
    const auto* v = str(&*result, "protocolVersion");
    std::string version(v ? *v : std::string(V_2025_11_25));
    if (!has_initialize(version))
        c->client_meta_ = json::Object{{std::string(META_VERSION), version},
                                       {std::string(META_CLIENT_INFO), std::move(client_info)},
                                       {std::string(META_CLIENT_CAPS), json::Object{}}};
    c->wire_->initialized(version);
    (void)c->wire_->send(json::dump(json::Object{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}), {});
    return c;
}

Result<Json> Connection::exchange(std::string_view method, Json params, const Cancel& cancel) {
    auto slot = std::make_shared<Pending>();
    std::int64_t id = 0;
    {
        std::lock_guard lock(mutex_);
        if (closed_) return fail(Errc::closed, "Transport closed");
        id = next_id_++;
        pending_.emplace(id, slot);
    }
    auto sent = wire_->send(json::dump(json::Object{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}}), cancel);
    std::unique_lock lock(mutex_);
    auto ready = [&] { return slot->done; };
    if (!slot->done && sent && !wire_->synchronous()) {
        if (cancel.deadline) changed_.wait_until(lock, cancel.stop, *cancel.deadline, ready);
        else changed_.wait(lock, cancel.stop, ready);
    }
    pending_.erase(id);
    if (slot->done) return std::move(slot->result);
    if (!sent) return std::unexpected(sent.error());
    if (wire_->synchronous()) return fail(Errc::protocol, "the server sent no response");
    return cancel.stop.stop_requested() ? fail(Errc::cancelled, "cancelled") : fail(Errc::timeout, "timed out");
}

void Connection::dispatch(const Json& message) {
    if (!message.is_object()) return;
    const auto* method = str(&message, "method");
    const auto* id = message.find("id");
    if (!method) { // a response
        auto key = id ? id->as_i64() : std::nullopt;
        std::lock_guard lock(mutex_);
        auto it = key ? pending_.find(*key) : pending_.end();
        if (it == pending_.end() || it->second->done) return;
        if (const auto* error = message.find("error")) {
            const auto code = error->find("code") ? error->find("code")->as_i64() : std::nullopt;
            const auto* text = str(error, "message");
            it->second->result = fail(Errc::rejected, "Mcp error: " + (code ? std::to_string(*code) : "?") + ": " + (text ? *text : ""));
        } else {
            const auto* result = message.find("result");
            it->second->result = result ? *result : Json();
        }
        it->second->done = true;
        changed_.notify_all();
        return;
    }
    if (id) { // a request from the server: answer pings, refuse the rest
        json::Object reply{{"jsonrpc", "2.0"}, {"id", *id}};
        if (*method == "ping") reply.emplace_back("result", json::Object{});
        else reply.emplace_back("error", json::Object{{"code", -32601}, {"message", "Method not found"}});
        (void)wire_->send(json::dump(Json(std::move(reply))), {});
        return;
    }
    std::lock_guard lock(mutex_);
    notifications_.push_back(*method);
    changed_.notify_all();
}

template <typename T>
Result<T> service(std::string_view server, Result<T> result) {
    if (result) return result;
    return fail(result.error().code, "server `" + std::string(server) + "`: " + result.error().msg);
}

Result<> unknown(std::string_view name) { return fail(Errc::not_found, "no server named `" + std::string(name) + "`"); }
Result<> taken(std::string_view name) { return fail(Errc::already_exists, "a server named `" + std::string(name) + "` already exists"); }

void sleep_for(std::stop_token stop, std::chrono::milliseconds delay) {
    std::mutex m;
    std::unique_lock lock(m);
    std::condition_variable_any().wait_for(lock, stop, delay, [] { return false; });
}

struct Subscribers {
    std::mutex mutex;
    std::vector<EventSink> sinks;
    void send(const Event& event) {
        std::lock_guard lock(mutex);
        for (const auto& sink : sinks) sink(event);
    }
};

// One registered server: its spec, status, live connection and supervisor thread.
struct Server {
    ServerSpec spec;
    std::shared_ptr<Subscribers> events;
    std::mutex mutex;
    std::condition_variable status_cv;
    Status status;
    std::shared_ptr<Connection> peer;
    std::vector<model::Tool> tools;
    std::jthread thread; // last: joined before the rest is destroyed

    Server(ServerSpec spec, std::shared_ptr<Subscribers> events) : spec(std::move(spec)), events(std::move(events)) {}

    void set_status(Status next) {
        {
            std::lock_guard lock(mutex);
            status = next;
            status_cv.notify_all();
        }
        events->send({Event::Kind::status, spec.name, std::move(next)});
    }

    Result<std::shared_ptr<Connection>> connection() {
        std::lock_guard lock(mutex);
        if (!peer) return fail(Errc::closed, "server `" + spec.name + "` isn't running");
        return peer;
    }

    void start(const Options& options) {
        stop();
        thread = std::jthread([this, spec = spec, options](std::stop_token stop) { supervise(spec, options, stop); });
    }

    void stop() {
        thread.request_stop();
        if (thread.joinable()) thread.join();
    }

    // Keeps the server connected until stopped, restarting with backoff.
    void supervise(const ServerSpec& spec, const Options& options, std::stop_token stop) {
        for (std::uint32_t attempt = 0; !stop.stop_requested();) {
            set_status({Status::Kind::starting, {}});
            auto connected = Connection::open(spec, options.connect_timeout, stop);
            if (stop.stop_requested()) break;
            std::string failure;
            if (connected) {
                const auto started = Clock::now();
                auto message = serve(*connected, stop);
                if (!message) break;
                if (Clock::now() - started >= options.backoff.max) attempt = 0;
                failure = std::move(*message);
            } else {
                failure = connected.error().msg;
            }
            set_status({Status::Kind::error, std::move(failure)});
            const auto delay = options.backoff.delay(attempt++);
            runtime::log::info("loa_mcp", spec.name + ": restarting in " + std::to_string(delay.count()) + "ms");
            sleep_for(stop, delay);
        }
        set_status({Status::Kind::stopped, {}});
    }

    // Runs one connection until it ends: none when stopped, else why it failed.
    std::optional<std::string> serve(const std::shared_ptr<Connection>& c, std::stop_token stop) {
        auto list_tools = [&] { return c->list<model::Tool>("tools/list", "tools", Cancel{stop, std::nullopt}); };
        auto listed = list_tools();
        if (stop.stop_requested() || !listed) {
            c->close();
            return stop.stop_requested() ? std::nullopt : std::optional("listing tools: " + listed.error().msg);
        }
        {
            std::lock_guard lock(mutex);
            tools = std::move(*listed);
            peer = c;
        }
        set_status({Status::Kind::running, {}});
        auto wake = Connection::Wake::Notification;
        for (std::string method; (wake = c->wait(stop, method)) == Connection::Wake::Notification;) {
            if (method == "notifications/tools/list_changed") {
                auto relisted = list_tools();
                if (!relisted) {
                    runtime::log::warn("loa_mcp", spec.name + ": relisting tools: " + relisted.error().msg);
                    continue;
                }
                {
                    std::lock_guard lock(mutex);
                    tools = std::move(*relisted);
                }
                events->send({Event::Kind::tools_changed, spec.name, {}});
            } else if (method == "notifications/resources/list_changed") {
                events->send({Event::Kind::resources_changed, spec.name, {}});
            }
        }
        {
            std::lock_guard lock(mutex);
            peer.reset();
            tools.clear();
        }
        std::string last = wake == Connection::Wake::Stopped ? std::string() : c->last_line();
        c->close();
        if (wake == Connection::Wake::Stopped) return std::nullopt;
        return last.empty() ? std::string("the server closed the connection") : "the server exited: " + last;
    }
};

} // namespace

std::chrono::milliseconds Backoff::delay(std::uint32_t attempt) const {
    const auto factor = std::int64_t{1} << std::min<std::uint32_t>(attempt, 16);
    const auto ms = initial.count();
    if (ms > 0 && factor > INT64_MAX / ms) return max;
    return std::min(std::chrono::milliseconds(ms * factor), max);
}

struct Manager::Inner {
    Options options;
    std::optional<settings::app::ConfigStore> store;
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<Server>, std::less<>> servers;
    // Everything stored, including entries that don't validate, so a save never drops them.
    std::vector<ServerSpec> stored;
    std::shared_ptr<Subscribers> events = std::make_shared<Subscribers>();

    ~Inner() {
        for (auto& [name, server] : servers) server->thread.request_stop();
    }

    std::shared_ptr<Server> find(std::string_view name) {
        std::lock_guard lock(mutex);
        auto it = servers.find(name);
        return it == servers.end() ? nullptr : it->second;
    }

    Result<std::shared_ptr<Connection>> connection(std::string_view name) {
        auto server = find(name);
        if (!server) return std::unexpected(unknown(name).error());
        return server->connection();
    }

    // Applies `change` to the stored list and saves it; the list changes only when the save succeeds.
    Result<> commit(const std::function<Result<>(std::vector<ServerSpec>&)>& change) {
        std::lock_guard lock(mutex);
        auto next = stored;
        if (auto ok = change(next); !ok) return ok;
        if (store) {
            std::map<std::string, settings::app::McpServer> table;
            for (const auto& spec : next) table.insert_or_assign(spec.name, spec.to_config());
            auto saved = store->edit([&](settings::app::Config& config) { config.mcp_servers = std::move(table); });
            if (!saved) return fail(Errc::io, "saving the MCP servers: " + saved.error().to_string());
        }
        stored = std::move(next);
        return {};
    }

    // Starts `spec` running (not saved).
    Result<> run(ServerSpec spec) {
        if (auto ok = spec.validate(); !ok) return ok;
        std::lock_guard lock(mutex);
        if (servers.contains(spec.name)) return taken(spec.name);
        auto server = std::make_shared<Server>(std::move(spec), events);
        if (server->spec.enabled) server->start(options);
        servers.emplace(server->spec.name, server);
        return {};
    }

    void halt(std::string_view name) {
        std::shared_ptr<Server> server;
        {
            std::lock_guard lock(mutex);
            if (auto it = servers.find(name); it != servers.end()) server = std::move(it->second), servers.erase(it);
        }
        if (!server) return;
        server->stop();
        events->send({Event::Kind::removed, std::string(name), {}});
    }
};

Manager Manager::make(Options options, std::optional<settings::app::ConfigStore> store) {
    static const bool curl_ready = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!curl_ready) runtime::log::warn("loa_mcp", "curl_global_init failed; HTTP servers won't connect");
    auto inner = std::make_shared<Inner>();
    inner->options = options;
    inner->store = std::move(store);
    if (inner->store) {
        if (auto config = inner->store->load())
            for (const auto& [name, server] : config->mcp_servers) inner->stored.push_back(ServerSpec::from_config(name, server));
        else runtime::log::warn("loa_mcp", "loading the MCP servers: " + config.error().to_string());
    }
    for (const auto& spec : inner->stored)
        if (auto ok = inner->run(spec); !ok) runtime::log::warn("loa_mcp", spec.name + ": not starting a stored server: " + ok.error().msg);
    return Manager(std::move(inner));
}

void Manager::subscribe(EventSink sink) const {
    std::lock_guard lock(inner_->events->mutex);
    inner_->events->sinks.push_back(std::move(sink));
}

Result<> Manager::add(ServerSpec spec) const {
    if (auto ok = spec.validate(); !ok) return ok;
    auto saved = inner_->commit([&](std::vector<ServerSpec>& specs) -> Result<> {
        if (std::ranges::find(specs, spec.name, &ServerSpec::name) != specs.end() || inner_->servers.contains(spec.name)) return taken(spec.name);
        specs.push_back(spec);
        return {};
    });
    return saved ? inner_->run(std::move(spec)) : saved;
}

Result<std::vector<model::Tool>> Manager::install(ServerSpec spec, std::string_view replacing) const {
    if (auto ok = spec.validate(); !ok) return std::unexpected(ok.error());
    if (spec.name != replacing && inner_->find(spec.name)) return std::unexpected(taken(spec.name).error());
    auto tools = probe(spec);
    if (!tools) return tools;
    auto done = replacing.empty() ? add(std::move(spec)) : replace(replacing, std::move(spec));
    return done ? tools : std::unexpected(done.error());
}

Result<> Manager::remove(std::string_view name) const {
    auto saved = inner_->commit([&](std::vector<ServerSpec>& specs) -> Result<> {
        if (std::erase_if(specs, [&](const ServerSpec& s) { return s.name == name; }) == 0 && !inner_->servers.contains(name))
            return unknown(name);
        return {};
    });
    if (saved) inner_->halt(name);
    return saved;
}

Result<> Manager::replace(std::string_view name, ServerSpec spec) const {
    if (auto ok = spec.validate(); !ok) return ok;
    auto saved = inner_->commit([&](std::vector<ServerSpec>& specs) -> Result<> {
        if (spec.name != name && (std::ranges::find(specs, spec.name, &ServerSpec::name) != specs.end() || inner_->servers.contains(spec.name)))
            return taken(spec.name);
        auto it = std::ranges::find(specs, name, &ServerSpec::name);
        if (it == specs.end()) specs.push_back(spec);
        else *it = spec;
        return {};
    });
    if (!saved) return saved;
    inner_->halt(name);
    return inner_->run(std::move(spec));
}

Result<> Manager::set_enabled(std::string_view name, bool enabled) const {
    auto server = inner_->find(name);
    if (!server) return unknown(name);
    auto saved = inner_->commit([&](std::vector<ServerSpec>& specs) -> Result<> {
        if (auto it = std::ranges::find(specs, name, &ServerSpec::name); it != specs.end()) it->enabled = enabled;
        return {};
    });
    if (!saved) return saved;
    {
        std::lock_guard lock(inner_->mutex);
        server->spec.enabled = enabled;
    }
    if (enabled) server->start(inner_->options);
    else server->stop();
    return {};
}

Result<> Manager::restart(std::string_view name) const {
    auto server = inner_->find(name);
    if (!server) return unknown(name);
    server->start(inner_->options);
    return {};
}

Result<import::Report> Manager::import_found(std::vector<import::Found> found) const {
    import::Report report;
    auto saved = inner_->commit([&](std::vector<ServerSpec>& specs) -> Result<> {
        report = import::plan(specs, std::move(found));
        for (auto& spec : report.imported()) specs.push_back(std::move(spec));
        return {};
    });
    if (!saved) return std::unexpected(saved.error());
    for (auto& spec : report.imported())
        if (auto ok = inner_->run(std::move(spec)); !ok) return std::unexpected(ok.error());
    return report;
}

void Manager::shutdown() const {
    std::vector<std::shared_ptr<Server>> servers;
    {
        std::lock_guard lock(inner_->mutex);
        for (auto& [name, server] : inner_->servers) servers.push_back(server);
    }
    for (auto& server : servers) server->thread.request_stop();
    for (auto& server : servers) server->stop();
}

std::vector<ServerSpec> Manager::specs() const {
    std::lock_guard lock(inner_->mutex);
    std::vector<ServerSpec> out;
    for (const auto& [name, server] : inner_->servers) out.push_back(server->spec);
    return out;
}

std::optional<Status> Manager::status(std::string_view name) const {
    auto server = inner_->find(name);
    if (!server) return std::nullopt;
    std::lock_guard lock(server->mutex);
    return server->status;
}

std::optional<Status> Manager::wait_for(std::string_view name, const std::function<bool(const Status&)>& wanted,
                                        std::chrono::milliseconds timeout) const {
    auto server = inner_->find(name);
    if (!server) return std::nullopt;
    std::unique_lock lock(server->mutex);
    if (!server->status_cv.wait_for(lock, timeout, [&] { return wanted(server->status); })) return std::nullopt;
    return server->status;
}

std::vector<ServerView> Manager::view(const ToolFilter& filter) const {
    std::lock_guard lock(inner_->mutex);
    std::vector<ServerView> out;
    for (const auto& [name, server] : inner_->servers) {
        std::lock_guard server_lock(server->mutex);
        ServerView view{server->spec, server->status, {}};
        for (const auto& tool : server->tools) view.tools.push_back({tool, filter(name, tool.name)});
        out.push_back(std::move(view));
    }
    return out;
}

Result<std::vector<model::Tool>> Manager::tools(std::string_view name, const ToolFilter& filter) const {
    auto server = inner_->find(name);
    if (!server) return std::unexpected(unknown(name).error());
    std::lock_guard lock(server->mutex);
    std::vector<model::Tool> out;
    std::ranges::copy_if(server->tools, std::back_inserter(out), [&](const model::Tool& tool) { return filter(name, tool.name); });
    return out;
}

Result<model::CallToolResult> Manager::call_tool(std::string_view server, std::string_view tool, std::optional<JsonObject> arguments,
                                                 const ToolFilter& filter) const {
    if (!filter(server, tool))
        return fail(Errc::permission_denied, "tool `" + std::string(tool) + "` of server `" + std::string(server) + "` isn't allowed here");
    auto c = inner_->connection(server);
    if (!c) return std::unexpected(c.error());
    json::Object params{{"name", tool}};
    if (arguments) params.emplace_back("arguments", std::move(*arguments));
    return service(server, (*c)->request("tools/call", std::move(params)).and_then(model::CallToolResult::from_json));
}

Result<std::vector<model::Resource>> Manager::list_resources(std::string_view server) const {
    auto c = inner_->connection(server);
    if (!c) return std::unexpected(c.error());
    if (!(*c)->capabilities().find("resources")) return {};
    return service(server, (*c)->list<model::Resource>("resources/list", "resources"));
}

Result<std::vector<model::ResourceContents>> Manager::read_resource(std::string_view server, std::string_view uri) const {
    auto c = inner_->connection(server);
    if (!c) return std::unexpected(c.error());
    auto result = (*c)->request("resources/read", json::Object{{"uri", uri}});
    std::vector<model::ResourceContents> out;
    if (const auto* items = result ? result->find("contents") : nullptr; items && items->as_array())
        for (const auto& item : *items->as_array()) {
            auto parsed = model::ResourceContents::from_json(item);
            if (!parsed) return service(server, Result<std::vector<model::ResourceContents>>(std::unexpected(parsed.error())));
            out.push_back(std::move(*parsed));
        }
    if (!result) return service(server, Result<std::vector<model::ResourceContents>>(std::unexpected(result.error())));
    return out;
}

Result<std::vector<std::pair<contracts::surface::SurfaceUri, model::Resource>>> Manager::surfaces(std::string_view server) const {
    auto resources = list_resources(server);
    if (!resources) return std::unexpected(resources.error());
    std::vector<std::pair<contracts::surface::SurfaceUri, model::Resource>> out;
    for (auto& resource : *resources)
        if (auto uri = surface_uri(resource)) out.emplace_back(std::move(*uri), std::move(resource));
    return out;
}

Result<std::vector<model::Tool>> Manager::probe(const ServerSpec& spec) const {
    if (auto ok = spec.validate(); !ok) return std::unexpected(ok.error());
    auto c = Connection::open(spec, inner_->options.connect_timeout, {});
    if (!c) return std::unexpected(c.error());
    auto tools = (*c)->list<model::Tool>("tools/list", "tools");
    (*c)->close();
    return service(spec.name, std::move(tools));
}

// ---- host tools ----

HostTools::HostTools(Manager manager, ToolFilter filter) : manager_(std::move(manager)), filter_(std::move(filter)) {
    for (auto& server : manager_.view(filter_)) {
        if (server.status.kind != Status::Kind::running) continue;
        const auto& server_name = server.spec.name;
        for (auto& view : server.tools) {
            if (!view.allowed) continue;
            const auto& tool = view.tool;
            auto name = host_tool_name(server_name, tool.name);
            if (routes_.contains(name)) {
                runtime::log::warn("loa_mcp", name + ": two MCP tools map to the same host tool name; keeping the first");
                continue;
            }
            std::string description = tool.description && !tool.description->empty()
                                          ? "[" + server_name + "] " + *tool.description
                                          : "Tool `" + tool.name + "` of the MCP server `" + server_name + "`";
            specs_.push_back(contracts::HostToolSpec{name, std::move(description), json::dump(Json(tool.input_schema))});
            routes_.emplace(std::move(name), std::pair{server_name, tool.name});
        }
    }
}

std::expected<contracts::ToolOutput, std::string> HostTools::run(std::string_view tool, std::string_view args) const {
    auto route = routes_.find(tool);
    if (route == routes_.end()) return std::unexpected("unknown MCP tool `" + std::string(tool) + "`");
    auto parsed = json::parse(args);
    if (!parsed) return std::unexpected("arguments are not JSON: " + parsed.error().msg);
    std::optional<JsonObject> arguments;
    if (const auto* object = parsed->as_object()) arguments = *object;
    else if (!parsed->is_null()) return std::unexpected("arguments must be a JSON object, got " + json::dump(*parsed));
    auto result = manager_.call_tool(route->second.first, route->second.second, std::move(arguments), filter_);
    if (!result) return std::unexpected(result.error().msg);
    auto output = result->to_output();
    if (output.is_error) return std::unexpected(output.joined_text());
    return output;
}

contracts::Awaitable<std::expected<std::string, std::string>> HostTools::call(std::string, std::string tool, std::string args) const {
    co_return co_await runtime::offload([self = *this, tool = std::move(tool), args = std::move(args)] {
        return self.run(tool, args).transform([](const contracts::ToolOutput& output) { return output.joined_text(); });
    });
}

contracts::Awaitable<std::expected<std::vector<contracts::OutputBlock>, std::string>> HostTools::call_content(std::string, std::string tool,
                                                                                                             std::string args) const {
    co_return co_await runtime::offload([self = *this, tool = std::move(tool), args = std::move(args)] {
        return self.run(tool, args).transform([](contracts::ToolOutput&& output) { return std::move(output.blocks); });
    });
}

} // namespace loa::mcp
