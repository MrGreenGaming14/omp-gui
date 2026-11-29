#include "browser/cdp.hpp"

#include <asio/as_tuple.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>

#include <libwebsockets.h>

#include <atomic>
#include <charconv>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#include "loa/runtime/log.hpp"

namespace loa::surfaces::browser::cdp {

namespace json = loa::runtime::json;
using namespace asio::experimental::awaitable_operators;

namespace {

constexpr auto use_tuple = asio::as_tuple(asio::use_awaitable);

// Largest message accepted from Chrome (screenshots of big pages run to tens of MB).
constexpr std::size_t MAX_MESSAGE = 512ULL << 20;
constexpr std::size_t MAX_QUEUED = 4096;

using Signal = asio::experimental::concurrent_channel<void(asio::error_code)>;
using Opened = asio::experimental::concurrent_channel<void(asio::error_code, std::string)>;

struct Reply {
    explicit Reply(const asio::any_io_executor& ex) : signal(ex, 1) {}
    std::optional<Result<Value>> result;
    Signal signal;
};

struct Subscription {
    std::uint64_t token;
    std::string session;
    std::string method;
    std::shared_ptr<EventHandler> handler;
};

std::string error_text(const Value& error) {
    const auto* message = error.find("message");
    std::string text = message && message->as_string() ? *message->as_string() : json::dump(error);
    if (const auto* data = error.find("data"); data && data->as_string()) text += ": " + *data->as_string();
    return text;
}

int callback(lws* wsi, lws_callback_reasons reason, void* user, void* in, std::size_t len);

const lws_protocols PROTOCOLS[] = {{"cdp", callback, 0, 0, 0, nullptr, 0}, LWS_PROTOCOL_LIST_TERM};

} // namespace

// libwebsockets runs the socket on its own service thread; `mutex` guards
// everything that thread shares with callers, including the context's lifetime.
struct Connection::Impl : std::enable_shared_from_this<Connection::Impl> {
    explicit Impl(const asio::any_io_executor& ex) : opened(ex, 1) {}

    lws_context* ctx = nullptr;
    lws* wsi = nullptr;
    Opened opened;
    std::string incoming;
    std::deque<std::string> outgoing; // each prefixed by LWS_PRE spare bytes

    mutable std::mutex mutex;
    std::map<std::int64_t, std::shared_ptr<Reply>> pending;
    std::vector<Subscription> subscriptions;
    std::atomic<std::int64_t> next_id{0};
    std::atomic<std::uint64_t> next_token{0};
    std::atomic<bool> closed{false};

    // Services the socket until `shutdown`, then frees the context; owns a reference meanwhile.
    void run() {
        std::thread([self = shared_from_this()] {
            while (!self->closed) lws_service(self->ctx, 0);
            lws_context* ctx = nullptr;
            {
                std::lock_guard lock(self->mutex);
                std::swap(ctx, self->ctx);
            }
            lws_context_destroy(ctx);
        }).detach();
    }

    int on_event(lws_callback_reasons reason, void* in, std::size_t len) {
        switch (reason) {
        case LWS_CALLBACK_CLIENT_ESTABLISHED: opened.try_send(asio::error_code{}, std::string()); break;
        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
            opened.try_send(asio::error::connection_refused, in ? std::string(static_cast<const char*>(in), len) : "connection failed");
            shutdown();
            break;
        case LWS_CALLBACK_CLIENT_CLOSED: shutdown(); break;
        case LWS_CALLBACK_CLIENT_RECEIVE:
            incoming.append(static_cast<const char*>(in), len);
            if (incoming.size() > MAX_MESSAGE) return -1;
            if (lws_is_final_fragment(wsi)) dispatch(std::exchange(incoming, {}));
            break;
        case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
            std::lock_guard lock(mutex);
            if (wsi && !closed && !outgoing.empty()) lws_callback_on_writable(wsi);
            break;
        }
        case LWS_CALLBACK_CLIENT_WRITEABLE: {
            if (closed) return -1;
            std::string frame;
            {
                std::lock_guard lock(mutex);
                if (outgoing.empty()) break;
                frame = std::move(outgoing.front());
                outgoing.pop_front();
                if (!outgoing.empty()) lws_callback_on_writable(wsi);
            }
            auto* body = reinterpret_cast<unsigned char*>(frame.data()) + LWS_PRE;
            if (lws_write(wsi, body, frame.size() - LWS_PRE, LWS_WRITE_TEXT) < 0) return -1;
            break;
        }
        default: break;
        }
        return 0;
    }

