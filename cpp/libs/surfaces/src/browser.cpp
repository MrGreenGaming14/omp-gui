#include "loa/surfaces/browser.hpp"

#include <asio.hpp>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/experimental/concurrent_channel.hpp>
#include <libwebsockets.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <set>
#include <thread>

#include "loa/runtime/executor.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/fs.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/proc.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/runtime/time.hpp"
#include "loa/surfaces/pixels.hpp"

#if defined(__linux__)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <xcb/xcb.h>

#include <bit>
#endif

namespace loa::surfaces::browser {

namespace exec = runtime::exec;
namespace log = runtime::log;
using namespace asio::experimental::awaitable_operators;
using Size = std::pair<std::uint32_t, std::uint32_t>;
using Signal = asio::experimental::concurrent_channel<void(asio::error_code)>;
template <typename T> using Awaitable = asio::awaitable<T>;

// Runs `work` on `ex` and waits for it; never call from `ex`'s own threads.
template <typename T> T block_on(const asio::any_io_executor& ex, Awaitable<T> work) {
    return asio::co_spawn(ex, std::move(work), asio::use_future).get();
}

namespace {

constexpr std::string_view LOG = "loa_surfaces::browser";
constexpr auto use_tuple = asio::as_tuple(asio::use_awaitable);

// CDP params from `key, value` pairs: g++ 13 hits an internal error on braced lists in coroutines.
inline void add_params(json::Value&) {}
template <typename V, typename... Rest>
void add_params(json::Value& out, std::string_view key, V&& value, Rest&&... rest) {
    out.set(key, json::Value(std::forward<V>(value)));
    add_params(out, std::forward<Rest>(rest)...);
}
template <typename... A>
json::Value params(A&&... a) {
    json::Value out{json::Object()};
    add_params(out, std::forward<A>(a)...);
    return out;
}

std::optional<Bytes> base64_decode(std::string_view text) {
    static constexpr std::string_view ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    while (text.ends_with('=')) text.remove_suffix(1);
    Bytes out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (char c : text) {
        const auto v = ALPHABET.find(c);
        if (v == std::string_view::npos) return std::nullopt;
        acc = (acc << 6) | std::uint32_t(v);
        if ((bits += 6) >= 8) out.push_back(std::uint8_t((acc >> (bits -= 8)) & 0xff));
    }
    if (text.size() % 4 == 1) return std::nullopt;
    return out;
}

// ---- discovery ----------------------------------------------------------------------------

constexpr std::array<std::string_view, 7> PATH_NAMES = {"google-chrome-stable", "google-chrome", "chromium", "chromium-browser",
                                                        "chrome", "msedge", "chrome-headless-shell"};
#if !defined(_WIN32)
constexpr std::array<std::string_view, 4> FIXED_PATHS = {"/opt/google/chrome/chrome", "/usr/lib/chromium/chromium",
                                                         "/usr/lib/chromium-browser/chromium-browser", "/snap/bin/chromium"};
constexpr std::array<std::string_view, 1> PLAYWRIGHT_CHROMIUM = {"chrome-linux64/chrome"};
constexpr std::array<std::string_view, 1> PLAYWRIGHT_SHELL = {"chrome-headless-shell-linux64/chrome-headless-shell"};
constexpr char PATH_SEPARATOR = ':';
#else
constexpr std::array<std::pair<std::string_view, std::string_view>, 6> WINDOWS_INSTALLS = {{
    {"ProgramFiles", R"(Google\Chrome\Application\chrome.exe)"}, {"ProgramFiles(x86)", R"(Google\Chrome\Application\chrome.exe)"},
    {"LOCALAPPDATA", R"(Google\Chrome\Application\chrome.exe)"}, {"ProgramFiles(x86)", R"(Microsoft\Edge\Application\msedge.exe)"},
    {"ProgramFiles", R"(Microsoft\Edge\Application\msedge.exe)"}, {"LOCALAPPDATA", R"(Microsoft\Edge\Application\msedge.exe)"},
}};
constexpr std::array<std::string_view, 2> PLAYWRIGHT_CHROMIUM = {"chrome-win64/chrome.exe", "chrome-win/chrome.exe"};
constexpr std::array<std::string_view, 2> PLAYWRIGHT_SHELL = {"chrome-headless-shell-win64/chrome-headless-shell.exe",
                                                              "chrome-headless-shell-win/chrome-headless-shell.exe"};
constexpr char PATH_SEPARATOR = ';';
#endif

std::optional<std::string> getenv_str(std::string_view name) {
    if (const char* v = std::getenv(std::string(name).c_str())) return std::string(v);
    return std::nullopt;
}

std::vector<Path> split_paths(std::string_view value) {
    std::vector<Path> out;
    for (std::size_t start = 0;;) {
        const auto end = value.find(PATH_SEPARATOR, start);
        out.emplace_back(std::string(value.substr(start, end == std::string_view::npos ? end : end - start)));
        if (end == std::string_view::npos) return out;
        start = end + 1;
    }
}

// Playwright's `chromium-<rev>` and `chromium_headless_shell-<rev>`: full Chromium first, newest first.
std::vector<Path> playwright_browsers(const Path& cache, bool headed) {
    std::error_code ec;
    std::vector<std::tuple<int, std::uint64_t, Path>> found;
    for (const auto& entry : std::filesystem::directory_iterator(cache, ec)) {
        const auto name = entry.path().filename().string();
        const auto dash = name.rfind('-');
        std::uint64_t rev = 0;
        if (dash == std::string::npos || std::from_chars(name.data() + dash + 1, name.data() + name.size(), rev).ptr != name.data() + name.size() ||
            dash + 1 == name.size())
            continue;
        const std::string_view kind(name.data(), dash);
        const int rank = kind == "chromium" ? 0 : kind == "chromium_headless_shell" && !headed ? 1 : -1;
        if (rank < 0) continue;
        for (auto relative : rank == 0 ? std::span(PLAYWRIGHT_CHROMIUM) : std::span(PLAYWRIGHT_SHELL))
            if (auto exe = entry.path() / relative; exec::is_executable(exe)) {
                found.emplace_back(rank, ~rev, std::move(exe));
                break;
            }
    }
    std::ranges::sort(found);
    std::vector<Path> out;
    for (auto& f : found) out.push_back(std::move(std::get<2>(f)));
    return out;
}

// ---- input --------------------------------------------------------------------------------

struct KeyDefinition {
    std::string key;
    std::int64_t key_code = 0;
    std::string code;
    const char* text = nullptr;
};

// Puppeteer's US layout. Lookups take the first match, so order matters within a key or a code;
// an empty code is the key itself.
constexpr std::tuple<std::string_view, std::int64_t, std::string_view> NAMED_KEYS[] = {
    {"Power", 0, ""}, {"Eject", 0, ""}, {"Cancel", 3, "Abort"}, {"Help", 6, ""}, {"Backspace", 8, ""}, {"Tab", 9, ""}, {"Clear", 12, "Numpad5"},
    {"Enter", 13, ""}, {"Shift", 16, "ShiftLeft"}, {"Shift", 16, "ShiftRight"}, {"Control", 17, "ControlLeft"}, {"Control", 17, "ControlRight"},
    {"Alt", 18, "AltLeft"}, {"Alt", 18, "AltRight"}, {"Pause", 19, ""}, {"CapsLock", 20, ""}, {"Escape", 27, ""}, {"Convert", 28, ""},
    {"NonConvert", 29, ""}, {" ", 32, "Space"}, {"PageUp", 33, "Numpad9"}, {"PageUp", 33, ""}, {"PageDown", 34, "Numpad3"}, {"PageDown", 34, ""},
    {"End", 35, ""}, {"End", 35, "Numpad1"}, {"Home", 36, ""}, {"Home", 36, "Numpad7"}, {"ArrowLeft", 37, ""}, {"ArrowLeft", 37, "Numpad4"},
    {"ArrowUp", 38, "Numpad8"}, {"ArrowUp", 38, ""}, {"ArrowRight", 39, ""}, {"ArrowRight", 39, "Numpad6"}, {"ArrowDown", 40, "Numpad2"},
    {"ArrowDown", 40, ""}, {"Select", 41, ""}, {"Execute", 43, "Open"}, {"PrintScreen", 44, ""}, {"Insert", 45, ""}, {"Insert", 45, "Numpad0"},
    {"Delete", 46, ""}, {"", 46, "NumpadDecimal"}, {"Meta", 91, "MetaLeft"}, {"Meta", 92, "MetaRight"}, {"ContextMenu", 93, ""},
    {"*", 106, "NumpadMultiply"}, {"+", 107, "NumpadAdd"}, {"-", 109, "NumpadSubtract"}, {"/", 111, "NumpadDivide"}, {"NumLock", 144, ""},
    {"ScrollLock", 145, ""}, {"AudioVolumeMute", 173, ""}, {"AudioVolumeDown", 174, ""}, {"AudioVolumeUp", 175, ""}, {"MediaTrackNext", 176, ""},
    {"MediaTrackPrevious", 177, ""}, {"MediaStop", 178, ""}, {"MediaPlayPause", 179, ""}, {";", 186, "Semicolon"}, {"=", 187, "Equal"},
    {"=", 187, "NumpadEqual"}, {",", 188, "Comma"}, {"-", 189, "Minus"}, {".", 190, "Period"}, {"/", 191, "Slash"}, {"`", 192, "Backquote"},
    {"[", 219, "BracketLeft"}, {"\\", 220, "Backslash"}, {"]", 221, "BracketRight"}, {"'", 222, "Quote"}, {"AltGraph", 225, ""}, {"CrSel", 247, "Props"},
    {"Accept", 30, "undefined"}, {"ModeChange", 31, "undefined"}, {"Print", 42, "undefined"}, {"Attn", 246, "undefined"}, {"ExSel", 248, "undefined"},
    {"EraseEof", 249, "undefined"}, {"Play", 250, "undefined"}, {"ZoomOut", 251, "undefined"}, {":", 186, "Semicolon"}, {"<", 188, "Comma"},
    {"_", 189, "Minus"}, {">", 190, "Period"}, {"?", 191, "Slash"}, {"~", 192, "Backquote"}, {"{", 219, "BracketLeft"}, {"|", 220, "Backslash"},
    {"}", 221, "BracketRight"}, {"\"", 222, "Quote"}};

const std::vector<KeyDefinition>& layout() {
    static const std::vector<KeyDefinition> table = [] {
        std::vector<KeyDefinition> t;
        for (int i = 0; i < 10; ++i) t.push_back({std::string(1, char('0' + i)), 48 + i, "Digit" + std::to_string(i)});
        for (const auto& [key, key_code, code] : NAMED_KEYS)
            t.push_back({std::string(key), key_code, std::string(code.empty() ? key : code), key == "Enter" ? "\r" : nullptr});
        for (int i = 0; i < 26; ++i) t.push_back({std::string(1, char('a' + i)), 65 + i, std::string("Key") + char('A' + i)});
        for (int i = 1; i <= 24; ++i) t.push_back({"F" + std::to_string(i), 111 + i, "F" + std::to_string(i)});
        for (int i = 0; i < 10; ++i) // no "*": the keypad's comes first
            if (i != 8) t.push_back({std::string(1, ")!@#$%^&*("[i]), 48 + i, "Digit" + std::to_string(i)});
        for (int i = 0; i < 26; ++i) t.push_back({std::string(1, char('A' + i)), 65 + i, std::string("Key") + char('A' + i)});
        return t;
    }();
    return table;
}

struct ButtonInfo {
    cs::MouseButton button;
    std::string_view cdp;
    std::int64_t bit;
};
constexpr std::array<ButtonInfo, 5> BUTTONS = {{{cs::MouseButton::Left, "left", 1}, {cs::MouseButton::Right, "right", 2},
                                                {cs::MouseButton::Middle, "middle", 4}, {cs::MouseButton::Back, "back", 8},
                                                {cs::MouseButton::Forward, "forward", 16}}};

std::int64_t modifier_bits(cs::Modifiers m) { return std::int64_t{m.alt} | std::int64_t{m.ctrl} << 1 | std::int64_t{m.meta} << 2 | std::int64_t{m.shift} << 3; }

json::Value mouse(std::string_view type, float x, float y, std::int64_t held, std::optional<cs::Modifiers> mods) {
    json::Value p = json::Object{{"type", std::string(type)}, {"x", double(x)}, {"y", double(y)}, {"buttons", held}, {"pointerType", "mouse"}};
    if (mods) p.set("modifiers", modifier_bits(*mods));
    return p;
}

// C0, DEL and C1 only.
bool all_control(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x20 || c == 0x7f) continue;
        if (c == 0xc2 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) >= 0x80 && static_cast<unsigned char>(text[i + 1]) <= 0x9f) {
            ++i;
            continue;
        }
        return false;
    }
    return true;
}

