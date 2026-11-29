// Thin exec stub that runs inside a sandbox: speaks `loa::sandbox::proto` on stdin/stdout and
// runs commands in its root directory. Usage: `loa-sandbox-stub [ROOT]` (default: the cwd).

#include <signal.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "../src/process.hpp"
#include "loa/sandbox/channel.hpp"
#include "loa/sandbox/proto.hpp"

namespace proto = loa::sandbox::proto;
namespace detail = loa::sandbox::detail;
using loa::sandbox::FdReader;
using loa::sandbox::FdWriter;
using loa::sandbox::Result;

namespace {

constexpr std::size_t CHUNK = 32 * 1024;

// Frames to the host; one lock per frame keeps frames whole. A gone host is noticed by the read loop.
struct Out {
    std::mutex mutex;
    FdWriter writer{1};
    void send(const proto::Response& response) {
        const auto frame = proto::frame(response);
        std::scoped_lock lock(mutex);
        (void)writer.write_all(frame);
    }
};

// Process groups of running commands, by request id.
struct Running {
    std::mutex mutex;
    std::map<std::uint32_t, int> groups;
};

std::jthread pump(int fd, std::shared_ptr<Out> out, std::uint32_t id, bool stderr) {
    return std::jthread([pipe = std::make_shared<FdReader>(fd), out = std::move(out), id, stderr] {
        std::string buf(CHUNK, '\0');
        for (;;) {
            auto n = pipe->read(buf);
            if (!n || *n == 0) return;
            if (stderr) out->send(proto::response::Stderr{id, buf.substr(0, *n)});
            else out->send(proto::response::Stdout{id, buf.substr(0, *n)});
        }
    });
}

// Waits for the command (killing its group once the timeout passes) and reports its exit after
// the buffered output.
void finish(std::shared_ptr<detail::Process> child, std::uint32_t id, std::optional<std::uint64_t> timeout,
            std::shared_ptr<Out> out, std::shared_ptr<Running> running, std::array<std::jthread, 2> pumps) {
    const int group = child->pid();
    std::mutex m;
    std::condition_variable wake;
    bool finished = false, timed_out = false;
    std::jthread timer;
    if (timeout) {
        timer = std::jthread([&, deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(*timeout)] {
            std::unique_lock lock(m);
            if (!wake.wait_until(lock, deadline, [&] { return finished; })) {
                ::kill(-group, SIGKILL);
                timed_out = true;
            }
        });
    }
    auto status = child->wait();
    {
        std::scoped_lock lock(m);
        finished = true;
    }
    wake.notify_all();
    if (timer.joinable()) timer.join();
    for (auto& p : pumps) p.join();
    {
        std::scoped_lock lock(running->mutex);
        running->groups.erase(id);
    }
    if (status) {
        out->send(proto::response::Exit{id, proto::ExitStatus{detail::exit_code(*status), detail::exit_signal(*status), timed_out}});
    } else {
        out->send(proto::response::Error{id, "wait: " + status.error().message()});
    }
}

Result<> start(const std::filesystem::path& root, std::uint32_t id, proto::ExecRequest exec, const std::shared_ptr<Out>& out,
               const std::shared_ptr<Running>& running) {
    if (exec.argv.empty()) return std::unexpected(loa::Error(loa::ErrorCode::invalid_argument, "empty argv"));
    detail::Spawn spec{.program = exec.argv.front(),
                       .args = {exec.argv.begin() + 1, exec.argv.end()},
                       .cwd = exec.cwd ? root / *exec.cwd : root,
                       .env = std::move(exec.env),
                       .in = exec.stdin_data ? detail::Stdio::piped : detail::Stdio::null,
                       .out = detail::Stdio::piped,
                       .err = detail::Stdio::piped,
                       .new_group = true,
                       .kill_on_drop = false};
    auto spawned = detail::Process::spawn(spec);
    if (!spawned) return std::unexpected(spawned.error());
    auto child = std::make_shared<detail::Process>(std::move(*spawned));
    {
        std::scoped_lock lock(running->mutex);
        running->groups.emplace(id, child->pid());
    }
    if (exec.stdin_data) {
        // A command may exit without reading its stdin; that is not an error.
        std::thread([pipe = std::make_shared<FdWriter>(child->take_stdin()), data = std::move(*exec.stdin_data)] {
            (void)pipe->write_all(data);
        }).detach();
    }
    std::array pumps{pump(child->take_stdout(), out, id, false), pump(child->take_stderr(), out, id, true)};
    std::thread(finish, std::move(child), id, exec.timeout_ms, out, running, std::move(pumps)).detach();
    return {};
}

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path root;
    if (argc > 1) {
        root = argv[1];
    } else {
        std::error_code ec;
        root = std::filesystem::current_path(ec);
        if (ec) root = "/";
    }
    auto out = std::make_shared<Out>();
    auto running = std::make_shared<Running>();
    {
        std::scoped_lock lock(out->mutex);
        if (!proto::write_hello(out->writer)) std::_Exit(1);
    }
    FdReader in(0);
    std::string buf;
    // A frame we can't read means the stream is out of step; there is no safe way to continue.
    for (;;) {
        auto more = proto::read_frame(in, buf);
        if (!more || !*more) break;
        auto request = proto::decode_request(buf);
        if (!request) break;
        auto* exec = std::get_if<proto::request::Exec>(&*request);
        if (!exec) break;
        if (auto started = start(root, exec->id, std::move(exec->exec), out, running); !started) {
            out->send(proto::response::Error{exec->id, "spawn: " + started.error().message()});
        }
    }
    {
        std::scoped_lock lock(running->mutex);
        for (const auto& [_, group] : running->groups) ::kill(-group, SIGKILL);
    }
    std::_Exit(0);
}