    void dispatch(const std::string& text) {
        auto parsed = json::parse(text);
        if (!parsed) {
            loa::runtime::log::debug("loa_surfaces::browser", "devtools message is not JSON");
            return;
        }
        const Value& msg = *parsed;
        if (const auto* id = msg.find("id"); id && id->as_i64()) {
            std::shared_ptr<Reply> reply;
            {
                std::lock_guard lock(mutex);
                auto it = pending.find(*id->as_i64());
                if (it == pending.end()) return;
                reply = it->second;
                pending.erase(it);
                if (const auto* error = msg.find("error")) {
                    reply->result = std::unexpected(BrowserError::cdp(error_text(*error)));
                } else if (const auto* result = msg.find("result")) {
                    reply->result = *result;
                } else {
                    reply->result = Value(json::Object{});
                }
            }
            reply->signal.try_send(asio::error_code{});
            return;
        }
        const auto* method = msg.find("method");
        if (!method || !method->as_string()) return;
        const auto* session = msg.find("sessionId");
        const std::string session_id = session && session->as_string() ? *session->as_string() : std::string();
        std::vector<std::shared_ptr<EventHandler>> handlers;
        {
            std::lock_guard lock(mutex);
            for (const auto& s : subscriptions)
                if (s.session == session_id && s.method == *method->as_string()) handlers.push_back(s.handler);
        }
        static const Value empty = json::Object{};
        const auto* params = msg.find("params");
        for (const auto& h : handlers) (*h)(params ? *params : empty);
    }

    // Fails every pending call and stops the service thread. Idempotent.
    void shutdown() {
        if (closed) return; // destroying the context reports the close again
        std::map<std::int64_t, std::shared_ptr<Reply>> failed;
        {
            std::lock_guard lock(mutex);
            if (closed.exchange(true)) return;
            if (ctx) lws_cancel_service(ctx);
            failed.swap(pending);
            for (auto& [_, reply] : failed) reply->result = std::unexpected(BrowserError::cdp("connection closed"));
        }
        for (auto& [_, reply] : failed) reply->signal.try_send(asio::error_code{});
    }

    std::int64_t enqueue_call(const std::string& method, Value params, const std::string& session,
                              std::shared_ptr<Reply> reply) {
        const auto id = next_id.fetch_add(1) + 1;
        Value msg = json::Object{};
        msg.set("id", id);
        msg.set("method", method);
        msg.set("params", std::move(params));
        if (!session.empty()) msg.set("sessionId", session);
        std::lock_guard lock(mutex);
        if (closed) {
            if (reply) {
                reply->result = std::unexpected(BrowserError::cdp("connection closed"));
                reply->signal.try_send(asio::error_code{});
            }
            return id;
        }
        if (reply) pending.emplace(id, reply);
        if (outgoing.size() >= MAX_QUEUED) {
            loa::runtime::log::warn("loa_surfaces::browser", "devtools send queue full or closed");
            return id;
        }
        outgoing.push_back(std::string(LWS_PRE, '\0') + json::dump(msg));
        lws_cancel_service(ctx);
        return id;
    }
};

namespace {

int callback(lws* wsi, lws_callback_reasons reason, void*, void* in, std::size_t len) {
    auto* impl = wsi ? static_cast<Connection::Impl*>(lws_context_user(lws_get_context(wsi))) : nullptr;
    return impl ? impl->on_event(reason, in, len) : 0;
}

} // namespace

Connection::~Connection() { close(); }

