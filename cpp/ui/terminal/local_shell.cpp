// Local programs on a PTY. Unix: forkpty, the master polled by the reader thread, the child reaped after
// output ends. Windows: ConPTY with the output pipe peeked so reads can time out.

#include "terminal/pty.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace loa::ui::term {
namespace {

constexpr std::size_t READ_CHUNK = 64 * 1024;

// The app's environment with `TERM`, `COLORTERM` and then `extra` set over it.
std::vector<std::string> environment(const std::vector<std::pair<std::string, std::string>>& extra) {
    std::map<std::string, std::string> overrides{{"TERM", "xterm-256color"}, {"COLORTERM", "truecolor"}};
    for (const auto& [k, v] : extra) overrides.insert_or_assign(k, v);
    std::vector<std::string> out;
    const auto keep = [&](std::string entry) {
        const auto eq = entry.find('=', 1);
        if (eq != std::string::npos && !overrides.contains(entry.substr(0, eq))) out.push_back(std::move(entry));
    };
#if defined(_WIN32)
    if (wchar_t* block = GetEnvironmentStringsW()) {
        for (const wchar_t* p = block; *p; p += wcslen(p) + 1) {
            const int n = WideCharToMultiByte(CP_UTF8, 0, p, -1, nullptr, 0, nullptr, nullptr);
            std::string entry(std::size_t(n > 0 ? n - 1 : 0), '\0');
            if (n > 1) WideCharToMultiByte(CP_UTF8, 0, p, -1, entry.data(), n, nullptr, nullptr);
            keep(std::move(entry));
        }
        FreeEnvironmentStringsW(block);
    }
#else
    for (char** e = environ; e && *e; ++e) keep(*e);
#endif
    for (const auto& [k, v] : overrides) out.push_back(k + "=" + v);
    return out;
}

#if !defined(_WIN32)

std::uint16_t clamp16(int v) { return std::uint16_t(std::clamp(v, 1, 0xFFFF)); }

class LocalPty final : public Pty {
  public:
    LocalPty(int fd, pid_t pid) : fd_(fd), pid_(pid) {}
    ~LocalPty() override {
        hangup();
        ::close(fd_);
        if (!reaped_)
            std::thread([pid = pid_] {
                int status = 0;
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            }).detach();
    }

    Result<Read> read(std::chrono::milliseconds wait) override {
        pollfd p{fd_, POLLIN, 0};
        const int ready = ::poll(&p, 1, int(wait.count()));
        if (ready < 0 && errno != EINTR) return fail(Errc::io, std::strerror(errno));
        if (ready <= 0) return Read{};
        std::string buffer(READ_CHUNK, '\0');
        const auto n = ::read(fd_, buffer.data(), buffer.size());
        if (n > 0) return Read{buffer.substr(0, std::size_t(n))};
        // A PTY master's reads fail with EIO once every slave descriptor is closed.
        if (n < 0 && errno != EIO && errno != EINTR) return fail(Errc::io, std::strerror(errno));
        if (n < 0 && errno == EINTR) return Read{};
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
        std::lock_guard lock(mutex_);
        reaped_ = true;
        return Read{{}, true, WIFEXITED(status) ? std::optional(std::uint32_t(WEXITSTATUS(status))) : std::nullopt};
    }
    Result<> write(std::string_view bytes) override {
        while (!bytes.empty()) {
            const auto n = ::write(fd_, bytes.data(), bytes.size());
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return fail(Errc::io, std::strerror(errno));
            bytes.remove_prefix(std::size_t(n));
        }
        return {};
    }
    Result<> resize(Grid s) override {
        const winsize ws{clamp16(s.rows), clamp16(s.cols), 0, 0};
        if (::ioctl(fd_, TIOCSWINSZ, &ws) < 0) return fail(Errc::io, std::strerror(errno));
        return {};
    }
    void hangup() override {
        std::lock_guard lock(mutex_);
        if (!reaped_) ::kill(pid_, SIGHUP);
    }

  private:
    int fd_;
    pid_t pid_;
    std::mutex mutex_;
    bool reaped_ = false;
};

#else

std::wstring wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(std::size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

std::string last_error() { return std::system_category().message(int(GetLastError())); }

// `arg` quoted for `CommandLineToArgvW`.
std::wstring quote(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out.push_back(c);
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}

// ConPTY keeps its output pipe open after the shell exits; closing the pseudoconsole flushes it so the
// reader reaches EOF.
class ConsolePty final : public Pty {
  public:
    HPCON console = nullptr;
    HANDLE input = INVALID_HANDLE_VALUE, output = INVALID_HANDLE_VALUE, process = nullptr;

    ~ConsolePty() override {
        hangup();
        if (console) ClosePseudoConsole(console);
        for (HANDLE h : {input, output})
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (process) CloseHandle(process);
    }
    Result<Read> read(std::chrono::milliseconds wait) override {
        const auto until = std::chrono::steady_clock::now() + wait;
        for (;;) {
            DWORD available = 0;
            if (!PeekNamedPipe(output, nullptr, 0, nullptr, &available, nullptr)) break;
            if (available > 0) {
                std::string buffer(std::min<std::size_t>(available, READ_CHUNK), '\0');
                DWORD n = 0;
                if (ReadFile(output, buffer.data(), DWORD(buffer.size()), &n, nullptr) && n > 0) return Read{buffer.substr(0, n)};
                break;
            }
            if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0 && console) {
                ClosePseudoConsole(console);
                console = nullptr;
                continue;
            }
            if (std::chrono::steady_clock::now() >= until) return Read{};
            Sleep(10);
        }
        if (GetLastError() != ERROR_BROKEN_PIPE && GetLastError() != ERROR_SUCCESS) return fail(Errc::io, last_error());
        WaitForSingleObject(process, INFINITE);
        DWORD code = 0;
        return Read{{}, true, GetExitCodeProcess(process, &code) ? std::optional(std::uint32_t(code)) : std::nullopt};
    }
    Result<> write(std::string_view bytes) override {
        DWORD written = 0;
        for (std::size_t at = 0; at < bytes.size(); at += written)
            if (!WriteFile(input, bytes.data() + at, DWORD(bytes.size() - at), &written, nullptr)) return fail(Errc::io, last_error());
        return {};
    }
    Result<> resize(Grid s) override {
        if (!console) return fail(Errc::closed, "the console is closed");
        if (FAILED(ResizePseudoConsole(console, COORD{SHORT(s.cols), SHORT(s.rows)}))) return fail(Errc::io, last_error());
        return {};
    }
    void hangup() override {
        if (process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) TerminateProcess(process, 1);
    }
};

#endif

} // namespace

