// Thin exec stub that runs inside a sandbox (Rust `loa-sandbox-stub`).
//
// Speaks `loa::sandbox::proto` on stdin and stdout and runs commands in its root directory. It
// holds no secrets and opens no connections; the environment it was started with is all its
// commands see.
//
// Usage: `loa-sandbox-stub [ROOT]`. `ROOT` defaults to the current directory.
//
// On Windows a shell request, `/bin/sh -c SCRIPT sh`, runs through `cmd /C` (cmd rather than
// PowerShell: it is always present and matches the simple one-line commands agents send); one
// with positional arguments is a host script for a POSIX shell and runs through the `sh` on
// `PATH` (Git for Windows). Cancelling kills the whole process tree.
//
// The platform half (spawning, killing a command's tree, waiting, the stub's own stdio) sits in
// the `#ifdef _WIN32` / `#else` blocks below; the protocol loop above them is shared. Only the
// POSIX half is built and tested on Linux. The Windows half mirrors Rust's
// `#[cfg(windows)]` code but has not been compiled or run here.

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

#ifdef _WIN32
#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

#include "loa/runtime/exec.hpp"
#else
#include "../src/process.hpp"
#endif

namespace proto = loa::sandbox::proto;
using loa::sandbox::Result;

namespace {

// Output chunk size for command stdout and stderr.
constexpr std::size_t CHUNK = 32 * 1024;

// ---------------------------------------------------------------------------------------------
// Platform half: `Killer` ends a command with everything it started, `Child` is the handle to
// wait on, `spawn` starts a command with its pipes, `stdio()` is the stub's own stdin/stdout.

struct Status {
    std::optional<std::int32_t> code;
    std::optional<std::int32_t> signal;
};

#ifdef _WIN32

[[nodiscard]] loa::Error last_error(std::string_view what) {
    return loa::sandbox::error::os(what, static_cast<int>(::GetLastError()));
}

// Reads from an owned handle, closed on destruction.
class HandleReader final : public loa::sandbox::ByteReader {
  public:
    explicit HandleReader(HANDLE h) noexcept : h_(h) {}
    ~HandleReader() override {
        if (h_ != INVALID_HANDLE_VALUE) ::CloseHandle(h_);
    }
    HandleReader(const HandleReader&) = delete;
    HandleReader& operator=(const HandleReader&) = delete;
    Result<std::size_t> read(std::span<char> buf) override {
        DWORD n = 0;
        const auto want = static_cast<DWORD>(std::min<std::size_t>(buf.size(), MAXDWORD));
        if (::ReadFile(h_, buf.data(), want, &n, nullptr)) return n;
        // A closed pipe is the end of the stream.
        if (::GetLastError() == ERROR_BROKEN_PIPE) return 0;
        return std::unexpected(last_error("read"));
    }

  private:
    HANDLE h_;
};

// Writes to an owned handle, closed on destruction or `shutdown`.
class HandleWriter final : public loa::sandbox::ByteWriter {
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

std::unique_ptr<loa::sandbox::ByteReader> stdin_reader() {
    return std::make_unique<HandleReader>(::GetStdHandle(STD_INPUT_HANDLE));
}
std::unique_ptr<loa::sandbox::ByteWriter> stdout_writer() {
    return std::make_unique<HandleWriter>(::GetStdHandle(STD_OUTPUT_HANDLE));
}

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
        if (c == L'"') line.append(backslashes * 2 + 1, L'\\');
        else line.append(backslashes, L'\\');
        backslashes = 0;
        line += c;
    }
    line.append(backslashes * 2, L'\\');
    line += L'"';
}

// The command line for `argv`. `/bin/sh -c SCRIPT sh` becomes `cmd /S /C "SCRIPT"`, the script
// raw: argument quoting is for CommandLineToArgvW, which cmd does not use, and would mangle
// quotes inside the script. `/S` strips just the outer pair added here. A shell request with
// positional arguments needs a POSIX `sh`; any other argv runs as given.
Result<std::wstring> command(const std::vector<std::string>& argv) {
    if (argv.empty()) return std::unexpected(loa::Error(loa::ErrorCode::invalid_argument, "empty argv"));
    const bool shell = argv.size() >= 2 && argv[0] == "/bin/sh" && argv[1] == "-c";
    std::wstring line;
    if (shell && argv.size() == 4) {
        line = L"cmd /S /C \"" + widen(argv[2]) + L"\"";
        return line;
    }
    if (shell) {
        auto sh = loa::runtime::exec::which("sh");
        if (!sh) {
            return std::unexpected(loa::Error(loa::ErrorCode::not_found, "this request needs a POSIX sh on PATH (Git for Windows)"));
        }
        append_arg(line, sh->wstring());
        append_arg(line, L"-c");
        for (std::size_t i = 2; i < argv.size(); ++i) append_arg(line, widen(argv[i]));
        return line;
    }
    for (const auto& arg : argv) append_arg(line, widen(arg));
    return line;
}

