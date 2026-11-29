// The one transport stack: newline-delimited JSON over a child's stdio (JSON-RPC 2.0 or a
// harness envelope) and HTTP + server-sent events against a local server.

#include "transport.hpp"

#include <curl/curl.h>

#include "../kit.hpp"
#include "loa/runtime/log.hpp"

namespace loa::harness {

namespace json = runtime::json;

namespace {

constexpr std::size_t ERR_TAIL = 4096;

std::optional<std::pair<std::string, Result<Json>>> jsonrpc_response(const Json& msg) {
    const Json* id = msg.find("id");
    if (!id || id->is_null() || msg.find("method")) return std::nullopt;
    if (const Json* error = msg.find("error")) {
        auto text = kit::jx::str_at(error, "message").value_or("error");
        const Json* code = error->find("code");
        return std::pair{kit::id_key(*id), fail(Errc::rejected, std::string(text) + (code ? " (" + json::dump(*code) + ")" : ""))};
    }
    const Json* result = msg.find("result");
    return std::pair{kit::id_key(*id), Result<Json>(result && !result->is_null() ? *result : Json(json::Object{}))};
}

void curl_init() {
    static const bool done = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    (void)done;
}

struct Easy {
    CURL* h = nullptr;
    curl_slist* headers = nullptr;
    std::string body;
    Easy(const contracts::Launch& launch, std::string_view path) {
        curl_init();
        h = curl_easy_init();
        if (!h) return;
        curl_easy_setopt(h, CURLOPT_URL, (launch.base_url.value_or("") + std::string(path)).c_str());
        curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
        for (const auto& [k, v] : launch.headers) headers = curl_slist_append(headers, (k + ": " + v).c_str());
    }
    ~Easy() {
        if (h) curl_easy_cleanup(h);
        if (headers) curl_slist_free_all(headers);
    }
};

size_t append_body(char* bytes, size_t size, size_t count, void* data) {
    static_cast<std::string*>(data)->append(bytes, size * count);
    return size * count;
}

} // namespace

Result<> Transport::start() {
    if (launch_.proc.program.empty()) return {};
    launch_.proc.in = runtime::Stdio::pipe;
    auto proc = runtime::Process::spawn(launch_.proc);
    if (!proc) {
        if (proc.error().code == Errc::not_found)
            return fail(Errc::not_found, "the harness executable `" + launch_.proc.program.string() + "` wasn't found");
        return std::unexpected(proc.error());
    }
    proc_.emplace(std::move(*proc));
    err_thread_ = std::jthread([this] { read_err(); });
    if (launch_.wire != contracts::Wire::http_sse) out_thread_ = std::jthread([this] { read_out(); });
    return {};
}

void Transport::read_err() {
    char buf[4096];
    for (;;) {
        auto n = proc_->read_err(buf);
        if (!n || *n == 0) return;
        std::scoped_lock lock(err_mutex_);
        err_tail_.append(buf, *n);
        if (err_tail_.size() > ERR_TAIL) err_tail_.erase(0, err_tail_.size() - ERR_TAIL);
    }
}

void Transport::read_out() {
    std::string pending;
    char buf[65536];
    for (;;) {
        auto n = proc_->read_out(buf);
        if (!n || *n == 0) break;
        pending.append(buf, *n);
        std::size_t start = 0;
        for (auto nl = pending.find('\n'); nl != std::string::npos; nl = pending.find('\n', start)) {
            line(std::string_view(pending).substr(start, nl - start));
            start = nl + 1;
        }
        pending.erase(0, start);
    }
    if (!pending.empty()) line(pending);
    Result<runtime::Exit> exit = fail(Errc::closed, "stopped");
    if (!stopping_) {
        std::scoped_lock lock(proc_mutex_);
        exit = proc_->wait(ms(2000));
    }
    std::string tail;
    {
        std::scoped_lock lock(err_mutex_);
        tail = std::string(kit::trim(err_tail_));
    }
    std::string why = "the harness exited" + (exit ? " (" + exit->to_string() + ")" : std::string());
    if (!tail.empty()) why += ": " + tail;
    closed(Error(stopping_ ? Errc::closed : Errc::io, std::move(why)));
}

void Transport::line(std::string_view text) {
    if (kit::trim(text).empty()) return;
    auto parsed = json::parse(text);
    if (!parsed) {
        runtime::log::debug("loa::harness", "dropped a non-JSON line: " + std::string(text.substr(0, 200)));
        return;
    }
    std::optional<Json> frame = std::move(*parsed);
    if (framing_.unwrap) frame = framing_.unwrap(std::move(*frame));
    if (!frame) return;
    auto response = framing_.response ? framing_.response(*frame) : jsonrpc_response(*frame);
    if (response) {
        std::scoped_lock lock(pending_mutex_);
        if (auto it = pending_.find(response->first); it != pending_.end()) {
            it->second.set_value(std::move(response->second));
            pending_.erase(it);
            if (!framing_.forward_responses) return;
        }
    }
    // Notifications, server requests and responses to frames the dialect wrote itself.
    inbound_(std::move(frame), nullptr);
}

void Transport::closed(Error error) {
    {
        std::scoped_lock lock(pending_mutex_);
        closed_ = error;
        for (auto& [_, promise] : pending_) promise.set_value(std::unexpected(error));
        pending_.clear();
    }
    inbound_(std::nullopt, &error);
}

Result<> Transport::write(const Json& frame) {
    if (!proc_) return fail(Errc::closed, "the harness has no stdin");
    std::scoped_lock lock(write_mutex_);
    auto n = proc_->write(json::dump(frame) + "\n");
    if (!n) return fail(Errc::closed, "writing to the harness: " + n.error().msg);
    return {};
}

std::string Transport::next_id() {
    std::scoped_lock lock(pending_mutex_);
    return kit::id_key(Json(static_cast<std::uint64_t>(next_id_)));
}

Result<Json> Transport::request(std::string_view method, Json params, ms timeout) {
    std::future<Result<Json>> reply;
    Json frame;
    std::string key;
    {
        std::scoped_lock lock(pending_mutex_);
        if (closed_) return std::unexpected(*closed_);
        const Json id = static_cast<std::uint64_t>(next_id_++);
        key = kit::id_key(id);
        frame = framing_.request ? framing_.request(id, method, std::move(params))
                                 : Json(json::Object{{"id", id}, {"method", method}, {"params", std::move(params)}});
        if (!framing_.request && framing_.jsonrpc_header) frame.set("jsonrpc", "2.0");
        reply = pending_[key].get_future();
    }
    if (auto ok = write(frame); !ok) {
        std::scoped_lock lock(pending_mutex_);
        pending_.erase(key);
        return std::unexpected(ok.error());
    }
    if (reply.wait_for(timeout) != std::future_status::ready) {
        std::scoped_lock lock(pending_mutex_);
        pending_.erase(key);
        return fail(Errc::timeout, std::string(method) + ": the harness didn't answer");
    }
    return reply.get();
}

Result<Json> Transport::http(std::string_view method, std::string_view path, const Json* body) {
    Easy easy(launch_, path);
    const std::string what = std::string(method) + " " + std::string(path);
    if (!easy.h) return fail(Errc::internal, what + ": curl initialization failed");
    const std::string verb(method), payload = body ? json::dump(*body) : std::string();
    curl_easy_setopt(easy.h, CURLOPT_CUSTOMREQUEST, verb.c_str());
    if (body) {
        easy.headers = curl_slist_append(easy.headers, "Content-Type: application/json");
        curl_easy_setopt(easy.h, CURLOPT_POSTFIELDS, payload.c_str());
        curl_easy_setopt(easy.h, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
    }
    curl_easy_setopt(easy.h, CURLOPT_HTTPHEADER, easy.headers);
    curl_easy_setopt(easy.h, CURLOPT_WRITEFUNCTION, append_body);
    curl_easy_setopt(easy.h, CURLOPT_WRITEDATA, &easy.body);
    if (auto rc = curl_easy_perform(easy.h); rc != CURLE_OK) return fail(Errc::io, what + ": " + curl_easy_strerror(rc));
    long status = 0;
    curl_easy_getinfo(easy.h, CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300)
        return fail(status == 401 ? Errc::auth : Errc::rejected, what + ": HTTP " + std::to_string(status) + ": " + easy.body);
    if (kit::trim(easy.body).empty()) return Json{};
    auto parsed = json::parse(easy.body);
    if (!parsed) return fail(Errc::protocol, what + ": " + parsed.error().msg);
    return std::move(*parsed);
}

void Transport::listen(std::string path) {
    sse_thread_ = std::jthread([this, path = std::move(path)] {
        struct Sse {
            Transport* self;
            std::string buf, data;
        } sse{this, {}, {}};
        Easy easy(launch_, path);
        easy.headers = curl_slist_append(easy.headers, "Accept: text/event-stream");
        curl_easy_setopt(easy.h, CURLOPT_HTTPHEADER, easy.headers);
        curl_easy_setopt(easy.h, CURLOPT_WRITEDATA, &sse);
        curl_easy_setopt(easy.h, CURLOPT_WRITEFUNCTION, +[](char* bytes, size_t size, size_t count, void* ctx) -> size_t {
            auto& s = *static_cast<Sse*>(ctx);
            s.buf.append(bytes, size * count);
            for (auto nl = s.buf.find('\n'); nl != std::string::npos; nl = s.buf.find('\n')) {
                std::string_view l(s.buf.data(), nl);
                if (l.ends_with('\r')) l.remove_suffix(1);
                if (l.starts_with("data:")) s.data += std::string(kit::trim(l.substr(5))) + '\n';
                else if (l.empty() && !s.data.empty()) {
                    if (auto v = json::parse(s.data)) s.self->inbound_(std::move(*v), nullptr);
                    s.data.clear();
                }
                s.buf.erase(0, nl + 1);
            }
            return size * count;
        });
        curl_easy_setopt(easy.h, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(easy.h, CURLOPT_XFERINFODATA, this);
        curl_easy_setopt(easy.h, CURLOPT_XFERINFOFUNCTION, +[](void* ctx, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return static_cast<Transport*>(ctx)->stopping_ ? 1 : 0;
        });
        const auto rc = curl_easy_perform(easy.h);
        if (!stopping_) closed(Error(Errc::io, std::string("the event stream ended: ") + curl_easy_strerror(rc)));
    });
}

void Transport::stop(ms grace) {
    if (stopping_.exchange(true)) return;
    if (proc_) {
        std::scoped_lock lock(proc_mutex_);
        proc_->close_in();
        if (grace.count() == 0 || !proc_->wait(grace)) proc_->kill_tree();
    }
    sse_thread_ = {};
    out_thread_ = {};
    err_thread_ = {};
}

} // namespace loa::harness