Result<std::unique_ptr<Pty>> open_local(const LocalShell& shell, Grid size) {
    std::error_code fs_error;
    if (!std::filesystem::is_directory(shell.cwd, fs_error)) return fail(Errc::not_found, "not a directory: " + shell.cwd.string());
    const auto env = environment(shell.env);
#if !defined(_WIN32)
    // Everything the child needs is built before the fork: only async-signal-safe calls follow it.
    std::string program;
    std::vector<std::string> args;
    if (shell.program) {
        program = shell.program->string();
        args.push_back(program);
        args.insert(args.end(), shell.args.begin(), shell.args.end());
    } else {
        const char* login = std::getenv("SHELL");
        if (!login || !*login) {
            const passwd* pw = ::getpwuid(::getuid());
            login = pw && pw->pw_shell && *pw->pw_shell ? pw->pw_shell : "/bin/sh";
        }
        program = login;
        // A leading `-` makes it a login shell.
        args.push_back("-" + std::filesystem::path(program).filename().string());
    }
    std::vector<char*> argv, envp;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    auto env_storage = env;
    for (auto& e : env_storage) envp.push_back(e.data());
    envp.push_back(nullptr);
    const std::string cwd = shell.cwd.string();
    const bool search = shell.program.has_value();

    int report[2];
    if (::pipe2(report, O_CLOEXEC) < 0) return fail(Errc::io, std::strerror(errno));
    winsize ws{clamp16(size.rows), clamp16(size.cols), 0, 0};
    int master = -1;
    const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) {
        const int e = errno;
        ::close(report[0]);
        ::close(report[1]);
        return fail(Errc::io, std::strerror(e));
    }
    if (pid == 0) {
        ::close(report[0]);
        for (const int sig : {SIGPIPE, SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGCHLD}) ::signal(sig, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        ::sigprocmask(SIG_SETMASK, &none, nullptr);
        if (::chdir(cwd.c_str()) == 0) {
            if (search) ::execvpe(program.c_str(), argv.data(), envp.data());
            else ::execve(program.c_str(), argv.data(), envp.data());
        }
        const int e = errno;
        (void)!::write(report[1], &e, sizeof e);
        ::_exit(127);
    }
    ::close(report[1]);
    int exec_error = 0;
    ssize_t n = 0;
    do n = ::read(report[0], &exec_error, sizeof exec_error);
    while (n < 0 && errno == EINTR);
    ::close(report[0]);
    if (n == ssize_t(sizeof exec_error)) {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        ::close(master);
        return fail(Errc::io, program + ": " + std::strerror(exec_error));
    }
    ::fcntl(master, F_SETFD, FD_CLOEXEC);
    return std::make_unique<LocalPty>(master, pid);
#else
    auto c = std::make_unique<ConsolePty>();
    HANDLE in_read = nullptr, out_write = nullptr;
    if (!CreatePipe(&in_read, &c->input, nullptr, 0) || !CreatePipe(&c->output, &out_write, nullptr, 0))
        return fail(Errc::io, last_error());
    const HRESULT hr = CreatePseudoConsole(COORD{SHORT(size.cols), SHORT(size.rows)}, in_read, out_write, 0, &c->console);
    CloseHandle(in_read);
    CloseHandle(out_write);
    if (FAILED(hr)) return fail(Errc::io, std::system_category().message(hr));
    std::wstring command;
    if (shell.program) {
        command = quote(shell.program->wstring());
        for (const auto& a : shell.args) command += L" " + quote(wide(a));
    } else {
        const char* comspec = std::getenv("COMSPEC");
        command = quote(wide(comspec && *comspec ? comspec : "cmd.exe"));
    }
    std::wstring block;
    for (const auto& e : env) block += wide(e) + L'\0';
    block += L'\0';
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<std::byte> attributes(bytes);
    STARTUPINFOEXW info{};
    info.StartupInfo.cb = sizeof info;
    info.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(info.lpAttributeList, 1, 0, &bytes) ||
        !UpdateProcThreadAttribute(info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, c->console, sizeof c->console,
                                   nullptr, nullptr))
        return fail(Errc::io, last_error());
    PROCESS_INFORMATION process{};
    const std::wstring cwd = shell.cwd.wstring();
    const BOOL ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE,
                                   EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, block.data(), cwd.c_str(),
                                   &info.StartupInfo, &process);
    DeleteProcThreadAttributeList(info.lpAttributeList);
    if (!ok) return fail(Errc::io, last_error());
    CloseHandle(process.hThread);
    c->process = process.hProcess;
    return std::unique_ptr<Pty>(std::move(c));
#endif
}

} // namespace loa::ui::term