// ---- outline ------------------------------------------------------------------------------

constexpr std::array<std::string_view, 18> INTERACTIVE_ROLES = {
    "button", "checkbox", "combobox", "link", "listbox", "menuitem", "menuitemcheckbox", "menuitemradio", "option",
    "radio", "searchbox", "slider", "spinbutton", "switch", "tab", "textbox", "treeitem", "MenuListPopup"};

double number(const json::Value* v) { return v && v->as_f64() ? *v->as_f64() : 0; }
const json::Value* at(const json::Value* v, std::string_view key) { return v ? v->find(key) : nullptr; }

// Layout box of every laid-out node by backend node id, in viewport coordinates.
std::unordered_map<std::int64_t, Bounds> layout_boxes(const json::Value& doc) {
    std::unordered_map<std::int64_t, Bounds> boxes;
    const double sx = number(doc.find("scrollOffsetX")), sy = number(doc.find("scrollOffsetY"));
    const auto* ids = at(at(&doc, "nodes"), "backendNodeId");
    const auto* index = at(at(&doc, "layout"), "nodeIndex");
    const auto* bounds = at(at(&doc, "layout"), "bounds");
    if (!ids || !ids->as_array() || !index || !index->as_array() || !bounds || !bounds->as_array()) return boxes;
    const auto &idx = *index->as_array(), &rects = *bounds->as_array(), &backend = *ids->as_array();
    for (std::size_t i = 0; i < std::min(idx.size(), rects.size()); ++i) {
        const auto node = idx[i].as_i64();
        const auto* r = rects[i].as_array();
        if (!node || *node < 0 || std::size_t(*node) >= backend.size() || !r || r->size() != 4) continue;
        if (const auto id = backend[std::size_t(*node)].as_i64()) // text runs follow their element: keep the first box
            boxes.try_emplace(*id, Bounds{float(number(&(*r)[0]) - sx), float(number(&(*r)[1]) - sy), float(number(&(*r)[2])), float(number(&(*r)[3]))});
    }
    return boxes;
}

const std::string* ax_value(const json::Value& node, std::string_view field) {
    const auto* v = at(node.find(field), "value");
    return v ? v->as_string() : nullptr;
}

// ---- CDP over libwebsockets ---------------------------------------------------------------

constexpr std::size_t MAX_MESSAGE = 512ULL << 20, MAX_QUEUED = 4096;
constexpr auto REQUEST_TIMEOUT = std::chrono::seconds(30);

int lws_callback(lws* wsi, lws_callback_reasons reason, void* user, void* in, std::size_t len);
const lws_protocols PROTOCOLS[] = {{"cdp", lws_callback, 0, 0, 0, nullptr, 0}, LWS_PROTOCOL_LIST_TERM};

// A DevTools connection; pages are flat sessions on it. libwebsockets services the socket on its
// own thread; `mutex` guards what that thread shares with callers.
class Cdp : public std::enable_shared_from_this<Cdp> {
  public:
    using Handler = std::function<void(const json::Value& params)>;

    static asio::awaitable<Result<std::shared_ptr<Cdp>>> connect(std::string url) {
        const auto rest = std::string_view(url).substr(std::min<std::size_t>(5, url.size()));
        const auto slash = rest.find('/');
        const std::string authority(rest.substr(0, slash)), path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
        const auto colon = authority.rfind(':');
        int port = 0;
        if (!url.starts_with("ws://") || colon == std::string::npos ||
            std::from_chars(authority.data() + colon + 1, authority.data() + authority.size(), port).ec != std::errc{})
            co_return fail(Errc::invalid_argument, "not a ws://host:port url: " + url);
        const std::string host = authority.substr(0, colon);
        static std::once_flag quiet;
        std::call_once(quiet, [] { lws_set_log_level(LLL_ERR, nullptr); });
        auto c = std::shared_ptr<Cdp>(new Cdp(co_await asio::this_coro::executor));
        lws_context_creation_info info{};
        info.port = CONTEXT_PORT_NO_LISTEN;
        info.protocols = PROTOCOLS;
        info.user = c.get();
        c->ctx_ = lws_create_context(&info);
        if (!c->ctx_) co_return fail(Errc::io, "connecting to " + url + ": no websocket context");
        lws_client_connect_info ci{};
        ci.context = c->ctx_;
        ci.address = host.c_str();
        ci.port = port;
        ci.path = path.c_str();
        ci.host = authority.c_str();
        ci.local_protocol_name = "cdp";
        ci.pwsi = &c->wsi_;
        if (!lws_client_connect_via_info(&ci)) {
            lws_context_destroy(std::exchange(c->ctx_, nullptr));
            co_return fail(Errc::io, "connecting to " + url + ": connection failed");
        }
        std::thread([self = c] { // services until closed, then frees the context
            while (!self->closed_) lws_service(self->ctx_, 0);
            lws_context* ctx = nullptr;
            {
                std::lock_guard lock(self->mutex_);
                std::swap(ctx, self->ctx_);
            }
            lws_context_destroy(ctx);
        }).detach();
        auto [ec, why] = co_await c->opened_.async_receive(use_tuple);
        if (ec) co_return fail(Errc::io, "connecting to " + url + ": " + (why.empty() ? ec.message() : why));
        co_return c;
    }

