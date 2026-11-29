// Thin exec stub that runs inside a sandbox: speaks `loa::sandbox::proto` on stdin/stdout and
// runs commands in its root directory. Usage: `loa-sandbox-stub [ROOT]` (default: the cwd).
//
// On Windows a shell request, `/bin/sh -c SCRIPT sh`, runs through `cmd /C` (always present and
// fits the one-line commands agents send); one with positional arguments is a host script for a
// POSIX shell and runs through the `sh` on `PATH` (Git for Windows). Cancelling kills the whole
// process tree (a Job Object). Only the POSIX half is built and tested on Linux.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

#include "loa/runtime/exec.hpp"
#else
#include <signal.h>
#include <unistd.h>

#include "../src/process.hpp"
#endif

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "loa/sandbox/channel.hpp"
#include "loa/sandbox/proto.hpp"

namespace proto = loa::sandbox::proto;
using loa::sandbox::ByteReader;
using loa::sandbox::ByteWriter;
using loa::sandbox::Result;

namespace {

constexpr std::size_t CHUNK = 32 * 1024;

struct Status {
    std::optional<std::int32_t> code;
    std::optional<std::int32_t> signal;
};

// Platform half: `Killer` ends a command with everything it started, `Child` is the handle to
// wait on, `spawn` starts a command with its pipes, `stdin_reader`/`stdout_writer` are the stub's stdio.
#ifdef _WIN32

loa::Error last_error(std::string_view what) { return loa::sandbox::error::os(what, static_cast<int>(::GetLastError())); }

class HandleReader final : public ByteReader {
  public:
    explicit HandleReader(HANDLE h) noexcept : h_(h) {}
    ~HandleReader() override {
        if (h_ != INVALID_HANDLE_VALUE) ::CloseHandle(h_);
    }
    HandleReader(const HandleReader&) = delete;
    HandleReader& operator=(const HandleReader&) = delete;
    Result<std::size_t> read(std::span<char> buf) override {
        DWORD n = 0;
        if (::ReadFile(h_, buf.data(), static_cast<DWORD>(std::min<std::size_t>(buf.size(), MAXDWORD)), &n, nullptr)) return n;
        if (::GetLastError() == ERROR_BROKEN_PIPE) return 0; // a closed pipe ends the stream
        return std::unexpected(last_error("read"));
    }

  private:
    HANDLE h_;
};

class HandleWriter final : public ByteWriter {
  public:
    explicit HandleWriter(HANDLE h) noexcept : h_(h) {}
    ~HandleWriter() override { (void)shutdown(); }
    HandleWriter(const HandleWriter&) = delete;
    HandleWriter& operator=(const HandleWriter&) = delete;
    Result<> write_all(std::string_view bytes) override {
        while (!bytes.empty()) {
            DWORD n = 0;
            const auto want = static_cast<DWORD>(std::min<std::size_t>(bytes.size(), MAXDWORD));
            if (!::WriteFile(h_, bytes.data(), want, &n, nullptr)) return std::unexpected(last_error("write"));
            bytes.remove_prefix(n);
        }
        ::FlushFileBuffers(h_);
        return {};
    }
    Result<> shutdown() override {
        if (h_ != INVALID_HANDLE_VALUE) ::CloseHandle(std::exchange(h_, INVALID_HANDLE_VALUE));
        return {};
    }