asio::awaitable<Result<std::shared_ptr<Connection>>> Connection::connect(asio::any_io_executor executor, std::string url) {
    constexpr std::string_view scheme = "ws://";
    if (!url.starts_with(scheme)) co_return std::unexpected(BrowserError::cdp("not a ws:// url: " + url));
    const auto rest = std::string_view(url).substr(scheme.size());
    const auto slash = rest.find('/');
    const std::string authority(rest.substr(0, slash));
    const std::string path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    const auto colon = authority.rfind(':');
    int port = 0;
    if (colon == std::string::npos ||
        std::from_chars(authority.data() + colon + 1, authority.data() + authority.size(), port).ec != std::errc{})
        co_return std::unexpected(BrowserError::cdp("no port in " + url));
    const std::string host = authority.substr(0, colon);

    static std::once_flag quiet;
    std::call_once(quiet, [] { lws_set_log_level(LLL_ERR, nullptr); });
    auto impl = std::make_shared<Impl>(executor);
    lws_context_creation_info info{};
    info.port = CONTEXT_PORT_NO_LISTEN;
    info.protocols = PROTOCOLS;
    info.user = impl.get();
    impl->ctx = lws_create_context(&info);
    if (!impl->ctx) co_return std::unexpected(BrowserError::cdp("connecting to " + url + ": no websocket context"));
    lws_client_connect_info ci{};
    ci.context = impl->ctx;
    ci.address = host.c_str();
    ci.port = port;
    ci.path = path.c_str();
    ci.host = authority.c_str();
    ci.local_protocol_name = "cdp";
    ci.pwsi = &impl->wsi;
    if (!lws_client_connect_via_info(&ci)) {
        lws_context_destroy(impl->ctx);
        co_return std::unexpected(BrowserError::cdp("connecting to " + url + ": connection failed"));
    }
    impl->run();
    auto connection = std::shared_ptr<Connection>(new Connection(impl));
    auto [ec, why] = co_await impl->opened.async_receive(use_tuple);
    if (ec) co_return std::unexpected(BrowserError::cdp("connecting to " + url + ": " + (why.empty() ? ec.message() : why)));
    co_return connection;
}

asio::awaitable<Result<Value>> Connection::call(std::string method, Value params, std::string session,
                                                std::chrono::milliseconds timeout) {
    auto executor = co_await asio::this_coro::executor;
    auto reply = std::make_shared<Reply>(executor);
    const auto id = impl_->enqueue_call(method, std::move(params), session, reply);
    asio::steady_timer timer(executor, timeout);
    auto done = co_await (reply->signal.async_receive(use_tuple) || timer.async_wait(use_tuple));
    std::lock_guard lock(impl_->mutex);
    if (done.index() == 1) {
        impl_->pending.erase(id);
        if (!reply->result) co_return std::unexpected(BrowserError::cdp("request timed out: " + method));
    }
    if (!reply->result) co_return std::unexpected(BrowserError::cdp("no reply to " + method));
    co_return std::move(*reply->result);
}

void Connection::send(std::string method, Value params, std::string session) {
    impl_->enqueue_call(method, std::move(params), session, nullptr);
}

std::uint64_t Connection::subscribe(std::string session, std::string method, EventHandler handler) {
    const auto token = impl_->next_token.fetch_add(1) + 1;
    std::lock_guard lock(impl_->mutex);
    impl_->subscriptions.push_back(
        {token, std::move(session), std::move(method), std::make_shared<EventHandler>(std::move(handler))});
    return token;
}

void Connection::unsubscribe(std::uint64_t token) {
    std::lock_guard lock(impl_->mutex);
    std::erase_if(impl_->subscriptions, [&](const Subscription& s) { return s.token == token; });
}

bool Connection::closed() const { return impl_->closed.load(); }

void Connection::close() { impl_->shutdown(); }

std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view text) {
    while (!text.empty() && text.back() == '=') text.remove_suffix(1);
    if (text.size() % 4 == 1) return std::nullopt;
    static constexpr std::string_view ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<std::uint8_t> out;
    out.reserve(text.size() * 3 / 4);
    std::uint32_t acc = 0;
    int bits = 0;
    for (char c : text) {
        const auto v = ALPHABET.find(c);
        if (v == std::string_view::npos) return std::nullopt;
        acc = (acc << 6) | std::uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(std::uint8_t((acc >> bits) & 0xff));
        }
    }
    return out;
}

} // namespace loa::surfaces::browser::cdp
