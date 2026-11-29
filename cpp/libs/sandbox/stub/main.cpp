// Exec stub that runs inside a sandbox: speaks the sandbox wire on stdin/stdout and runs
// commands in its root directory. Usage: `loa-sandbox-stub [ROOT]` (default: the cwd).
//
// On Windows a shell request, `/bin/sh -c SCRIPT sh`, runs through `cmd /S /C` (always present
// and fits the one-line commands agents send); one with positional arguments is a host script
// for a POSIX shell and runs through the `sh` on `PATH` (Git for Windows). Commands run in a
// process group (POSIX) or job object (Windows), so a timeout kills everything they started.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <signal.h>
#include <unistd.h>

#include <cerrno>
#endif

#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "../src/proto.hpp"
#include "loa/runtime/proc.hpp"

namespace wire = loa::sandbox::wire;
using loa::Errc;
using loa::Result;
using loa::runtime::Process;

namespace {

constexpr std::size_t CHUNK = 32 * 1024;

#ifdef _WIN32
Result<std::size_t> read_stdin(std::span<char> buf) {
    DWORD n = 0;
    if (::ReadFile(::GetStdHandle(STD_INPUT_HANDLE), buf.data(), static_cast<DWORD>(std::min<std::size_t>(buf.size(), MAXDWORD)), &n, nullptr))
        return n;
    if (::GetLastError() == ERROR_BROKEN_PIPE) return 0; // a closed pipe ends the stream
    return loa::fail(Errc::io, "reading stdin failed");
}

bool write_stdout(std::string_view bytes) {
    const HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
    for (DWORD n = 0; !bytes.empty(); bytes.remove_prefix(n)) {
        if (!::WriteFile(out, bytes.data(), static_cast<DWORD>(std::min<std::size_t>(bytes.size(), MAXDWORD)), &n, nullptr)) return false;
    }
    ::FlushFileBuffers(out);
    return true;
}

// `/bin/sh -c SCRIPT sh` becomes `cmd /S /C SCRIPT`; a shell request with positional arguments
// needs a POSIX `sh` from PATH; any other argv runs as given.
void to_native(std::vector<std::string>& argv) {
    const bool shell = argv.size() >= 4 && argv[0] == "/bin/sh" && argv[1] == "-c";
    if (shell && argv.size() == 4) argv = {"cmd", "/S", "/C", argv[2]};
    else if (shell) argv[0] = "sh";
}

void kill_group(std::int64_t) {} // the job object ends with its Process
#else
Result<std::size_t> read_stdin(std::span<char> buf) {
    for (;;) {
        const auto n = ::read(0, buf.data(), buf.size());
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno != EINTR) return loa::fail(Errc::io, "reading stdin failed");
    }
}

bool write_stdout(std::string_view bytes) {
    while (!bytes.empty()) {
        const auto n = ::write(1, bytes.data(), bytes.size());
        if (n >= 0) bytes.remove_prefix(static_cast<std::size_t>(n));
        else if (errno != EINTR) return false;
    }
    return true;
}

void to_native(std::vector<std::string>&) {}

// Whatever a finished command left running in its group.
void kill_group(std::int64_t pid) { ::kill(-static_cast<pid_t>(pid), SIGKILL); }
#endif

// Frames to the host; one lock per frame keeps frames whole. A gone host is noticed by the read loop.
std::mutex out_mutex;
void send(const wire::Msg& msg) {
    const auto frame = wire::frame(msg);
    std::scoped_lock lock(out_mutex);
    (void)write_stdout(frame);
}

// Running commands by request id, killed on shutdown.
std::mutex running_mutex;
std::map<std::uint32_t, std::shared_ptr<Process>> running;

std::thread pump(std::shared_ptr<Process> p, std::uint32_t id, bool err) {
    return std::thread([p = std::move(p), id, err] {
        std::string buf(CHUNK, '\0');
        for (;;) {
            auto n = err ? p->read_err(buf) : p->read_out(buf);
            if (!n || *n == 0) return;
            send(wire::Msg{.tag = err ? wire::Tag::err : wire::Tag::out, .id = id, .data = buf.substr(0, *n)});
        }
    });
}

// Waits for the command (killing its tree once the timeout passes) and reports its exit after its output.
void finish(std::shared_ptr<Process> p, std::uint32_t id, std::optional<std::uint64_t> timeout) {
    auto out = pump(p, id, false), err = pump(p, id, true);
    bool timed_out = false;
    auto status = p->wait(timeout ? std::optional(std::chrono::milliseconds(*timeout)) : std::nullopt);
    if (!status && status.error().code == Errc::timeout) {
        timed_out = true;
        p->kill_tree();
        status = p->wait();
    }
    kill_group(p->pid());
    out.join();
    err.join();
    {
        std::scoped_lock lock(running_mutex);
        running.erase(id);
    }
    if (!status) return send(wire::Msg{.tag = wire::Tag::error, .id = id, .data = "wait: " + status.error().msg});
    wire::Msg exit{.tag = wire::Tag::exit, .id = id};
    exit.status = {status->code, status->code ? std::nullopt : std::optional<std::int32_t>(status->signal), timed_out};
    send(exit);
}

Result<> start(const std::filesystem::path& root, std::uint32_t id, loa::sandbox::ExecRequest exec) {
    if (exec.argv.empty()) return loa::fail(Errc::invalid_argument, "empty argv");
    to_native(exec.argv);
    loa::runtime::ProcSpec spec{.program = exec.argv.front(),
                                .args = {exec.argv.begin() + 1, exec.argv.end()},
                                .env = std::move(exec.env),
                                .cwd = exec.cwd ? root / *exec.cwd : root,
                                .in = exec.stdin_data ? loa::runtime::Stdio::pipe : loa::runtime::Stdio::null};
    auto spawned = Process::spawn(spec);
    if (!spawned) return std::unexpected(spawned.error());
    auto p = std::make_shared<Process>(std::move(*spawned));
    {
        std::scoped_lock lock(running_mutex);
        running.emplace(id, p);
    }
    if (exec.stdin_data) {
        // A command may exit without reading its stdin; that is not an error.
        std::thread([p, data = std::move(*exec.stdin_data)] {
            (void)p->write(data);
            p->close_in();
        }).detach();
    }
    std::thread(finish, std::move(p), id, exec.timeout_ms).detach();
    return {};
}

} // namespace

int main(int argc, char** argv) {
    std::error_code ec;
    std::filesystem::path root = argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::current_path(ec);
    if (root.empty()) root = "/";
#ifndef _WIN32
    ::signal(SIGPIPE, SIG_IGN); // a gone host fails the write; children get default dispositions
    ::setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 0); // started with an empty environment
#endif
    {
        std::scoped_lock lock(out_mutex);
        if (!write_stdout(wire::hello())) std::_Exit(1);
    }
    const loa::sandbox::Channel in{read_stdin, {}, {}};
    std::string buf;
    // A frame we can't read means the stream is out of step; there is no safe way to continue.
    for (;;) {
        auto more = wire::read_frame(in, buf);
        if (!more || !*more) break;
        auto msg = wire::decode(buf);
        if (!msg || msg->tag != wire::Tag::exec) break;
        if (auto started = start(root, msg->id, std::move(msg->exec)); !started)
            send(wire::Msg{.tag = wire::Tag::error, .id = msg->id, .data = "spawn: " + started.error().msg});
    }
    {
        std::scoped_lock lock(running_mutex);
        for (const auto& [_, p] : running) p->kill_tree();
    }
    std::_Exit(0);
}