  private:
    HANDLE h_;
};

std::unique_ptr<ByteReader> stdin_reader() { return std::make_unique<HandleReader>(::GetStdHandle(STD_INPUT_HANDLE)); }
std::unique_ptr<ByteWriter> stdout_writer() { return std::make_unique<HandleWriter>(::GetStdHandle(STD_OUTPUT_HANDLE)); }

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

// One argument quoted for CommandLineToArgvW, as Rust std quotes `Command::arg`.
void append_arg(std::wstring& line, const std::wstring& arg) {
    if (!line.empty()) line += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        line += arg;
        return;
    }
    line += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        line.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        line += c;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

// `/bin/sh -c SCRIPT sh` becomes `cmd /S /C "SCRIPT"` with the script raw (cmd does not use
// CommandLineToArgvW quoting; `/S` strips just the outer pair). A shell request with positional
// arguments needs a POSIX `sh`; any other argv runs as given.
Result<std::wstring> command(const std::vector<std::string>& argv) {
    if (argv.empty()) return std::unexpected(loa::Error(loa::ErrorCode::invalid_argument, "empty argv"));
    const bool shell = argv.size() >= 2 && argv[0] == "/bin/sh" && argv[1] == "-c";
    if (shell && argv.size() == 4) return L"cmd /S /C \"" + widen(argv[2]) + L"\"";
    std::wstring line;
    if (shell) {
        auto sh = loa::runtime::exec::which("sh");
        if (!sh) return std::unexpected(loa::Error(loa::ErrorCode::not_found, "this request needs a POSIX sh on PATH (Git for Windows)"));
        append_arg(line, sh->wstring());
        append_arg(line, L"-c");
        for (std::size_t i = 2; i < argv.size(); ++i) append_arg(line, widen(argv[i]));
        return line;
    }
    for (const auto& arg : argv) append_arg(line, widen(arg));
    return line;
}

// The stub's environment with `env` on top (names compare case-insensitively), as a
// CreateProcessW environment block.
std::wstring environment(const std::vector<std::pair<std::string, std::string>>& env) {
    std::vector<std::wstring> vars;
    if (wchar_t* block = ::GetEnvironmentStringsW()) {
        for (const wchar_t* p = block; *p; p += std::wcslen(p) + 1) vars.emplace_back(p);
        ::FreeEnvironmentStringsW(block);
    }
    const auto name_of = [](const std::wstring& var) {
        // Skip a leading `=` (the per-drive current directories, `=C:=C:\`).
        std::wstring name = var.substr(0, var.find(L'=', 1));
        std::ranges::transform(name, name.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
        return name;
    };
    for (const auto& [key, value] : env) {
        auto var = widen(key) + L"=" + widen(value);
        std::erase_if(vars, [&, name = name_of(var)](const std::wstring& v) { return name_of(v) == name; });
        vars.push_back(std::move(var));
    }
    std::wstring block;
    for (const auto& v : vars) block += v + L'\0';
    return block + L'\0';
}

// The command's Job Object: killing it ends the command and every process it started.
class Job {
  public:
    Job(HANDLE job, HANDLE process) noexcept : job_(job), process_(process) {}
    ~Job() {
        ::CloseHandle(process_);
        ::CloseHandle(job_);
    }
    Job(const Job&) = delete;
    Job& operator=(const Job&) = delete;
    void kill() noexcept { ::TerminateJobObject(job_, 1); }
    [[nodiscard]] HANDLE process() const noexcept { return process_; }

  private:
    HANDLE job_;
    HANDLE process_;
};

using Killer = std::shared_ptr<Job>;
using Child = std::shared_ptr<Job>;

void kill(const Killer& killer) { killer->kill(); }

struct Spawned {
    Child child;
    Killer killer;
    std::unique_ptr<ByteWriter> in;
    std::unique_ptr<ByteReader> out, err;
};

// Created suspended, assigned to the job, then resumed, so nothing escapes the job.
Result<Spawned> spawn(proto::ExecRequest& exec, const std::filesystem::path& cwd) {
    auto line = command(exec.argv);
    if (!line) return std::unexpected(line.error());
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    const auto fail = [&](std::string_view what) {
        auto e = last_error(what);
        for (HANDLE h : {in_r, in_w, out_r, out_w, err_r, err_w}) {
            if (h) ::CloseHandle(h);
        }
        return std::unexpected(e);
    };
    if (!::CreatePipe(&out_r, &out_w, &inherit, 0) || !::CreatePipe(&err_r, &err_w, &inherit, 0)) return fail("pipe");
    if (exec.stdin_data) {
        if (!::CreatePipe(&in_r, &in_w, &inherit, 0)) return fail("pipe");
        ::SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    } else {
        in_r = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    }
    // Our ends must not be inherited.
    ::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (!job) return fail("job object");
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = err_w;
    PROCESS_INFORMATION pi{};
    auto env = environment(exec.env);
    auto dir = cwd.wstring();
    if (!::CreateProcessW(nullptr, line->data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
                          env.data(), dir.c_str(), &si, &pi)) {
        auto e = fail("CreateProcess");
        ::CloseHandle(job);
        return e;
    }
    if (!::AssignProcessToJobObject(job, pi.hProcess)) {
        auto e = fail("job object");
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        ::CloseHandle(job);
        return e;
    }
    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    // The child's ends belong to it now.
    ::CloseHandle(in_r);
    ::CloseHandle(out_w);
    ::CloseHandle(err_w);
    auto handle = std::make_shared<Job>(job, pi.hProcess);
    Spawned spawned{handle, handle, nullptr, std::make_unique<HandleReader>(out_r), std::make_unique<HandleReader>(err_r)};
    if (in_w) spawned.in = std::make_unique<HandleWriter>(in_w);
    return spawned;
}

// Waits for the command, then ends whatever it left running, so no background process outlives
// its command or keeps its output pipes open.
Result<Status> wait(const Child& child, const Killer& killer) {
    if (::WaitForSingleObject(child->process(), INFINITE) == WAIT_FAILED) return std::unexpected(last_error("wait"));
    DWORD code = 0;
    if (!::GetExitCodeProcess(child->process(), &code)) return std::unexpected(last_error("wait"));
    killer->kill();
    return Status{static_cast<std::int32_t>(code), std::nullopt};
}

#else // POSIX

namespace detail = loa::sandbox::detail;
using loa::sandbox::FdReader;
using loa::sandbox::FdWriter;

std::unique_ptr<ByteReader> stdin_reader() { return std::make_unique<FdReader>(0); }
std::unique_ptr<ByteWriter> stdout_writer() { return std::make_unique<FdWriter>(1); }

using Killer = int; // the process group the command leads
using Child = std::shared_ptr<detail::Process>;

void kill(Killer group) { ::kill(-group, SIGKILL); }

struct Spawned {
    Child child;
    Killer killer;
    std::unique_ptr<ByteWriter> in;
    std::unique_ptr<ByteReader> out, err;
};

Result<Spawned> spawn(proto::ExecRequest& exec, const std::filesystem::path& cwd) {
    if (exec.argv.empty()) return std::unexpected(loa::Error(loa::ErrorCode::invalid_argument, "empty argv"));
    detail::Spawn spec{.program = exec.argv.front(),
                       .args = {exec.argv.begin() + 1, exec.argv.end()},
                       .cwd = cwd,
                       .env = std::move(exec.env),
                       .in = exec.stdin_data ? detail::Stdio::piped : detail::Stdio::null,
                       .out = detail::Stdio::piped,
                       .err = detail::Stdio::piped,
                       .new_group = true,
                       .kill_on_drop = false};
    auto spawned = detail::Process::spawn(spec);
    if (!spawned) return std::unexpected(spawned.error());
    auto proc = std::make_shared<detail::Process>(std::move(*spawned));
    Spawned out{proc, proc->pid(), nullptr, std::make_unique<FdReader>(proc->take_stdout()), std::make_unique<FdReader>(proc->take_stderr())};
    if (exec.stdin_data) out.in = std::make_unique<FdWriter>(proc->take_stdin());
    return out;
}

Result<Status> wait(const Child& child, Killer) {
    auto status = child->wait();
    if (!status) return std::unexpected(status.error());
    return Status{detail::exit_code(*status), detail::exit_signal(*status)};
}

#endif

// Frames to the host; one lock per frame keeps frames whole. A gone host is noticed by the read loop.
struct Out {
    std::mutex mutex;
    std::unique_ptr<ByteWriter> writer = stdout_writer();
    void send(const proto::Response& response) {
        const auto frame = proto::frame(response);
        std::scoped_lock lock(mutex);
        (void)writer->write_all(frame);
    }
};

// Killers of running commands, by request id.
struct Running {
    std::mutex mutex;
    std::map<std::uint32_t, Killer> killers;
};

std::jthread pump(std::unique_ptr<ByteReader> pipe, std::shared_ptr<Out> out, std::uint32_t id, bool stderr) {
    return std::jthread([pipe = std::move(pipe), out = std::move(out), id, stderr] {
        std::string buf(CHUNK, '\0');
        for (;;) {
            auto n = pipe->read(buf);
            if (!n || *n == 0) return;
            if (stderr) out->send(proto::response::Stderr{id, buf.substr(0, *n)});
            else out->send(proto::response::Stdout{id, buf.substr(0, *n)});
        }
    });
}

// Waits for the command (killing its tree once the timeout passes) and reports its exit after
// the buffered output.
void finish(Child child, Killer killer, std::uint32_t id, std::optional<std::uint64_t> timeout, std::shared_ptr<Out> out,
            std::shared_ptr<Running> running, std::array<std::jthread, 2> pumps) {
    std::mutex m;
    std::condition_variable wake;
    bool finished = false, timed_out = false;
    std::jthread timer;
    if (timeout) {
        timer = std::jthread([&, deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(*timeout)] {
            std::unique_lock lock(m);
            if (!wake.wait_until(lock, deadline, [&] { return finished; })) {
                kill(killer);
                timed_out = true;
            }
        });
    }
    auto status = wait(child, killer);
    {
        std::scoped_lock lock(m);
        finished = true;
    }
    wake.notify_all();
    if (timer.joinable()) timer.join();
    for (auto& p : pumps) p.join();
    {
        std::scoped_lock lock(running->mutex);
        running->killers.erase(id);
    }
    if (status) {
        out->send(proto::response::Exit{id, proto::ExitStatus{status->code, status->signal, timed_out}});
    } else {
        out->send(proto::response::Error{id, "wait: " + status.error().message()});
    }
}

Result<> start(const std::filesystem::path& root, std::uint32_t id, proto::ExecRequest exec, const std::shared_ptr<Out>& out,
               const std::shared_ptr<Running>& running) {
    auto spawned = spawn(exec, exec.cwd ? root / *exec.cwd : root);
    if (!spawned) return std::unexpected(spawned.error());
    {
        std::scoped_lock lock(running->mutex);
        running->killers.emplace(id, spawned->killer);
    }
    if (exec.stdin_data && spawned->in) {
        // A command may exit without reading its stdin; that is not an error.
        std::thread([pipe = std::move(spawned->in), data = std::move(*exec.stdin_data)] { (void)pipe->write_all(data); }).detach();
    }
    std::array pumps{pump(std::move(spawned->out), out, id, false), pump(std::move(spawned->err), out, id, true)};
    std::thread(finish, std::move(spawned->child), spawned->killer, id, exec.timeout_ms, out, running, std::move(pumps)).detach();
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
        if (!proto::write_hello(*out->writer)) std::_Exit(1);
    }
    auto in = stdin_reader();
    std::string buf;
    // A frame we can't read means the stream is out of step; there is no safe way to continue.
    for (;;) {
        auto more = proto::read_frame(*in, buf);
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
        for (const auto& [_, killer] : running->killers) kill(killer);
    }
    std::_Exit(0);
}