// The stub's environment with `env` added on top (names compare case-insensitively), as a
// CreateProcessW environment block.
std::wstring environment(const std::vector<std::pair<std::string, std::string>>& env) {
    std::vector<std::wstring> vars;
    if (wchar_t* block = ::GetEnvironmentStringsW()) {
        for (const wchar_t* p = block; *p; p += std::wcslen(p) + 1) vars.emplace_back(p);
        ::FreeEnvironmentStringsW(block);
    }
    const auto name_of = [](const std::wstring& var) {
        // Skip a leading `=` (the per-drive current directories, `=C:=C:\`).
        const auto eq = var.find(L'=', 1);
        std::wstring name = var.substr(0, eq);
        std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
        return name;
    };
    for (const auto& [key, value] : env) {
        auto var = widen(key) + L"=" + widen(value);
        const auto name = name_of(var);
        std::erase_if(vars, [&](const std::wstring& v) { return name_of(v) == name; });
        vars.push_back(std::move(var));
    }
    std::wstring block;
    for (const auto& v : vars) block += v + L'\0';
    block += L'\0';
    return block;
}

// The command's Job Object: killing it ends the command and every process it started, however
// deep.
class Job {
  public:
    explicit Job(HANDLE job, HANDLE process) noexcept : job_(job), process_(process) {}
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
    std::unique_ptr<loa::sandbox::ByteWriter> in;
    std::unique_ptr<loa::sandbox::ByteReader> out;
    std::unique_ptr<loa::sandbox::ByteReader> err;
};