    // Sends `method` on `session` (empty: the browser) and waits for its result.
    asio::awaitable<Result<json::Value>> call(std::string method, json::Value params = json::Object{}, std::string session = {},
                                              std::chrono::milliseconds timeout = REQUEST_TIMEOUT) {
        auto ex = co_await asio::this_coro::executor;
        auto reply = std::make_shared<Reply>(ex);
        const auto id = enqueue(method, std::move(params), session, reply);
        asio::steady_timer timer(ex, timeout);
        auto done = co_await (reply->signal.async_receive(use_tuple) || timer.async_wait(use_tuple));
        std::lock_guard lock(mutex_);
        if (done.index() == 1) pending_.erase(id);
        if (!reply->result) co_return fail(Errc::timeout, "CDP request timed out: " + method);
        co_return std::move(*reply->result);
    }
    void send(std::string method, json::Value params, std::string session) { enqueue(method, std::move(params), session, nullptr); }

    std::uint64_t subscribe(std::string session, std::string method, Handler handler) {
        std::lock_guard lock(mutex_);
        subs_.push_back({++next_token_, std::move(session), std::move(method), std::make_shared<Handler>(std::move(handler))});
        return next_token_;
    }
    void unsubscribe(std::uint64_t token) {
        std::lock_guard lock(mutex_);
        std::erase_if(subs_, [&](const Sub& s) { return s.token == token; });
    }

    // Fails every pending call and stops the service thread. Idempotent.
    void close() {
        if (closed_) return;
        std::map<std::int64_t, std::shared_ptr<Reply>> failed;
        {
            std::lock_guard lock(mutex_);
            if (closed_.exchange(true)) return;
            if (ctx_) lws_cancel_service(ctx_);
            failed.swap(pending_);
        }
        for (auto& [_, r] : failed) r->finish(fail(Errc::closed, "CDP connection closed"));
    }
    ~Cdp() { close(); }

    int on_event(lws_callback_reasons reason, void* in, std::size_t len) {
        switch (reason) {
        case LWS_CALLBACK_CLIENT_ESTABLISHED: opened_.try_send(asio::error_code{}, std::string()); break;
        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR:
            opened_.try_send(asio::error::connection_refused, in ? std::string(static_cast<const char*>(in), len) : "connection failed");
            close();
            break;
        case LWS_CALLBACK_CLIENT_CLOSED: close(); break;
        case LWS_CALLBACK_CLIENT_RECEIVE:
            incoming_.append(static_cast<const char*>(in), len);
            if (incoming_.size() > MAX_MESSAGE) return -1;
            if (lws_is_final_fragment(wsi_)) dispatch(std::exchange(incoming_, {}));
            break;
        case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
            std::lock_guard lock(mutex_);
            if (wsi_ && !closed_ && !outgoing_.empty()) lws_callback_on_writable(wsi_);
            break;
        }
        case LWS_CALLBACK_CLIENT_WRITEABLE: {
            if (closed_) return -1;
            std::string frame;
            {
                std::lock_guard lock(mutex_);
                if (outgoing_.empty()) break;
                frame = std::move(outgoing_.front());
                outgoing_.pop_front();
                if (!outgoing_.empty()) lws_callback_on_writable(wsi_);
            }
            if (lws_write(wsi_, reinterpret_cast<unsigned char*>(frame.data()) + LWS_PRE, frame.size() - LWS_PRE, LWS_WRITE_TEXT) < 0) return -1;
            break;
        }
        default: break;
        }
        return 0;
    }

  private:
    struct Reply {
        explicit Reply(const asio::any_io_executor& ex) : signal(ex, 1) {}
        void finish(Result<json::Value> r) {
            result = std::move(r);
            signal.try_send(asio::error_code{});
        }
        std::optional<Result<json::Value>> result;
        Signal signal;
    };
    struct Sub {
        std::uint64_t token;
        std::string session, method;
        std::shared_ptr<Handler> handler;
    };

    explicit Cdp(const asio::any_io_executor& ex) : opened_(ex, 1) {}

    void dispatch(const std::string& text) {
        auto msg = json::parse(text);
        if (!msg) return log::debug(LOG, "devtools message is not JSON");
        if (const auto* id = msg->find("id"); id && id->as_i64()) {
            std::shared_ptr<Reply> reply;
            {
                std::lock_guard lock(mutex_);
                auto it = pending_.find(*id->as_i64());
                if (it == pending_.end()) return;
                reply = it->second;
                pending_.erase(it);
            }
            if (const auto* error = msg->find("error")) {
                const auto* m = error->find("message");
                const auto* data = error->find("data");
                std::string text = m && m->as_string() ? *m->as_string() : json::dump(*error);
                if (data && data->as_string()) text += ": " + *data->as_string();
                return reply->finish(fail(Errc::protocol, "CDP: " + text));
            }
            const auto* result = msg->find("result");
            return reply->finish(result ? *result : json::Value(json::Object{}));
        }
        const auto* method = msg->find("method");
        if (!method || !method->as_string()) return;
        const auto* session = msg->find("sessionId");
        const std::string sid = session && session->as_string() ? *session->as_string() : std::string();
        std::vector<std::shared_ptr<Handler>> handlers;
        {
            std::lock_guard lock(mutex_);
            for (const auto& s : subs_)
                if (s.session == sid && s.method == *method->as_string()) handlers.push_back(s.handler);
        }
        static const json::Value empty = json::Object{};
        const auto* params = msg->find("params");
        for (const auto& h : handlers) (*h)(params ? *params : empty);
    }

    std::int64_t enqueue(const std::string& method, json::Value params, const std::string& session, std::shared_ptr<Reply> reply) {
        const auto id = ++next_id_;
        json::Value msg = json::Object{{"id", id}, {"method", method}};
        msg.set("params", std::move(params));
        if (!session.empty()) msg.set("sessionId", session);
        std::lock_guard lock(mutex_);
        if (closed_) {
            if (reply) reply->finish(fail(Errc::closed, "CDP connection closed"));
            return id;
        }
        if (reply) pending_.emplace(id, reply);
        if (outgoing_.size() >= MAX_QUEUED) {
            log::warn(LOG, "devtools send queue full");
            return id;
        }
        outgoing_.push_back(std::string(LWS_PRE, '\0') + json::dump(msg));
        lws_cancel_service(ctx_);
        return id;
    }

    lws_context* ctx_ = nullptr;
    lws* wsi_ = nullptr;
    asio::experimental::concurrent_channel<void(asio::error_code, std::string)> opened_;
    std::string incoming_;
    std::deque<std::string> outgoing_; // each prefixed by LWS_PRE spare bytes
    std::mutex mutex_;
    std::map<std::int64_t, std::shared_ptr<Reply>> pending_;
    std::vector<Sub> subs_;
    std::atomic<std::int64_t> next_id_{0};
    std::uint64_t next_token_ = 0;
    std::atomic<bool> closed_{false};
};

int lws_callback(lws* wsi, lws_callback_reasons reason, void*, void* in, std::size_t len) {
    auto* c = wsi ? static_cast<Cdp*>(lws_context_user(lws_get_context(wsi))) : nullptr;
    return c ? c->on_event(reason, in, len) : 0;
}

struct Page {
    std::shared_ptr<Cdp> conn;
    std::string target_id, session_id;
    asio::awaitable<Result<json::Value>> call(std::string method, json::Value params = json::Object{}) const {
        return conn->call(std::move(method), std::move(params), session_id);
    }
};

Result<json::Value> field(Result<json::Value> r, std::string_view name) {
    if (!r) return r;
    if (const auto* v = r->find(name)) return *v;
    return fail(Errc::protocol, "CDP reply without " + std::string(name));
}

// One device pixel per CSS pixel, so surface coordinates are CSS pixels.
asio::awaitable<Result<json::Value>> set_viewport(const Page& page, Size size) {
    return page.call("Emulation.setDeviceMetricsOverride", json::Object{{"width", std::int64_t(size.first)}, {"height", std::int64_t(size.second)},
                                                                         {"deviceScaleFactor", 1.0}, {"mobile", false}});
}

asio::awaitable<Result<json::Value>> evaluate(const Page& page, std::string expression) {
    auto r = co_await page.call("Runtime.evaluate", params("expression", std::move(expression), "returnByValue", true, "awaitPromise", true));
    if (!r) co_return r;
    if (const auto* ex = r->find("exceptionDetails")) {
        const auto* text = ex->find("text");
        co_return fail(Errc::rejected, "script: " + (text && text->as_string() ? *text->as_string() : json::dump(*ex)));
    }
    const auto* value = at(r->find("result"), "value");
    co_return value ? *value : json::Value();
}

