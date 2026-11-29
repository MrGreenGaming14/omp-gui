#include "loa/runtime/exec.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>

#include "loa/runtime/proc.hpp"

extern char** environ;

namespace loa::runtime::exec {

namespace {

std::string first_stderr(std::string_view stderr_text) {
    for (std::size_t pos = 0; pos <= stderr_text.size();) {
        auto nl = stderr_text.find('\n', pos);
        auto line = stderr_text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
        const auto b = line.find_first_not_of(" \t\r\v\f");
        if (b != std::string_view::npos) {
            const auto e = line.find_last_not_of(" \t\r\v\f");
            return std::string(line.substr(b, e - b + 1));
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return "no output";
}

// Rust's `String::from_utf8_lossy`: each maximal invalid sequence becomes U+FFFD.
std::string lossy(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<unsigned char>(s[i]);
        std::size_t need = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (b < 0x80) need = 0;
        else if (b >= 0xC2 && b <= 0xDF) need = 1;
        else if (b >= 0xE0 && b <= 0xEF) {
            need = 2;
            if (b == 0xE0) lo = 0xA0;
            if (b == 0xED) hi = 0x9F;
        } else if (b >= 0xF0 && b <= 0xF4) {
            need = 3;
            if (b == 0xF0) lo = 0x90;
            if (b == 0xF4) hi = 0x8F;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        std::size_t k = 1;
        for (; k <= need; ++k) {
            if (i + k >= s.size()) break;
            const auto c = static_cast<unsigned char>(s[i + k]);
            if (c < (k == 1 ? lo : 0x80) || c > (k == 1 ? hi : 0xBF)) break;
        }
        if (k == need + 1) {
            out.append(s.substr(i, need + 1));
            i += need + 1;
        } else {
            out += "\xEF\xBF\xBD";
            i += k;
        }
    }
    return out;
}

std::string join(const std::vector<std::string>& args) {
    std::string out;
    for (const auto& a : args) out += (out.empty() ? "" : " ") + a;
    return out;
}

} // namespace

char* const* process_env() noexcept { return environ; }

std::vector<char*> c_strings(std::vector<std::string>& items) {
    std::vector<char*> out;
    out.reserve(items.size() + 1);
    for (auto& s : items) out.push_back(s.data());
    out.push_back(nullptr);
    return out;
}

Command command(const Path& program, std::vector<std::string> args, std::vector<std::pair<std::string, std::string>> env,
                std::optional<Path> current_dir) {
    return Command{fs::resolve(program), std::move(args), std::move(env), std::move(current_dir)};
}

bool ExitStatus::success() const noexcept { return WIFEXITED(raw) && WEXITSTATUS(raw) == 0; }

std::optional<int> ExitStatus::code() const noexcept {
    return WIFEXITED(raw) ? std::optional<int>(WEXITSTATUS(raw)) : std::nullopt;
}

std::string ExitStatus::to_string() const {
    if (WIFEXITED(raw)) return "exit status: " + std::to_string(WEXITSTATUS(raw));
    if (WIFSIGNALED(raw)) {
        const int sig = WTERMSIG(raw);
        std::string out = "signal: " + std::to_string(sig);
        if (const char* name = sigabbrev_np(sig)) out += std::string(" (SIG") + name + ")";
        if (WCOREDUMP(raw)) out += " (core dumped)";
        return out;
    }
    return "unrecognized wait status: " + std::to_string(raw);
}

std::expected<Output, Error> output(const Command& cmd, std::optional<std::chrono::milliseconds> timeout) {
    auto r = run({.program = cmd.program, .args = cmd.args, .env = cmd.env, .env_remove = cmd.env_remove, .cwd = cmd.current_dir},
                 {}, timeout);
    if (!r) return std::unexpected(std::move(r.error()));
    const int raw = r->status.code ? (*r->status.code & 0xff) << 8 : r->status.signal & 0x7f;
    return Output{ExitStatus{raw}, std::move(r->out), std::move(r->err)};
}

std::expected<std::string, Error> probe_cli(const Path& exe, const std::vector<std::string>& args, std::chrono::milliseconds timeout) {
    const auto shown = exe.string();
    auto out = output(Command{exe, args, {}, {}}, timeout);
    if (!out && out.error().code == Errc::timeout) return fail(Errc::timeout, "`" + shown + "` didn't answer " + join(args));
    if (!out) return fail(out.error().code, "`" + shown + "` didn't run: " + out.error().msg);
    if (!out->status.success())
        return fail(Errc::io, "`" + shown + " " + join(args) + "` failed (" + out->status.to_string() +
                                  "): " + first_stderr(text::lossy(out->err)));
    return text::lossy(out->out);
}

std::expected<std::string, std::string> run_checked(const Command& cmd) {
    auto out = output(cmd);
    if (!out) return std::unexpected(out.error().to_string());
    if (!out->status.success()) return std::unexpected(out->status.to_string() + ": " + first_stderr(text::lossy(out->err)));
    return text::lossy(out->out);
}

struct StderrTail::State {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::string> ring;
    bool closed = false;
};

StderrTail StderrTail::spawn(int fd, std::size_t lines) {
    auto state = std::make_shared<State>();
    const auto cap = std::max<std::size_t>(lines, 1);
    std::thread([state, fd, cap] {
        auto push = [&](std::string_view raw) {
            auto line = text::lossy(raw);
            line.erase(line.find_last_not_of(" \t\n\r\v\f") + 1);
            std::scoped_lock lock(state->mutex);
            if (state->ring.size() >= cap) state->ring.pop_front();
            state->ring.push_back(std::move(line));
        };
        std::string pending;
        char buf[4096];
        for (;;) {
            const auto n = ::read(fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pending.append(buf, static_cast<std::size_t>(n));
            for (auto nl = pending.find('\n'); nl != std::string::npos; nl = pending.find('\n')) {
                push(std::string_view(pending).substr(0, nl + 1));
                pending.erase(0, nl + 1);
            }
        }
        if (!pending.empty()) push(pending);
        ::close(fd);
        std::scoped_lock lock(state->mutex);
        state->closed = true;
        state->cv.notify_all();
    }).detach();
    return StderrTail(std::move(state));
}

std::string StderrTail::joined() const {
    std::scoped_lock lock(state_->mutex);
    std::string out;
    for (std::size_t i = 0; i < state_->ring.size(); ++i) out += (i ? "\n" : "") + state_->ring[i];
    return out;
}

bool StderrTail::wait_closed(std::chrono::milliseconds timeout) const {
    std::unique_lock lock(state_->mutex);
    return state_->cv.wait_for(lock, timeout, [&] { return state_->closed; });
}

} // namespace loa::runtime::exec