// Spawns the command inside a Job Object: created suspended, assigned to the job, then resumed,
// so nothing escapes the job.
Result<Spawned> spawn(const proto::ExecRequest& exec, const std::filesystem::path& cwd) {
    auto line = command(exec.argv);
    if (!line) return std::unexpected(line.error());
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    // Pipe pairs: [child end, our end]. Our ends must not be inherited.
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    const auto close_all = [&] {
        for (HANDLE h : {in_r, in_w, out_r, out_w, err_r, err_w}) {
            if (h) ::CloseHandle(h);
        }
    };
    if (!::CreatePipe(&out_r, &out_w, &inherit, 0) || !::CreatePipe(&err_r, &err_w, &inherit, 0)) {
        auto e = last_error("pipe");
        close_all();
        return std::unexpected(e);
    }
    if (exec.stdin_data) {
        if (!::CreatePipe(&in_r, &in_w, &inherit, 0)) {
            auto e = last_error("pipe");
            close_all();
            return std::unexpected(e);
        }
        ::SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    } else {
        in_r = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    }
    ::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        auto e = last_error("job object");
        close_all();
        return std::unexpected(e);
    }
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
        auto e = last_error("CreateProcess");
        ::CloseHandle(job);
        close_all();
        return std::unexpected(e);
    }
    if (!::AssignProcessToJobObject(job, pi.hProcess)) {
        auto e = last_error("job object");
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        ::CloseHandle(job);
        close_all();
        return std::unexpected(e);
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

// Waits for the command to exit, then ends whatever it left running, so no background process
// outlives its command or keeps its output pipes open.
Result<Status> wait(const Child& child, const Killer& killer) {
    if (::WaitForSingleObject(child->process(), INFINITE) == WAIT_FAILED) return std::unexpected(last_error("wait"));
    DWORD code = 0;
    if (!::GetExitCodeProcess(child->process(), &code)) return std::unexpected(last_error("wait"));
    killer->kill();
    return Status{static_cast<std::int32_t>(code), std::nullopt};
}

#else // POSIX

namespace detail = loa::sandbox::detail;

std::unique_ptr<loa::sandbox::ByteReader> stdin_reader() { return std::make_unique<loa::sandbox::FdReader>(0); }
std::unique_ptr<loa::sandbox::ByteWriter> stdout_writer() { return std::make_unique<loa::sandbox::FdWriter>(1); }

// The process group the command leads.
using Killer = int;
using Child = std::shared_ptr<detail::Process>;

void kill(Killer group) { ::kill(-group, SIGKILL); }

struct Spawned {
    Child child;
    Killer killer;
    std::unique_ptr<loa::sandbox::ByteWriter> in;
    std::unique_ptr<loa::sandbox::ByteReader> out;
    std::unique_ptr<loa::sandbox::ByteReader> err;
};

Result<Spawned> spawn(proto::ExecRequest& exec, const std::filesystem::path& cwd) {
    if (exec.argv.empty()) return std::unexpected(loa::Error(loa::ErrorCode::invalid_argument, "empty argv"));
    detail::Spawn spec;
    spec.program = exec.argv.front();
    spec.args.assign(exec.argv.begin() + 1, exec.argv.end());
    spec.cwd = cwd;
    spec.env = std::move(exec.env);
    spec.in = exec.stdin_data ? detail::Stdio::piped : detail::Stdio::null;
    spec.out = detail::Stdio::piped;
    spec.err = detail::Stdio::piped;
    spec.new_group = true;
    spec.kill_on_drop = false;
    auto spawned = detail::Process::spawn(spec);
    if (!spawned) return std::unexpected(spawned.error());
    auto proc = std::make_shared<detail::Process>(std::move(*spawned));
    Spawned out{proc, proc->pid(), nullptr, std::make_unique<loa::sandbox::FdReader>(proc->take_stdout()),
                std::make_unique<loa::sandbox::FdReader>(proc->take_stderr())};
    if (exec.stdin_data) out.in = std::make_unique<loa::sandbox::FdWriter>(proc->take_stdin());
    return out;
}

Result<Status> wait(const Child& child, Killer) {
    auto status = child->wait();
    if (!status) return std::unexpected(status.error());
    return Status{detail::exit_code(*status), detail::exit_signal(*status)};
}

#endif

// ---------------------------------------------------------------------------------------------
// Shared half: the protocol loop.

// Frames to the host. One lock per frame keeps frames whole.
class Out {
  public:
    void send(const proto::Response& response) {
        const auto frame = proto::frame(response);
        std::scoped_lock lock(mutex_);
        // If the host is gone there is nobody to tell; the read loop sees the closed stdin and
        // ends the stub.
        (void)writer_->write_all(frame);
    }
    std::mutex& mutex() { return mutex_; }
    loa::sandbox::ByteWriter& writer() { return *writer_; }

  private:
    std::mutex mutex_;
    std::unique_ptr<loa::sandbox::ByteWriter> writer_ = stdout_writer();
};

// Killers of running commands, by request id.
struct Running {
    std::mutex mutex;
    std::map<std::uint32_t, Killer> killers;
};

// Forwards one output pipe as frames until it closes.
std::jthread pump(std::unique_ptr<loa::sandbox::ByteReader> pipe, std::shared_ptr<Out> out, std::uint32_t id, bool stderr) {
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

class Stub {
  public:
    Stub(std::filesystem::path root, std::shared_ptr<Out> out) : root_(std::move(root)), out_(std::move(out)) {}

    // False when the stub should end.
    bool handle(proto::Request request) {
        auto* exec = std::get_if<proto::request::Exec>(&request);
        if (!exec) return false;
        if (auto started = start(exec->id, std::move(exec->exec)); !started) {
            out_->send(proto::response::Error{exec->id, "spawn: " + started.error().message()});
        }
        return true;
    }

    void kill_all() {
        std::scoped_lock lock(running_->mutex);
        for (const auto& [_, killer] : running_->killers) kill(killer);
    }

  private:
    // Starts the command with a pump per output pipe and a thread that waits for it (under a
    // watchdog when it has a timeout), then reports its exit.
    Result<> start(std::uint32_t id, proto::ExecRequest exec) {
        auto spawned = spawn(exec, exec.cwd ? root_ / *exec.cwd : root_);
        if (!spawned) return std::unexpected(spawned.error());
        auto killer = spawned->killer;
        {
            std::scoped_lock lock(running_->mutex);
            running_->killers.emplace(id, killer);
        }
        if (exec.stdin_data && spawned->in) {
            // A command may exit without reading its stdin; that is not an error.
            std::thread([pipe = std::move(spawned->in), data = std::move(*exec.stdin_data)] { (void)pipe->write_all(data); }).detach();
        }
        auto stdout_pump = pump(std::move(spawned->out), out_, id, false);
        auto stderr_pump = pump(std::move(spawned->err), out_, id, true);
        std::thread([child = std::move(spawned->child), killer, id, timeout = exec.timeout_ms, out = out_, running = running_,
                     pumps = std::array{std::move(stdout_pump), std::move(stderr_pump)}]() mutable {
            // Waits for the command, killing its tree once the timeout passes.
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
            // Output that is still buffered goes out before the exit.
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
        }).detach();
        return {};
    }

    std::filesystem::path root_;
    std::shared_ptr<Out> out_;
    std::shared_ptr<Running> running_ = std::make_shared<Running>();
};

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
    {
        std::scoped_lock lock(out->mutex());
        if (!proto::write_hello(out->writer())) std::_Exit(1);
    }
    Stub stub(root, out);
    auto in = stdin_reader();
    std::string buf;
    // A frame we can't read means the stream is out of step; there is no safe way to continue.
    for (;;) {
        auto more = proto::read_frame(*in, buf);
        if (!more || !*more) break;
        auto request = proto::decode_request(buf);
        if (!request || !stub.handle(std::move(*request))) break;
    }
    stub.kill_all();
    std::_Exit(0);
}