asio::awaitable<void> sleep(std::chrono::milliseconds d) {
    asio::steady_timer t(co_await asio::this_coro::executor, d);
    co_await t.async_wait(use_tuple);
}

// ---- child processes ----------------------------------------------------------------------

// Reads a child's stream to its end on a thread, logging lines and keeping the first that matches.
struct Lines {
    std::mutex mutex;
    std::optional<std::string> found;
    std::string before; // unmatched output up to the match
    bool ended = false;

    static std::shared_ptr<Lines> watch(std::shared_ptr<runtime::Process> p, bool err, std::function<bool(const std::string&)> match, std::string target) {
        auto lines = std::make_shared<Lines>();
        std::thread([p, lines, err, match = std::move(match), target = std::move(target)] {
            std::array<char, 4096> buf;
            std::string line;
            for (;;) {
                auto n = err ? p->read_err(buf) : p->read_out(buf);
                if (!n || *n == 0) break;
                for (std::size_t i = 0; i < *n; ++i) {
                    if (buf[i] != '\n') {
                        line.push_back(buf[i]);
                        continue;
                    }
                    std::lock_guard lock(lines->mutex);
                    if (!lines->found && match(line)) lines->found = line;
                    else if (!lines->found) lines->before += line + "\n";
                    else log::debug(target, line);
                    line.clear();
                }
            }
            std::lock_guard lock(lines->mutex);
            lines->ended = true;
        }).detach();
        return lines;
    }

    asio::awaitable<std::optional<std::string>> wait(std::chrono::seconds timeout) {
        for (const auto deadline = std::chrono::steady_clock::now() + timeout; std::chrono::steady_clock::now() < deadline;) {
            {
                std::lock_guard lock(mutex);
                if (found || ended) co_return found;
            }
            co_await sleep(std::chrono::milliseconds(10));
        }
        co_return std::nullopt;
    }
};

// Kills `p` unless it exits within `timeout` after being asked.
asio::awaitable<void> reap(runtime::Process& p, std::chrono::seconds timeout) {
    for (const auto deadline = std::chrono::steady_clock::now() + timeout; std::chrono::steady_clock::now() < deadline;) {
        if (p.try_wait()) co_return;
        co_await sleep(std::chrono::milliseconds(20));
    }
    p.kill_tree();
    (void)p.wait(std::chrono::seconds(5));
}

// ---- the virtual display (Linux) ----------------------------------------------------------

#if defined(__linux__)
struct Xvfb {
    std::shared_ptr<runtime::Process> proc;
    std::uint32_t number = 0;
    Path socket;
    std::string display() const { return ":" + std::to_string(number); }
};

asio::awaitable<Result<Xvfb>> start_xvfb(const VirtualDisplayConfig& config, Size size) {
    auto p = runtime::Process::spawn({.program = config.xvfb,
                                      .args = {"-displayfd", "1", "-screen", "0", std::format("{}x{}x24", size.first, size.second), "-nolisten",
                                               "tcp", "-nocursor", "-noreset"}});
    if (!p) co_return fail(p.error().code, "cannot run " + config.xvfb.string() + ": " + p.error().msg);
    auto proc = std::make_shared<runtime::Process>(std::move(*p));
    (void)Lines::watch(proc, true, [](const std::string&) { return false; }, "xvfb");
    auto lines = Lines::watch(proc, false, [](const std::string&) { return true; }, "xvfb");
    auto line = co_await lines->wait(std::chrono::seconds(15));
    std::uint32_t n = 0;
    const auto text = line.value_or("");
    const auto end = text.find_last_not_of(" \r\t");
    if (!line || text.empty() || std::from_chars(text.data(), text.data() + end + 1, n).ptr != text.data() + end + 1) {
        proc->kill_tree();
        co_return fail(Errc::io, "Xvfb did not report a display");
    }
    co_return Xvfb{proc, n, config.socket_dir / ("X" + std::to_string(n))};
}

// Raw grabs of an X server's root window, diffed so a static page sends only changed rows.
class X11Grab {
  public:
    static Result<std::unique_ptr<X11Grab>> connect(const Path& socket) {
        const auto path = socket.string();
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (path.size() >= sizeof addr.sun_path) return fail(Errc::invalid_argument, "socket path too long: " + path);
        std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
        const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0 || ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
            const int e = errno;
            if (fd >= 0) ::close(fd);
            return fail(Errc::io, "connecting to " + path + ": " + std::strerror(e));
        }
        std::unique_ptr<X11Grab> g(new X11Grab(xcb_connect_to_fd(fd, nullptr))); // owns fd from here
        if (xcb_connection_has_error(g->conn_)) return fail(Errc::io, "X11 connection failed");
        const xcb_setup_t* setup = xcb_get_setup(g->conn_);
        auto roots = xcb_setup_roots_iterator(setup);
        if (roots.rem == 0) return fail(Errc::unsupported, "the X server has no screen");
        const xcb_screen_t* screen = roots.data;
        std::uint8_t bits = 0;
        for (auto it = xcb_setup_pixmap_formats_iterator(setup); it.rem && !bits; xcb_format_next(&it))
            if (it.data->depth == screen->root_depth) bits = it.data->bits_per_pixel;
        const xcb_visualtype_t* visual = nullptr;
        for (auto d = xcb_screen_allowed_depths_iterator(screen); d.rem && !visual; xcb_depth_next(&d))
            for (auto v = xcb_depth_visuals_iterator(d.data); v.rem && !visual; xcb_visualtype_next(&v))
                if (v.data->visual_id == screen->root_visual) visual = v.data;
        if (bits != 32 || !visual) return fail(Errc::unsupported, std::format("X11: {} bits per pixel, only 32 is supported", bits));
        const bool msb = setup->image_byte_order == XCB_IMAGE_ORDER_MSB_FIRST;
        std::uint32_t masks[3] = {visual->red_mask, visual->green_mask, visual->blue_mask};
        for (int i = 0; i < 3; ++i) {
            const int shift = masks[i] == 0 ? 32 : std::countr_zero(masks[i]);
            if (shift >= 32 || (masks[i] >> shift) != 0xff || shift % 8) return fail(Errc::unsupported, std::format("X11: channel mask {:#x}", masks[i]));
            g->layout_[i] = msb ? 3 - shift / 8 : shift / 8;
        }
        g->root_ = screen->root;
        g->screen_ = {screen->width_in_pixels, screen->height_in_pixels};
        return g;
    }
    ~X11Grab() { xcb_disconnect(conn_); }
    Size screen() const { return screen_; }

    // The top-left `size` as RGBA: none when unchanged, a band of changed rows, or (keyframe,
    // resized) the whole picture.
    Result<std::optional<cs::Frame>> grab(Size size, bool keyframe) {
        const std::uint32_t w = std::min(size.first, screen_.first), h = std::min(size.second, screen_.second);
        if (w == 0 || h == 0) return std::nullopt;
        xcb_generic_error_t* error = nullptr;
        auto* reply = xcb_get_image_reply(conn_, xcb_get_image(conn_, XCB_IMAGE_FORMAT_Z_PIXMAP, root_, 0, 0, std::uint16_t(w), std::uint16_t(h), ~0U), &error);
        if (!reply) {
            const int code = error ? error->error_code : 0;
            std::free(error);
            return fail(Errc::io, std::format("X11 GetImage failed ({})", code));
        }
        const auto* src = xcb_get_image_data(reply);
        const auto len = std::size_t(xcb_get_image_data_length(reply)), row = std::size_t(w) * 4;
        Bytes full(len);
        for (std::size_t i = 0; i + 3 < len; i += 4) full[i] = src[i + layout_[0]], full[i + 1] = src[i + layout_[1]], full[i + 2] = src[i + layout_[2]], full[i + 3] = 255;
        std::free(reply);
        if (len != row * h) return fail(Errc::protocol, std::format("X11 GetImage sent {} bytes for {}x{}", len, w, h));
        std::optional<std::pair<std::uint32_t, std::uint32_t>> band;
        if (!keyframe && prev_size_ == Size{w, h} && !(band = changed_rows(prev_, full, w))) return std::nullopt;
        prev_ = full;
        prev_size_ = {w, h};
        if (band && (band->first > 0 || band->second + 1 < h))
            return cs::Frame{0, 0, 0, w, h, {0, band->first, w, band->second + 1 - band->first}, cs::Encoding::Rgba, false,
                             Bytes(full.begin() + std::ptrdiff_t(band->first * row), full.begin() + std::ptrdiff_t((band->second + 1) * row))};
        return cs::Frame{0, 0, 0, w, h, {0, 0, w, h}, cs::Encoding::Rgba, true, std::move(full)};
    }

  private:
    explicit X11Grab(xcb_connection_t* c) : conn_(c) {}
    xcb_connection_t* conn_;
    std::uint32_t root_ = 0;
    Size screen_;
    std::size_t layout_[3] = {};
    Bytes prev_;
    Size prev_size_;
};
#endif

