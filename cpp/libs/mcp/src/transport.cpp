// Client transports: a child's stdio (newline-delimited JSON, own process group) and streamable
// HTTP over libcurl (a POST per message with a JSON or SSE reply, a GET stream for server
// notifications, a DELETE ending the session; no redirects, which would replay the headers).

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <thread>

#include "loa/core/base64.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/fd.hpp"
#include "rpc.hpp"

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace loa::mcp::rpc {

namespace {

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

} // namespace

std::string header_value(std::string_view value) {
    constexpr std::string_view prefix = "=?base64?", suffix = "?=";
    const auto edge = [](char c) { return c == ' ' || c == '\t'; };
    const bool encode = !value.empty() && (edge(value.front()) || edge(value.back()) || std::ranges::any_of(value, [](char c) {
                                               const auto b = static_cast<unsigned char>(c);
                                               return b < 0x20 || b > 0x7e;
                                           }) || (value.starts_with(prefix) && value.ends_with(suffix)));
    if (!encode) return std::string(value);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(value.data());
    return std::string(prefix) + core::base64::encode(std::span(bytes, value.size())) + std::string(suffix);
}

std::vector<std::string> standard_headers(const Json& message) {
    std::vector<std::string> out;
    const auto* method = str(&message, "method");
    if (!method) return out;
    out.push_back("Mcp-Method: " + *method);
    std::string_view key;
    if (*method == "tools/call" || *method == "prompts/get") key = "name";
    else if (*method == "resources/read" || *method == "resources/subscribe" || *method == "resources/unsubscribe") key = "uri";
    else if (*method == "tasks/get" || *method == "tasks/update" || *method == "tasks/cancel") key = "taskId";
    if (const auto* name = key.empty() ? nullptr : str(message.find("params"), key)) out.push_back("Mcp-Name: " + header_value(*name));
    return out;
}

#ifdef _WIN32

// Windows would run the server in a kill-on-close job object; not built yet.
std::expected<std::unique_ptr<Transport>, std::string> spawn_stdio(const StdioSpec&, Sink) {
    return std::unexpected(std::string("stdio MCP servers aren't supported on this platform yet"));
}

#else

namespace {

namespace exec = loa::runtime::exec;

std::string os_error(int code) { return std::string(std::strerror(code)) + " (os error " + std::to_string(code) + ")"; }

class StdioTransport final : public Transport {
  public:
    StdioTransport(Sink sink, pid_t pid, int in, int out, int wake[2], exec::StderrTail tail)
        : Transport(std::move(sink)), pid_(pid), in_(in), out_(out), wake_{wake[0], wake[1]}, tail_(std::move(tail)) {
        reader_ = std::thread([this] { read_loop(); });
    }
    ~StdioTransport() override { close(); }

    std::expected<void, std::string> send(const std::string& message, const Cancel&) override {
        std::lock_guard lock(write_mutex_);
        if (in_ < 0) return std::unexpected(std::string("Transport closed"));
        const std::string line = message + "\n";
        for (std::size_t done = 0; done < line.size();) {
            const auto n = ::write(in_, line.data() + done, line.size() - done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return std::unexpected(os_error(errno));
            done += static_cast<std::size_t>(n);
        }
        return {};
    }

    void close() override {
        std::call_once(closed_, [this] {
            ::kill(-pid_, SIGKILL); // the whole group: `npx` runs the server as a grandchild
            {
                std::lock_guard lock(write_mutex_);
                if (in_ >= 0) ::close(std::exchange(in_, -1));
            }
            const char byte = 1;
            (void)!::write(wake_[1], &byte, 1);
            if (reader_.get_id() == std::this_thread::get_id()) reader_.detach();
            else if (reader_.joinable()) reader_.join();
            while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
            ::close(out_);
            ::close(wake_[0]);
            ::close(wake_[1]);
        });
    }

    std::optional<std::string> last_line() override {
        (void)tail_.wait_closed(std::chrono::seconds(1));
        return last_nonempty_line(tail_.joined());
    }

  private:
    void read_loop() {
        std::string buffer;
        char chunk[65536];
        for (;;) {
            pollfd fds[2] = {{out_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
            if (::poll(fds, 2, -1) < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (fds[1].revents != 0) break;
            if (fds[0].revents == 0) continue;
            const auto n = ::read(out_, chunk, sizeof chunk);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            buffer.append(chunk, static_cast<std::size_t>(n));
            each_line(buffer, [&](std::string_view line) {
                if (!line.empty()) sink.message(line);
            });
        }
        sink.closed();
    }

    pid_t pid_;
    int in_, out_, wake_[2];
    exec::StderrTail tail_;
    std::mutex write_mutex_;
    std::once_flag closed_;
    std::thread reader_;
};

// Forks `argv` with stdio on the pipes in its own process group; the exec errno comes back on a CLOEXEC pipe.
std::expected<pid_t, std::error_code> fork_exec(std::vector<char*>& argv, std::vector<char*>& envp, const std::string& cwd, int in, int out,
                                                int err) {
    int status[2];
    if (::pipe2(status, O_CLOEXEC) < 0) return std::unexpected(std::error_code(errno, std::generic_category()));
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int code = errno;
        runtime::close_pair(status);
        return std::unexpected(std::error_code(code, std::generic_category()));
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::dup2(in, 0);
        ::dup2(out, 1);
        ::dup2(err, 2);
        if (cwd.empty() || ::chdir(cwd.c_str()) == 0) ::execve(argv[0], argv.data(), envp.data());
        const int code = errno;
        (void)!::write(status[1], &code, sizeof code);
        ::_exit(127);
    }
    ::close(status[1]);
    int code = 0;
    ssize_t got = 0;
    while ((got = ::read(status[0], &code, sizeof code)) < 0 && errno == EINTR) {}
    ::close(status[0]);
    if (got != sizeof code) return pid;
    while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    return std::unexpected(std::error_code(code, std::generic_category()));
}

} // namespace

std::expected<std::unique_ptr<Transport>, std::string> spawn_stdio(const StdioSpec& spec, Sink sink) {
    static const bool ignore_sigpipe = (::signal(SIGPIPE, SIG_IGN), true);
    (void)ignore_sigpipe;
    std::optional<std::string_view> path_var;
    for (const auto& [key, value] : spec.env)
        if (exec::is_path_var(key)) path_var = value;
    std::vector<std::string> argv_store{exec::resolve_in(spec.command, path_var).string()};
    argv_store.insert(argv_store.end(), spec.args.begin(), spec.args.end());
    auto argv = exec::c_strings(argv_store);
    auto env_store = exec::child_env([&](std::string_view key) { return spec.env.contains(std::string(key)); }, spec.env);
    auto envp = exec::c_strings(env_store);
    const std::string cwd = spec.cwd ? spec.cwd->string() : std::string();

    int in[2] = {-1, -1}, out[2] = {-1, -1}, err[2] = {-1, -1}, wake[2] = {-1, -1};
    auto cleanup = [&] {
        runtime::close_pair(in);
        runtime::close_pair(out);
        runtime::close_pair(err);
        runtime::close_pair(wake);
    };
    if (::pipe2(in, O_CLOEXEC) < 0 || ::pipe2(out, O_CLOEXEC) < 0 || ::pipe2(err, O_CLOEXEC) < 0 || ::pipe2(wake, O_CLOEXEC) < 0) {
        const int code = errno;
        cleanup();
        return std::unexpected(os_error(code));
    }
    auto pid = exec::retry_busy([&] { return fork_exec(argv, envp, cwd, in[0], out[1], err[1]); });
    if (!pid) {
        cleanup();
        return std::unexpected(os_error(pid.error().value()));
    }
    ::close(in[0]);
    ::close(out[1]);
    ::close(err[1]);
    return std::make_unique<StdioTransport>(std::move(sink), *pid, in[1], out[0], wake, exec::StderrTail::spawn(err[0], 20));
}

#endif

namespace {

std::string trim_lower(std::string_view s, bool lower) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    std::string out(s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1));
    if (lower) std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

using OnEvent = std::function<void(std::string_view data, const std::string& id)>;

// One HTTP exchange's state, filled by curl's callbacks; SSE replies are parsed as they stream.
struct Exchange {
    long status = 0;
    std::string content_type, session_id, body, line_buffer, data, event_id;
    bool started = false, sse = false, has_data = false;
    OnEvent on_event; // none: the reply is ignored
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
    void finish() {
        if (!line_buffer.empty()) sse_line(std::exchange(line_buffer, {}));
        sse_line("");
    }
};

size_t on_header(char* data, size_t size, size_t count, void* user) {
    auto* x = static_cast<Exchange*>(user);
    const std::string_view line(data, size * count);
    if (const auto colon = line.find(':'); colon != std::string_view::npos) {
        const auto name = trim_lower(line.substr(0, colon), true);
        if (name == "content-type") x->content_type = trim_lower(line.substr(colon + 1), true);
        else if (name == "mcp-session-id") x->session_id = trim_lower(line.substr(colon + 1), false);
    }
    return size * count;
}

size_t on_body(char* data, size_t size, size_t count, void* user) {
    auto* x = static_cast<Exchange*>(user);
    if (!x->started) {
        x->started = true;
        x->sse = x->on_event && x->content_type.starts_with("text/event-stream");
    }
    if (!x->sse) {
        x->body.append(data, size * count);
    } else {
        x->line_buffer.append(data, size * count);
        each_line(x->line_buffer, [&](std::string_view line) { x->sse_line(line); });
    }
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

class HttpTransport final : public Transport {
  public:
    HttpTransport(HttpSpec spec, Sink sink) : Transport(std::move(sink)), spec_(std::move(spec)) {}
    ~HttpTransport() override { close(); }

    bool synchronous() const noexcept override { return true; }

    void initialized(std::string version) override {
        {
            std::lock_guard lock(mutex_);
            version_ = std::move(version);
        }
        listener_ = std::jthread([this](std::stop_token stop) { listen(stop); });
    }

    std::expected<void, std::string> send(const std::string& message, const Cancel& cancel) override {
        if (closing_) return std::unexpected(std::string("Transport closed"));
        Exchange x;
        x.abort = [&] { return closing_.load() || cancel.expired(); };
        x.on_event = [this](std::string_view data, const std::string&) { sink.message(data); };
        Curl curl;
        if (!curl.easy) return std::unexpected(std::string("curl_easy_init failed"));
        std::string version = prepare(curl, x, "text/event-stream, application/json");
        curl.header("Content-Type: application/json");
        if (!version.empty() && version >= MODERN)
            if (auto parsed = json::parse(message))
                for (const auto& line : standard_headers(*parsed)) curl.header(line);
        curl_easy_setopt(curl.easy, CURLOPT_HTTPHEADER, curl.headers);
        curl_easy_setopt(curl.easy, CURLOPT_POST, 1L);
        curl_easy_setopt(curl.easy, CURLOPT_POSTFIELDS, message.c_str());
        curl_easy_setopt(curl.easy, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(message.size()));
        if (const auto rc = curl_easy_perform(curl.easy); rc != CURLE_OK)
            return std::unexpected(std::string("Transport send error: ") + curl_easy_strerror(rc));
        curl_easy_getinfo(curl.easy, CURLINFO_RESPONSE_CODE, &x.status);
        if (x.status < 200 || x.status >= 300)
            return std::unexpected("Transport send error: unexpected server response: HTTP status " + std::to_string(x.status));
        if (!x.session_id.empty()) {
            std::lock_guard lock(mutex_);
            session_id_ = x.session_id;
        }
        if (x.sse) x.finish();
        else if (!trim_lower(x.body, false).empty()) sink.message(x.body);
        return {};
    }

    void close() override {
        if (closing_.exchange(true)) return;
        if (listener_.joinable()) {
            listener_.request_stop();
            listener_.join();
        }
        bool has_session = false;
        {
            std::lock_guard lock(mutex_);
            has_session = !session_id_.empty();
        }
        if (Curl curl; has_session && curl.easy) {
            // Best effort: end the session on the server, with curl's default `Accept: */*`.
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
    // Sets the url and callbacks and the headers: the user's (the client-owned ones were refused by
    // validation), `Accept` (none leaves curl's `*/*`), session and version, and for the GET stream
    // (`resume`) the last event seen. Returns the agreed version.
    std::string prepare(Curl& curl, Exchange& x, std::string_view accept, bool resume = false) {
        for (const auto& [name, value] : spec_.headers) curl.header(name + ": " + value);
        if (!accept.empty()) curl.header("Accept: " + std::string(accept));
        std::string version;
        {
            std::lock_guard lock(mutex_);
            if (!session_id_.empty()) curl.header("Mcp-Session-Id: " + session_id_);
            if (!version_.empty()) curl.header("Mcp-Protocol-Version: " + version_);
            if (resume && !last_event_id_.empty()) curl.header("Last-Event-Id: " + last_event_id_);
            version = version_;
        }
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
        return version;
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
            if (!curl.easy) return;
            prepare(curl, x, "text/event-stream", true);
            curl_easy_setopt(curl.easy, CURLOPT_HTTPHEADER, curl.headers);
            curl_easy_setopt(curl.easy, CURLOPT_HTTPGET, 1L);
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

} // namespace

std::expected<void, std::string> init_http() {
    static const CURLcode rc = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (rc != CURLE_OK) return std::unexpected(std::string(curl_easy_strerror(rc)));
    return {};
}

std::unique_ptr<Transport> open_http(const HttpSpec& spec, Sink sink) { return std::make_unique<HttpTransport>(spec, std::move(sink)); }

} // namespace loa::mcp::rpc