// ---- Chrome -------------------------------------------------------------------------------

constexpr auto CLOSE_TIMEOUT = std::chrono::seconds(5);
constexpr auto LAUNCH_TIMEOUT = std::chrono::seconds(20);
constexpr auto NAVIGATION_TIMEOUT = std::chrono::seconds(30);

constexpr std::array<std::string_view, 23> COMMON_ARGS = {
    "disable-background-networking", "enable-features=NetworkService,NetworkServiceInProcess", "disable-background-timer-throttling",
    "disable-backgrounding-occluded-windows", "disable-breakpad", "disable-client-side-phishing-detection",
    "disable-component-extensions-with-background-pages", "disable-default-apps", "disable-dev-shm-usage", "disable-features=TranslateUI",
    "disable-hang-monitor", "disable-ipc-flooding-protection", "disable-popup-blocking", "disable-prompt-on-repost",
    "disable-renderer-backgrounding", "disable-sync", "force-color-profile=srgb", "metrics-recording-only", "no-first-run",
    "password-store=basic", "use-mock-keychain", "enable-blink-features=IdleDetection", "lang=en_US"};
// Headed: no infobars on the captured page, a kiosk window at the origin.
constexpr std::array<std::string_view, 7> HEADED_ARGS = {"disable-infobars", "test-type", "noerrdialogs", "ozone-platform=x11",
                                                         "kiosk", "window-position=0,0", "no-default-browser-check"};

std::vector<std::string> chrome_args(const BrowserConfig& c, bool headed, const Path& profile) {
    std::vector<std::string> args;
    const auto add = [&](std::string_view a) { args.push_back("--" + std::string(a.substr(std::min(a.find_first_not_of('-'), a.size())))); };
    for (auto a : COMMON_ARGS) add(a);
    if (!headed) add("enable-automation");
    for (const auto& a : c.extra_args) add(a);
    if (headed)
        for (auto a : HEADED_ARGS) add(a);
    for (auto a : {"remote-debugging-port=0", "disable-extensions"}) add(a);
    args.push_back("--user-data-dir=" + profile.string());
    add(std::format("window-size={},{}", c.width, c.height));
    if (!c.sandbox)
        for (auto a : {"no-sandbox", "disable-setuid-sandbox"}) add(a);
    if (!headed)
        for (auto a : {"headless", "hide-scrollbars", "mute-audio"}) add(a);
    return args;
}

} // namespace

// One running Chrome and its DevTools connection (plus its display, headed).
class Instance {
  public:
#if defined(__linux__)
    using Display = std::optional<Xvfb>;
#else
    using Display = std::optional<int>;
#endif

    static Awaitable<Result<std::shared_ptr<Instance>>> launch(const BrowserConfig& config, Display display) {
        auto profile = runtime::TempDir::create(config.profile_root.value_or(Path{}));
        if (!profile) co_return fail(Errc::io, profile.error().to_string());
        runtime::ProcSpec spec{.program = config.executable, .args = chrome_args(config, display.has_value(), profile->path()), .out = runtime::Stdio::null};
#if defined(__linux__)
        if (display) spec.env.emplace_back("DISPLAY", display->display());
#endif
        auto p = runtime::Process::spawn(spec);
        if (!p) co_return fail(p.error().code, "launching " + config.executable.string() + ": " + p.error().msg);
        auto instance = std::shared_ptr<Instance>(new Instance());
        instance->proc_ = std::make_shared<runtime::Process>(std::move(*p));
        instance->profile_.emplace(std::move(*profile));
        instance->display_ = std::move(display);
        auto lines = Lines::watch(instance->proc_, true, [](const std::string& l) { return l.find("ws://") != std::string::npos; }, "chrome");
        auto line = co_await lines->wait(LAUNCH_TIMEOUT);
        if (!line) {
            std::lock_guard lock(lines->mutex);
            co_return fail(Errc::io, "chrome did not report its DevTools address: " + lines->before);
        }
        auto url = line->substr(line->find("ws://"));
        while (!url.empty() && (url.back() == '\r' || url.back() == ' ')) url.pop_back();
        auto conn = co_await Cdp::connect(url);
        if (!conn) co_return std::unexpected(conn.error());
        instance->conn_ = std::move(*conn);
        co_return instance;
    }

    ~Instance() {
        if (conn_) conn_->close();
        proc_->kill_tree();
#if defined(__linux__)
        if (display_) display_->proc->kill_tree();
#endif
    }

    Awaitable<Result<Page>> new_page() {
        auto target = field(co_await conn_->call("Target.createTarget", params("url", "about:blank")), "targetId");
        if (!target || !target->as_string()) co_return fail(Errc::protocol, "CDP: no target id");
        auto session = field(co_await conn_->call("Target.attachToTarget", params("targetId", *target->as_string(), "flatten", true)), "sessionId");
        if (!session || !session->as_string()) co_return fail(Errc::protocol, "CDP: no session id");
        Page page{conn_, *target->as_string(), *session->as_string()};
        if (auto r = co_await page.call("Page.enable"); !r) co_return std::unexpected(r.error());
        co_return page;
    }

    // Closes Chrome (killed if it does not exit in time), then its display.
    Awaitable<Result<void>> shutdown() {
        if (shut_.exchange(true)) co_return Result<void>{};
        (void)co_await conn_->call("Browser.close", json::Object{}, {}, CLOSE_TIMEOUT);
        co_await reap(*proc_, CLOSE_TIMEOUT);
        conn_->close();
#if defined(__linux__)
        if (display_) {
            display_->proc->kill_tree();
            co_await reap(*display_->proc, std::chrono::seconds(10));
        }
#endif
        co_return Result<void>{};
    }

    const std::shared_ptr<Cdp>& conn() const { return conn_; }

  private:
    Instance() = default;
    std::optional<runtime::TempDir> profile_; // declared first, removed last
    std::shared_ptr<runtime::Process> proc_;
    std::shared_ptr<Cdp> conn_;
    Display display_;
    std::atomic<bool> shut_{false};
};

namespace {

// Where a tab's frames come from.
class Capture {
  public:
    virtual ~Capture() = default;
    virtual Size fit(Size size) const { return size; }
    virtual Awaitable<Result<void>> resize(const Page& page, Size size) = 0;
    virtual void keyframe(FrameFeed& feed, bool subscribe) = 0; // `subscribe`: a viewer just subscribed
    virtual void stop() = 0;
};

struct TabState { // shared with capture threads and CDP handlers
    explicit TabState(Size s) : feed(FRAME_BACKLOG), size(s) {}
    FrameFeed feed;
    std::mutex mutex;
    InputLog inputs;
    Size size;
    std::atomic<bool> keyframe{true}, stop{false};
    std::uint64_t seq_before(std::uint64_t us) {
        std::lock_guard lock(mutex);
        return inputs.seq_before(us);
    }
    Size get_size() {
        std::lock_guard lock(mutex);
        return size;
    }
};

asio::awaitable<Result<json::Value>> start_screencast(const Page& page, Size size, std::uint8_t quality) {
    return page.call("Page.startScreencast", json::Object{{"format", "jpeg"}, {"quality", std::int64_t(std::min<std::uint8_t>(quality, 100))},
                                                          {"maxWidth", std::int64_t(size.first)}, {"maxHeight", std::int64_t(size.second)},
                                                          {"everyNthFrame", std::int64_t(1)}});
}

class ScreencastCapture final : public Capture {
  public:
    // Subscribes before the screencast starts so no frame is missed.
    ScreencastCapture(Page page, std::shared_ptr<TabState> state, std::uint8_t quality) : page_(std::move(page)), quality_(quality) {
        std::weak_ptr<Cdp> weak = page_.conn;
        token_ = page_.conn->subscribe(page_.session_id, "Page.screencastFrame", [weak, sid = page_.session_id, state](const json::Value& e) {
            const auto* t = at(e.find("metadata"), "timestamp");
            const std::uint64_t us = t && t->as_f64() ? std::uint64_t(*t->as_f64() * 1e6) : runtime::time::now_us();
            const auto* data = e.find("data");
            auto jpeg = data && data->as_string() ? base64_decode(*data->as_string()) : std::nullopt;
            if (auto size = jpeg ? image_size(*jpeg) : fail(Errc::parse, "not base64"); size) // the JPEG, not the metadata, has the size
                state->feed.publish({0, us, state->seq_before(us), size->first, size->second, {0, 0, size->first, size->second}, cs::Encoding::Jpeg, true, std::move(*jpeg)});
            else
                log::warn(LOG, "screencast frame: " + size.error().msg);
            const auto* ack = e.find("sessionId");
            if (auto conn = weak.lock(); conn && ack && ack->as_i64()) conn->send("Page.screencastFrameAck", json::Object{{"sessionId", *ack->as_i64()}}, sid);
        });
    }
    Awaitable<Result<void>> resize(const Page& page, Size size) override {
        for (auto* step : {"stop", "viewport", "start"}) {
            auto r = std::string_view(step) == "stop" ? co_await page.call("Page.stopScreencast")
                     : std::string_view(step) == "viewport" ? co_await set_viewport(page, size) : co_await start_screencast(page, size, quality_);
            if (!r) co_return std::unexpected(r.error());
        }
        co_return Result<void>{};
    }
    // A static page sends no new frames: resend the last JPEG, also to new viewers.
    void keyframe(FrameFeed& feed, bool) override { feed.republish_keyframe(); }
    void stop() override { page_.conn->unsubscribe(token_); }

  private:
    Page page_;
    std::uint64_t token_ = 0;
    std::uint8_t quality_;
};

#if defined(__linux__)
class X11Capture final : public Capture {
  public:
    // Grabs on its own thread (xcb blocks) until stopped.
    X11Capture(std::unique_ptr<X11Grab> grab, std::shared_ptr<TabState> state, std::uint32_t fps) : screen_(grab->screen()), state_(state) {
        std::thread([grab = std::move(grab), state, interval = std::chrono::nanoseconds(std::chrono::seconds(1)) / std::max<std::uint32_t>(fps, 1)] {
            while (!state->stop) {
                const auto started = std::chrono::steady_clock::now();
                const auto us = runtime::time::now_us();
                const auto seq = state->seq_before(us);
                auto frame = grab->grab(state->get_size(), state->keyframe.exchange(false));
                if (!frame) return log::warn(LOG, "virtual display capture stopped: " + frame.error().msg);
                if (*frame) {
                    (*frame)->captured_us = us;
                    (*frame)->input_seq = seq;
                    state->feed.publish(std::move(**frame));
                }
                std::this_thread::sleep_until(started + interval);
            }
        }).detach();
    }
    Size fit(Size s) const override { return {std::min(s.first, screen_.first), std::min(s.second, screen_.second)}; }
    Awaitable<Result<void>> resize(const Page& page, Size size) override {
        if (auto r = co_await set_viewport(page, size); !r) co_return std::unexpected(r.error());
        state_->keyframe = true;
        co_return Result<void>{};
    }
    void keyframe(FrameFeed&, bool subscribe) override { // grabs are diffed: only explicit requests need a whole picture
        if (!subscribe) state_->keyframe = true;
    }
    void stop() override { state_->stop = true; }

  private:
    Size screen_;
    std::shared_ptr<TabState> state_;
};
#endif

} // namespace

// ---- tabs ---------------------------------------------------------------------------------

struct Tab::Impl {
    Impl(cs::SurfaceUri u, Page p, std::shared_ptr<Instance> i, bool shared, std::shared_ptr<TabState> s, std::unique_ptr<Capture> c,
         const asio::any_io_executor& ex)
        : uri(std::move(u)), page(std::move(p)), instance(std::move(i)), shared(shared), state(std::move(s)), capture(std::move(c)),
          ex(ex), dispatching(ex, 1), label(uri.name()) {}
    ~Impl() { stop_feed(); }

    cs::SurfaceUri uri;
    Page page;
    std::shared_ptr<Instance> instance;
    bool shared; // the instance is the server's headless browser
    std::shared_ptr<TabState> state;
    std::unique_ptr<Capture> capture;
    asio::any_io_executor ex;
    Signal dispatching; // held while one input is dispatched, so inputs reach Chrome in order
    InputMapper mapper;
    std::mutex label_mutex;
    std::string label;
    std::atomic<bool> stopped{false};

    void stop_feed() {
        if (!stopped.exchange(true)) capture->stop();
    }

    // Logged once Chrome handled it, so a frame is only stamped with inputs it can show.
    Awaitable<Result<void>> dispatch(const cs::InputEvent& event) {
        co_await dispatching.async_send(asio::error_code{}, asio::use_awaitable);
        struct Unlock {
            Signal& s;
            ~Unlock() { s.try_receive([](asio::error_code) {}); }
        } unlock{dispatching};
        auto command = mapper.map(event.input, InputMapper::Clock::now());
        if (!command) co_return Result<void>{};
        if (command->resize) {
            const auto fitted = capture->fit(*command->resize);
            if (fitted != state->get_size()) {
                if (auto r = co_await capture->resize(page, fitted); !r) co_return r;
                std::lock_guard lock(state->mutex);
                state->size = fitted;
            }
        } else if (auto sent = co_await page.call(command->method, std::move(command->params)); !sent) {
            co_return std::unexpected(sent.error());
        }
        std::lock_guard lock(state->mutex);
        state->inputs.record(event.seq, runtime::time::now_us());
        co_return Result<void>{};
    }
};

Tab::~Tab() = default;

const cs::SurfaceUri& Tab::uri() const { return impl_->uri; }

namespace {

Awaitable<Result<PageInfo>> page_info_async(std::shared_ptr<Tab::Impl> impl);

Awaitable<Result<PageInfo>> navigate_async(std::shared_ptr<Tab::Impl> impl, std::string url) {
    auto loaded = std::make_shared<Signal>(co_await asio::this_coro::executor, 1);
    const auto token = impl->page.conn->subscribe(impl->page.session_id, "Page.loadEventFired", [loaded](const json::Value&) { loaded->try_send(asio::error_code{}); });
    auto nav = co_await impl->page.call("Page.navigate", params("url", url));
    if (const auto* text = nav ? nav->find("errorText") : nullptr; text && text->as_string() && !text->as_string()->empty())
        nav = fail(Errc::io, "navigating to " + url + ": " + *text->as_string());
    if (nav && nav->find("loaderId")) { // a same-document navigation fires no load event
        asio::steady_timer timer(co_await asio::this_coro::executor, NAVIGATION_TIMEOUT);
        if ((co_await (loaded->async_receive(use_tuple) || timer.async_wait(use_tuple))).index() == 1) nav = fail(Errc::timeout, "navigation timed out: " + url);
    }
    impl->page.conn->unsubscribe(token);
    if (!nav) co_return std::unexpected(nav.error());
    co_return co_await page_info_async(impl);
}

Awaitable<Result<PageInfo>> page_info_async(std::shared_ptr<Tab::Impl> impl) {
    auto value = co_await evaluate(impl->page, "[location.href, document.title]");
    if (!value) co_return std::unexpected(value.error());
    PageInfo info;
    if (const auto* a = value->as_array(); a && a->size() == 2) {
        if (const auto* s = (*a)[0].as_string()) info.url = *s;
        if (const auto* s = (*a)[1].as_string()) info.title = *s;
    }
    std::lock_guard lock(impl->label_mutex);
    impl->label = info.title.empty() ? info.url : info.title;
    co_return info;
}

Awaitable<Result<std::string>> page_text_async(std::shared_ptr<Tab::Impl> impl) {
    auto value = co_await evaluate(impl->page, "document.body ? document.body.innerText : ''");
    if (!value) co_return std::unexpected(value.error());
    if (const auto* s = value->as_string()) co_return *s;
    co_return fail(Errc::protocol, "page text is not a string: " + json::dump(*value));
}

Awaitable<Result<std::vector<OutlineNode>>> outline_async(std::shared_ptr<Tab::Impl> impl) {
    auto ax = field(co_await impl->page.call("Accessibility.getFullAXTree"), "nodes");
    if (!ax) co_return std::unexpected(ax.error());
    json::Array styles; // Chrome requires `computedStyles` even for layout boxes alone
    styles.emplace_back("display");
    auto snapshot = co_await impl->page.call("DOMSnapshot.captureSnapshot", params("computedStyles", std::move(styles)));
    if (!snapshot) co_return std::unexpected(snapshot.error());
    const auto [w, h] = impl->state->get_size();
    co_return outline_from(*ax, *snapshot, w, h);
}

} // namespace

Result<PageInfo> Tab::navigate(std::string url) { return block_on(impl_->ex, navigate_async(impl_, std::move(url))); }
Result<PageInfo> Tab::page_info() { return block_on(impl_->ex, page_info_async(impl_)); }
Result<std::string> Tab::page_text() { return block_on(impl_->ex, page_text_async(impl_)); }
Result<std::vector<OutlineNode>> Tab::outline() { return block_on(impl_->ex, outline_async(impl_)); }

cs::SurfaceInfo Tab::info() const {
    const auto [w, h] = impl_->state->get_size();
    std::lock_guard lock(impl_->label_mutex);
    return {impl_->uri, impl_->label, w, h, cs::SurfaceMode::Pixel, std::nullopt};
}

cs::Result<std::shared_ptr<cs::FrameReceiver>> Tab::frames() {
    auto rx = impl_->state->feed.subscribe();
    impl_->capture->keyframe(impl_->state->feed, true);
    return rx;
}

cs::Result<> Tab::request_keyframe() {
    impl_->capture->keyframe(impl_->state->feed, false);
    return {};
}

cs::Result<> Tab::input(cs::InputEvent event) {
    return block_on(impl_->ex, [](std::shared_ptr<Impl> impl, cs::InputEvent event) -> Awaitable<Result<void>> {
        co_return co_await impl->dispatch(event);
    }(impl_, std::move(event)));
}

cs::Result<cs::Document> Tab::document() { return fail(Errc::unsupported, "`" + impl_->uri.as_str() + "` is a pixel surface"); }

cs::Result<cs::Bytes> Tab::screenshot() {
    auto data = field(block_on(impl_->ex, impl_->page.call("Page.captureScreenshot", params("format", "png"))), "data");
    auto png = data && data->as_string() ? base64_decode(*data->as_string()) : std::nullopt;
    if (!png) return fail(Errc::protocol, data ? "screenshot is not base64" : data.error().msg);
    return std::move(*png);
}

// ---- the server ---------------------------------------------------------------------------

// The coroutines behind the blocking server calls, on the server's executor.
struct BrowserServer::Async {
    static Awaitable<Result<std::shared_ptr<Tab>>> open_page(BrowserServer& self, cs::SurfaceUri uri);
    static Awaitable<Result<void>> close(std::shared_ptr<Tab> tab);
    static Awaitable<Result<void>> shutdown(BrowserServer& self);
};

BrowserServer::BrowserServer(runtime::Executor& exec, BrowserConfig config, std::shared_ptr<Instance> shared)
    : exec_(exec), config_(std::move(config)), shared_(std::move(shared)) {}
BrowserServer::~BrowserServer() = default;

Result<std::shared_ptr<BrowserServer>> BrowserServer::launch(runtime::Executor& exec, BrowserConfig config) {
    std::shared_ptr<Instance> shared;
    if (std::holds_alternative<Screencast>(config.capture)) {
        auto instance = block_on(exec.context().get_executor(), Instance::launch(config, std::nullopt));
        if (!instance) return std::unexpected(instance.error());
        shared = std::move(*instance);
    }
    return std::shared_ptr<BrowserServer>(new BrowserServer(exec, std::move(config), std::move(shared)));
}

Result<std::shared_ptr<Tab>> BrowserServer::open_tab(std::string url) {
    if (closed_) return fail(Errc::closed, "the browser server is shut down");
    const auto id = ++next_;
    auto uri = cs::SurfaceUri::make(SERVER_NAME, "tab" + std::to_string(id));
    if (!uri) return std::unexpected(uri.error());
    auto tab = block_on(exec_.context().get_executor(), Async::open_page(*this, std::move(*uri)));
    if (!tab) return tab;
    if (auto nav = (*tab)->navigate(std::move(url)); !nav) {
        (void)block_on(exec_.context().get_executor(), Async::close(*tab));
        return std::unexpected(nav.error());
    }
    std::lock_guard lock(mutex_);
    tabs_.emplace(id, *tab);
    return tab;
}

Awaitable<Result<std::shared_ptr<Tab>>> BrowserServer::Async::open_page(BrowserServer& self, cs::SurfaceUri uri) {
    const auto& config_ = self.config_;
    const auto& shared_ = self.shared_;
    const Size size{config_.width, config_.height};
    auto ex = co_await asio::this_coro::executor;
    auto state = std::make_shared<TabState>(size);
    const auto* display = std::get_if<VirtualDisplayConfig>(&config_.capture);
    if (!display) {
        if (!shared_) co_return fail(Errc::closed, "the browser server is shut down");
        auto page = co_await shared_->new_page();
        if (!page) co_return std::unexpected(page.error());
        auto started = co_await set_viewport(*page, size);
        std::unique_ptr<Capture> capture;
        if (started) {
            capture = std::make_unique<ScreencastCapture>(*page, state, config_.jpeg_quality);
            started = co_await start_screencast(*page, size, config_.jpeg_quality);
        }
        if (!started) {
            if (capture) capture->stop();
            (void)co_await shared_->conn()->call("Target.closeTarget", params("targetId", page->target_id));
            co_return std::unexpected(started.error());
        }
        co_return std::make_shared<Tab>(std::make_shared<Tab::Impl>(std::move(uri), std::move(*page), shared_, true, state, std::move(capture), ex));
    }
#if defined(__linux__)
    const auto vd = *display;
    auto xvfb = co_await start_xvfb(vd, size);
    if (!xvfb) co_return std::unexpected(xvfb.error());
    const auto socket = xvfb->socket;
    auto instance = co_await Instance::launch(config_, std::move(*xvfb));
    if (!instance) co_return std::unexpected(instance.error());
    auto page = co_await (*instance)->new_page();
    Result<std::unique_ptr<X11Grab>> grab = fail(Errc::closed, "no page");
    if (page) {
        auto viewport = co_await set_viewport(*page, size);
        grab = viewport ? X11Grab::connect(socket) : std::unexpected(viewport.error());
    }
    if (!grab) {
        (void)co_await (*instance)->shutdown();
        co_return std::unexpected(grab.error());
    }
    auto capture = std::make_unique<X11Capture>(std::move(*grab), state, vd.fps);
    co_return std::make_shared<Tab>(std::make_shared<Tab::Impl>(std::move(uri), std::move(*page), std::move(*instance), false, state, std::move(capture), ex));
#else
    co_return fail(Errc::unsupported, std::string(VIRTUAL_DISPLAY_UNAVAILABLE));
#endif
}

Result<std::shared_ptr<Tab>> BrowserServer::tab(const cs::SurfaceUri& uri) const {
    std::lock_guard lock(mutex_);
    for (const auto& [_, t] : tabs_)
        if (t->uri() == uri) return t;
    return fail(Errc::not_found, "no surface " + uri.as_str());
}

std::vector<std::shared_ptr<Tab>> BrowserServer::tabs() const {
    std::lock_guard lock(mutex_);
    std::vector<std::shared_ptr<Tab>> out;
    for (const auto& [_, t] : tabs_) out.push_back(t);
    return out;
}

Result<> BrowserServer::close_tab(const cs::SurfaceUri& uri) {
    std::shared_ptr<Tab> tab;
    {
        std::lock_guard lock(mutex_);
        const auto it = std::ranges::find_if(tabs_, [&](const auto& e) { return e.second->uri() == uri; });
        if (it == tabs_.end()) return fail(Errc::not_found, "no surface " + uri.as_str());
        tab = it->second;
        tabs_.erase(it);
    }
    if (auto r = block_on(exec_.context().get_executor(), Async::close(std::move(tab))); !r) log::warn(LOG, "closing tab " + uri.as_str() + ": " + r.error().msg);
    return {};
}

Awaitable<Result<void>> BrowserServer::Async::close(std::shared_ptr<Tab> tab) {
    auto& impl = tab->impl();
    impl.stop_feed();
    if (!impl.shared) co_return co_await impl.instance->shutdown();
    auto r = co_await impl.page.conn->call("Target.closeTarget", params("targetId", impl.page.target_id));
    if (!r) co_return std::unexpected(r.error());
    co_return Result<void>{};
}

Result<> BrowserServer::shutdown() { return block_on(exec_.context().get_executor(), Async::shutdown(*this)); }

Awaitable<Result<void>> BrowserServer::Async::shutdown(BrowserServer& self) {
    auto& closed_ = self.closed_;
    auto& mutex_ = self.mutex_;
    auto& tabs_ = self.tabs_;
    auto& shared_ = self.shared_;
    closed_ = true;
    std::map<std::uint64_t, std::shared_ptr<Tab>> tabs;
    {
        std::lock_guard lock(mutex_);
        tabs.swap(tabs_);
    }
    for (const auto& [_, tab] : tabs) {
        tab->impl().stop_feed();
        if (!tab->impl().shared)
            if (auto r = co_await tab->impl().instance->shutdown(); !r) co_return r;
    }
    if (shared_) co_return co_await shared_->shutdown();
    co_return Result<void>{};
}

cs::Result<std::vector<cs::SurfaceInfo>> BrowserServer::list() {
    std::vector<cs::SurfaceInfo> out;
    for (const auto& t : tabs()) out.push_back(t->info());
    return out;
}

cs::Result<std::shared_ptr<cs::Surface>> BrowserServer::open(const cs::SurfaceUri& uri) {
    auto t = tab(uri);
    if (uri.server() != SERVER_NAME || !t) return fail(Errc::not_found, "no surface `" + uri.as_str() + "`");
    return std::shared_ptr<cs::Surface>(*t);
}

// ---- free functions -----------------------------------------------------------------------

std::vector<Path> chrome_candidates(std::optional<std::string_view> path_var, const std::optional<Path>& home, bool headed) {
    std::vector<Path> found;
    const auto dirs = path_var ? split_paths(*path_var) : std::vector<Path>{};
    const auto pathext = getenv_str("PATHEXT");
    for (auto name : PATH_NAMES) {
        if (headed && name == "chrome-headless-shell") continue;
        for (const auto& dir : dirs) // per directory: on Windows only `PATHEXT` names run
            if (auto hit = exec::which_in(Path(name), std::string_view(dir.string()), pathext)) found.push_back(std::move(*hit));
    }
#if !defined(_WIN32)
    for (auto p : FIXED_PATHS)
        if (exec::is_executable(p)) found.emplace_back(p);
#else
    for (const auto& [variable, relative] : WINDOWS_INSTALLS)
        if (auto root = getenv_str(variable); root && !root->empty())
            if (auto p = Path(*root) / relative; exec::is_executable(p)) found.push_back(std::move(p));
#endif
    if (home) std::ranges::move(playwright_browsers(*home / ".cache/ms-playwright", headed), std::back_inserter(found));
#if defined(_WIN32)
    if (auto local = getenv_str("LOCALAPPDATA"); local && !local->empty())
        std::ranges::move(playwright_browsers(Path(*local) / "ms-playwright", headed), std::back_inserter(found));
#endif
    std::set<Path> seen;
    std::erase_if(found, [&](const Path& p) { return !seen.insert(p).second; });
    return found;
}

std::optional<Path> find_chrome(std::optional<std::string_view> path_var, const std::optional<Path>& home, bool headed) {
    auto all = chrome_candidates(path_var, home, headed);
    return all.empty() ? std::nullopt : std::optional(std::move(all.front()));
}

std::optional<Path> find_xvfb([[maybe_unused]] std::optional<std::string_view> path_var) {
#if defined(__linux__)
    for (const auto& dir : path_var ? split_paths(*path_var) : std::vector<Path>{})
        if (auto hit = exec::which(dir / "Xvfb")) return hit;
#endif
    return std::nullopt;
}

Result<BrowserConfig> BrowserConfig::discover() {
    const auto path = getenv_str("PATH");
    auto found = find_chrome(path ? std::optional<std::string_view>(*path) : std::nullopt, runtime::fs::home(), false);
    if (!found) return fail(Errc::not_found, "no Chrome or Chromium found");
    BrowserConfig config;
    config.executable = std::move(*found);
    return config;
}

json::Value PageInfo::to_json() const { return json::Object{{"url", url}, {"title", title}}; }
json::Value Bounds::to_json() const { return json::Object{{"x", double(x)}, {"y", double(y)}, {"width", double(width)}, {"height", double(height)}}; }
json::Value OutlineNode::to_json() const { return json::Object{{"role", role}, {"name", name}, {"bounds", bounds.to_json()}, {"visible", visible}}; }

std::vector<OutlineNode> outline_from(const json::Value& ax_nodes, const json::Value& snapshot, std::uint32_t width, std::uint32_t height) {
    std::vector<OutlineNode> out;
    const auto* docs = snapshot.find("documents");
    if (!docs || !docs->as_array() || docs->as_array()->empty() || !ax_nodes.as_array()) return out;
    const auto boxes = layout_boxes(docs->as_array()->front());
    for (const auto& node : *ax_nodes.as_array()) {
        if (const auto* ignored = node.find("ignored"); ignored && ignored->as_bool() && *ignored->as_bool()) continue;
        const auto* role = ax_value(node, "role");
        const auto* backend = node.find("backendDOMNodeId");
        const auto id = backend ? backend->as_i64() : std::nullopt;
        if (!role || !std::ranges::contains(INTERACTIVE_ROLES, std::string_view(*role)) || !id) continue;
        const auto box = boxes.find(*id);
        if (box == boxes.end() || box->second.width <= 0 || box->second.height <= 0) continue;
        const auto b = box->second;
        std::string name = ax_value(node, "name") ? *ax_value(node, "name") : std::string();
        name.erase(0, name.find_first_not_of(" \t\n\r\f\v"));
        name.erase(name.find_last_not_of(" \t\n\r\f\v") + 1);
        out.push_back({*role, std::move(name), b, b.x < float(width) && b.y < float(height) && b.x + b.width > 0 && b.y + b.height > 0});
    }
    return out;
}

std::optional<Command> InputMapper::map(const cs::Input& input, Clock::time_point now) {
    constexpr auto MULTI_CLICK_TIME = std::chrono::milliseconds(500);
    constexpr float MULTI_CLICK_DISTANCE = 4.0F;
    if (const auto* m = std::get_if<cs::input::MouseMove>(&input)) {
        auto p = mouse("mouseMoved", m->x, m->y, held_, std::nullopt);
        const auto* held = std::ranges::find_if(BUTTONS, [&](const ButtonInfo& b) { return (held_ & b.bit) != 0; });
        p.set("button", std::string(held == BUTTONS.end() ? "none" : held->cdp)); // CDP wants the first held button on moves
        return Command{"Input.dispatchMouseEvent", std::move(p), {}};
    }
    if (const auto* b = std::get_if<cs::input::MouseButton>(&input)) {
        const auto& info = *std::ranges::find(BUTTONS, b->button, &ButtonInfo::button);
        if (b->pressed) {
            const bool near = last_press_ && std::get<0>(*last_press_) == b->button && now - std::get<1>(*last_press_) <= MULTI_CLICK_TIME &&
                              std::fabs(b->x - std::get<2>(*last_press_)) <= MULTI_CLICK_DISTANCE && std::fabs(b->y - std::get<3>(*last_press_)) <= MULTI_CLICK_DISTANCE;
            click_count_ = near ? click_count_ + 1 : 1;
            last_press_ = {b->button, now, b->x, b->y};
            held_ |= info.bit;
        } else {
            held_ &= ~info.bit;
        }
        auto p = mouse(b->pressed ? "mousePressed" : "mouseReleased", b->x, b->y, held_, b->modifiers);
        p.set("button", std::string(info.cdp));
        p.set("clickCount", std::max<std::int64_t>(click_count_, 1));
        return Command{"Input.dispatchMouseEvent", std::move(p), {}};
    }
    if (const auto* s = std::get_if<cs::input::Scroll>(&input)) {
        auto p = mouse("mouseWheel", s->x, s->y, held_, s->modifiers);
        p.set("deltaX", double(s->dx));
        p.set("deltaY", double(s->dy));
        return Command{"Input.dispatchMouseEvent", std::move(p), {}};
    }
    if (const auto* k = std::get_if<cs::input::Key>(&input)) return Command{"Input.dispatchKeyEvent", key_event(k->key, k->code, k->pressed, k->modifiers), {}};
    if (const auto* t = std::get_if<cs::input::Text>(&input)) {
        if (t->text.empty()) return std::nullopt;
        return Command{"Input.insertText", json::Object{{"text", t->text}}, {}};
    }
    const auto& r = std::get<cs::input::Resize>(input);
    return Command{{}, {}, Size{std::clamp<std::uint32_t>(r.width, 1, MAX_EDGE), std::clamp<std::uint32_t>(r.height, 1, MAX_EDGE)}};
}

json::Value key_event(std::string_view key, std::string_view code, bool pressed, cs::Modifiers modifiers) {
    const auto& keys = layout();
    auto def = std::ranges::find(keys, key, &KeyDefinition::key);
    if (def == keys.end() || (!code.empty() && def->code != code)) def = code.empty() ? keys.end() : std::ranges::find(keys, code, &KeyDefinition::code);
    const bool known = def != keys.end();
    const char* control = known && def->text && all_control(def->text) ? def->text : nullptr; // keys whose default action types (Enter)
    json::Value p = json::Object{{"type", !pressed ? "keyUp" : control ? "keyDown" : "rawKeyDown"}, {"key", std::string(key)},
                                 {"code", std::string(code.empty() && known ? def->code : code)}, {"modifiers", modifier_bits(modifiers)}};
    if (known) {
        p.set("windowsVirtualKeyCode", def->key_code);
        p.set("nativeVirtualKeyCode", def->key_code);
    }
    if (pressed && control) {
        p.set("text", std::string(control));
        p.set("unmodifiedText", std::string(control));
    }
    const bool sided = known && std::ranges::contains(std::array<std::string_view, 4>{"Shift", "Control", "Alt", "Meta"}, def->key);
    if (code.starts_with("Numpad")) p.set("location", std::int64_t(3));
    else if (sided && code.ends_with("Right")) p.set("location", std::int64_t(2));
    else if (sided && code.ends_with("Left")) p.set("location", std::int64_t(1));
    return p;
}

} // namespace loa::surfaces::browser
