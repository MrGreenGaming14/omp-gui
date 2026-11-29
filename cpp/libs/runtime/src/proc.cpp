#include "loa/runtime/proc.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "loa/runtime/fs.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#endif

namespace loa::runtime {

namespace {

std::optional<std::string_view> getenv_view(const char* key) {
    const char* v = std::getenv(key);
    return v ? std::optional<std::string_view>(v) : std::nullopt;
}

// The PATH the child searches: its own override when `env` sets one, else ours.
std::optional<std::string_view> child_path(const ProcSpec& spec) {
    for (const auto& [k, v] : spec.env)
        if (fs::is_path_var(k)) return std::string_view(v);
    if (!spec.inherit_env) return std::nullopt;
    return getenv_view("PATH");
}

Result<std::filesystem::path> resolve_program(const ProcSpec& spec) {
    if (spec.program.empty()) return fail(Errc::invalid_argument, "empty program");
    if (auto found = fs::which_in(spec.program, child_path(spec), getenv_view("PATHEXT"))) return *found;
    return fail(Errc::not_found, spec.program.string() + ": program not found");
}

// Poll interval for timed waits: 1, 2, 4, 8, then 16 ms.
std::chrono::milliseconds backoff(int round) { return std::chrono::milliseconds(std::min(1 << std::min(round, 4), 16)); }

} // namespace

#ifndef _WIN32

namespace {

extern "C" char** environ;

std::vector<char*> c_strings(std::vector<std::string>& items) {
    std::vector<char*> out;
    for (auto& s : items) out.push_back(s.data());
    out.push_back(nullptr);
    return out;
}

Exit decode(int status) {
    if (WIFEXITED(status)) return Exit{WEXITSTATUS(status), 0};
    if (WIFSIGNALED(status)) return Exit{std::nullopt, WTERMSIG(status)};
    return Exit{std::nullopt, 0};
}

bool make_pipe(int (&fds)[2]) {
    if (::pipe(fds) != 0) return false;
    for (int fd : fds) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    return true;
}

void close_fd(std::intptr_t& fd) noexcept {
    if (fd >= 0) ::close(static_cast<int>(std::exchange(fd, -1)));
}

} // namespace

std::string Exit::to_string() const {
    if (code) return "exit status: " + std::to_string(*code);
    if (signal == 0) return "exit status: unknown";
    std::string out = "signal: " + std::to_string(signal);
#ifdef __GLIBC__
    if (const char* name = sigabbrev_np(signal)) out += std::string(" (SIG") + name + ")";
#endif
    return out;
}

Result<Process> Process::spawn(const ProcSpec& spec) {
    auto program = resolve_program(spec);
    if (!program) return std::unexpected(std::move(program.error()));

    int pipes[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
    auto close_pipes = [&] {
        for (auto& p : pipes)
            for (int& fd : p)
                if (fd >= 0) ::close(std::exchange(fd, -1));
    };
    const Stdio modes[3] = {spec.in, spec.out, spec.err};
    for (int i = 0; i < 3; ++i)
        if (modes[i] == Stdio::pipe && !make_pipe(pipes[i])) {
            const int e = errno;
            close_pipes();
            return std::unexpected(os_error(e, "pipe"));
        }

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    for (int i = 0; i < 3; ++i) {
        const int child_end = i == 0 ? pipes[i][0] : pipes[i][1];
        if (modes[i] == Stdio::pipe) posix_spawn_file_actions_adddup2(&actions, child_end, i);
        else if (modes[i] == Stdio::null) posix_spawn_file_actions_addopen(&actions, i, "/dev/null", i == 0 ? O_RDONLY : O_WRONLY, 0);
    }
    if (spec.cwd) posix_spawn_file_actions_addchdir_np(&actions, spec.cwd->c_str());

    // Own process group (for kill_tree), default signal dispositions, empty mask.
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    posix_spawnattr_setpgroup(&attr, 0);
    sigset_t none, defaults;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    sigemptyset(&defaults);
    for (int sig : {SIGPIPE, SIGINT, SIGTERM, SIGHUP, SIGCHLD}) sigaddset(&defaults, sig);
    posix_spawnattr_setsigdefault(&attr, &defaults);

    std::vector<std::string> args;
    args.push_back(program->string());
    args.insert(args.end(), spec.args.begin(), spec.args.end());
    auto argv = c_strings(args);
    std::vector<std::string> env;
    for (auto e = spec.inherit_env ? environ : nullptr; e && *e; ++e) {
        const std::string_view entry(*e), key = entry.substr(0, entry.find('='));
        if (std::ranges::none_of(spec.env, [&](const auto& kv) { return kv.first == key; }) &&
            std::ranges::find(spec.env_remove, key) == spec.env_remove.end())
            env.emplace_back(entry);
    }
    for (const auto& [key, value] : spec.env) env.push_back(key + "=" + value);
    auto envp = c_strings(env);

    // Children forked by other threads inherit writable fds, so a fresh binary can be ETXTBSY: retry.
    pid_t pid = -1;
    int rc = 0;
    auto delay = std::chrono::milliseconds(2);
    for (int attempt = 1;; ++attempt, delay = std::min(delay * 2, std::chrono::milliseconds(50))) {
        rc = ::posix_spawn(&pid, program->c_str(), &actions, &attr, argv.data(), envp.data());
        if (rc != ETXTBSY || attempt == 12) break;
        std::this_thread::sleep_for(delay);
    }
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);

    // Close the child's ends; keep ours.
    for (int i = 0; i < 3; ++i) {
        int& child_end = i == 0 ? pipes[i][0] : pipes[i][1];
        if (child_end >= 0) ::close(std::exchange(child_end, -1));
    }
    if (rc != 0) {
        close_pipes();
        return std::unexpected(os_error(rc, program->string()));
    }
    Process p;
    p.pid_ = pid;
    p.in_ = std::exchange(pipes[0][1], -1);
    p.out_ = std::exchange(pipes[1][0], -1);
    p.err_ = std::exchange(pipes[2][0], -1);
    return p;
}

Result<std::size_t> Process::write(std::string_view bytes) {
    if (in_ < 0) return fail(Errc::closed, "stdin is not piped");
    // A child that exits early must not kill us with SIGPIPE: block it, write, drop a pending one.
    sigset_t pipe_set, old;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
    const std::size_t total = bytes.size();
    int err = 0;
    while (!bytes.empty()) {
        const auto n = ::write(static_cast<int>(in_), bytes.data(), bytes.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            err = errno;
            break;
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    if (err == EPIPE) {
        timespec zero{};
        sigtimedwait(&pipe_set, nullptr, &zero);
    }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    if (err == EPIPE) return fail(Errc::closed, "child closed stdin");
    if (err != 0) return std::unexpected(os_error(err, "writing to child"));
    return total;
}

void Process::close_in() noexcept { close_fd(in_); }

namespace {
Result<std::size_t> read_fd(std::intptr_t fd, std::span<char> buf) {
    if (fd < 0) return fail(Errc::closed, "stream is not piped");
    for (;;) {
        const auto n = ::read(static_cast<int>(fd), buf.data(), buf.size());
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno != EINTR) return std::unexpected(os_error(errno, "reading from child"));
    }
}
} // namespace

Result<std::size_t> Process::read_out(std::span<char> buf) { return read_fd(out_, buf); }
Result<std::size_t> Process::read_err(std::span<char> buf) { return read_fd(err_, buf); }

std::optional<Exit> Process::try_wait() {
    if (exited_ || pid_ <= 0) return exited_;
    int status = 0;
    pid_t r;
    while ((r = ::waitpid(static_cast<pid_t>(pid_), &status, WNOHANG)) < 0 && errno == EINTR) {}
    if (r == pid_) exited_ = decode(status);
    return exited_;
}

Result<Exit> Process::wait(std::optional<std::chrono::milliseconds> timeout) {
    if (exited_) return *exited_;
    if (pid_ <= 0) return fail(Errc::closed, "no child");
    if (!timeout) {
        int status = 0;
        while (::waitpid(static_cast<pid_t>(pid_), &status, 0) < 0)
            if (errno != EINTR) return std::unexpected(os_error(errno, "waitpid"));
        exited_ = decode(status);
        return *exited_;
    }
    const auto deadline = std::chrono::steady_clock::now() + *timeout;
    for (int round = 0;; ++round) {
        if (auto e = try_wait()) return *e;
        if (std::chrono::steady_clock::now() >= deadline) return fail(Errc::timeout, "child still running");
        std::this_thread::sleep_for(backoff(round));
    }
}

void Process::terminate() noexcept {
    if (pid_ > 0 && !exited_) ::kill(-static_cast<pid_t>(pid_), SIGTERM);
}

void Process::kill_tree() noexcept {
    if (pid_ <= 0 || exited_) return;
    ::kill(-static_cast<pid_t>(pid_), SIGKILL);
    ::kill(static_cast<pid_t>(pid_), SIGKILL);
}

void Process::reset() noexcept {
    close_fd(in_);
    close_fd(out_);
    close_fd(err_);
    if (pid_ > 0 && !exited_) {
        kill_tree();
        while (::waitpid(static_cast<pid_t>(pid_), nullptr, 0) < 0 && errno == EINTR) {}
    }
    pid_ = -1;
    exited_.reset();
}

#else // _WIN32

namespace {

HANDLE h(std::intptr_t v) noexcept { return reinterpret_cast<HANDLE>(v); }
std::intptr_t iv(HANDLE v) noexcept { return reinterpret_cast<std::intptr_t>(v); }
bool valid(std::intptr_t v) noexcept { return v != -1 && v != 0; }
void close_handle(std::intptr_t& v) noexcept {
    if (valid(v)) CloseHandle(h(v));
    v = -1;
}

Error win_error(const std::string& what, DWORD code = GetLastError()) {
    const Errc c = code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? Errc::not_found
                   : code == ERROR_ACCESS_DENIED                               ? Errc::permission_denied
                                                                               : Errc::io;
    return Error(c, what + ": os error " + std::to_string(code));
}

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

// One argument quoted for CommandLineToArgvW / the MSVC runtime.
void append_quoted(std::wstring& cmd, const std::wstring& arg) {
    if (!cmd.empty()) cmd += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        cmd += arg;
        return;
    }
    cmd += L'"';
    for (auto it = arg.begin();; ++it) {
        std::size_t slashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++slashes;
        }
        if (it == arg.end()) {
            cmd.append(slashes * 2, L'\\');
            break;
        }
        if (*it == L'"') cmd.append(slashes * 2 + 1, L'\\');
        else cmd.append(slashes, L'\\');
        cmd += *it;
    }
    cmd += L'"';
}

bool same_key(std::wstring_view a, std::wstring_view b) {
    return a.size() == b.size() && CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                                        static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// A sorted, double-NUL-terminated UTF-16 environment block.
std::wstring env_block(const ProcSpec& spec) {
    std::vector<std::wstring> entries;
    std::vector<std::wstring> drop;
    for (const auto& [k, v] : spec.env) drop.push_back(widen(k));
    for (const auto& k : spec.env_remove) drop.push_back(widen(k));
    if (spec.inherit_env) {
        if (wchar_t* block = GetEnvironmentStringsW()) {
            for (const wchar_t* p = block; *p; p += wcslen(p) + 1) {
                std::wstring_view entry(p);
                const auto eq = entry.find(L'=', 1); // "=C:=C:\..." entries start with '='
                const auto key = entry.substr(0, eq);
                if (std::ranges::none_of(drop, [&](const auto& d) { return same_key(d, key); })) entries.emplace_back(entry);
            }
            FreeEnvironmentStringsW(block);
        }
    }
    for (const auto& [k, v] : spec.env) entries.push_back(widen(k) + L"=" + widen(v));
    std::ranges::sort(entries, [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) ==
               CSTR_LESS_THAN;
    });
    std::wstring out;
    for (const auto& e : entries) {
        out += e;
        out += L'\0';
    }
    out += L'\0';
    return out;
}

} // namespace

std::string Exit::to_string() const { return code ? "exit status: " + std::to_string(*code) : "exit status: unknown"; }

Result<Process> Process::spawn(const ProcSpec& spec) {
    auto program = resolve_program(spec);
    if (!program) return std::unexpected(std::move(program.error()));

    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE ours[3] = {nullptr, nullptr, nullptr};
    HANDLE theirs[3] = {nullptr, nullptr, nullptr};
    bool owned[3] = {false, false, false};
    auto cleanup = [&] {
        for (int i = 0; i < 3; ++i) {
            if (ours[i]) CloseHandle(ours[i]);
            if (owned[i] && theirs[i]) CloseHandle(theirs[i]);
        }
    };
    const Stdio modes[3] = {spec.in, spec.out, spec.err};
    const DWORD std_ids[3] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    for (int i = 0; i < 3; ++i) {
        switch (modes[i]) {
        case Stdio::pipe: {
            HANDLE r = nullptr, w = nullptr;
            if (!CreatePipe(&r, &w, &sa, 0)) {
                cleanup();
                return std::unexpected(win_error("CreatePipe"));
            }
            ours[i] = i == 0 ? w : r;
            theirs[i] = i == 0 ? r : w;
            owned[i] = true;
            SetHandleInformation(ours[i], HANDLE_FLAG_INHERIT, 0);
            break;
        }
        case Stdio::null:
            theirs[i] = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                    OPEN_EXISTING, 0, nullptr);
            owned[i] = true;
            break;
        case Stdio::inherit: theirs[i] = GetStdHandle(std_ids[i]); break;
        }
    }

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = theirs[0];
    si.hStdOutput = theirs[1];
    si.hStdError = theirs[2];

    std::wstring cmd;
    append_quoted(cmd, program->wstring());
    for (const auto& a : spec.args) append_quoted(cmd, widen(a));
    std::wstring env = env_block(spec);

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        cleanup();
        return std::unexpected(win_error("CreateJobObject"));
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(program->c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | CREATE_NO_WINDOW, env.data(),
                                   spec.cwd ? spec.cwd->c_str() : nullptr, &si, &pi);
    const DWORD spawn_err = GetLastError();
    for (int i = 0; i < 3; ++i)
        if (owned[i] && theirs[i]) CloseHandle(std::exchange(theirs[i], nullptr));
    if (!ok) {
        cleanup();
        CloseHandle(job);
        return std::unexpected(win_error(program->string(), spawn_err));
    }
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    Process p;
    p.pid_ = pi.dwProcessId;
    p.process_ = iv(pi.hProcess);
    p.job_ = iv(job);
    p.in_ = ours[0] ? iv(ours[0]) : -1;
    p.out_ = ours[1] ? iv(ours[1]) : -1;
    p.err_ = ours[2] ? iv(ours[2]) : -1;
    return p;
}

Result<std::size_t> Process::write(std::string_view bytes) {
    if (!valid(in_)) return fail(Errc::closed, "stdin is not piped");
    const std::size_t total = bytes.size();
    while (!bytes.empty()) {
        DWORD n = 0;
        if (!WriteFile(h(in_), bytes.data(), static_cast<DWORD>(std::min<std::size_t>(bytes.size(), 1u << 30)), &n, nullptr)) {
            const DWORD e = GetLastError();
            if (e == ERROR_BROKEN_PIPE || e == ERROR_NO_DATA) return fail(Errc::closed, "child closed stdin");
            return std::unexpected(win_error("writing to child", e));
        }
        bytes.remove_prefix(n);
    }
    return total;
}

void Process::close_in() noexcept { close_handle(in_); }

namespace {
Result<std::size_t> read_handle(std::intptr_t v, std::span<char> buf) {
    if (!valid(v)) return fail(Errc::closed, "stream is not piped");
    DWORD n = 0;
    if (!ReadFile(h(v), buf.data(), static_cast<DWORD>(std::min<std::size_t>(buf.size(), 1u << 30)), &n, nullptr)) {
        const DWORD e = GetLastError();
        if (e == ERROR_BROKEN_PIPE) return 0;
        return std::unexpected(win_error("reading from child", e));
    }
    return static_cast<std::size_t>(n);
}
} // namespace

Result<std::size_t> Process::read_out(std::span<char> buf) { return read_handle(out_, buf); }
Result<std::size_t> Process::read_err(std::span<char> buf) { return read_handle(err_, buf); }

std::optional<Exit> Process::try_wait() {
    if (exited_ || !valid(process_)) return exited_;
    if (WaitForSingleObject(h(process_), 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(h(process_), &code);
        exited_ = Exit{static_cast<int>(code), 0};
    }
    return exited_;
}

Result<Exit> Process::wait(std::optional<std::chrono::milliseconds> timeout) {
    if (exited_) return *exited_;
    if (!valid(process_)) return fail(Errc::closed, "no child");
    const DWORD ms = timeout ? static_cast<DWORD>(std::min<long long>(timeout->count(), INFINITE - 1)) : INFINITE;
    const DWORD r = WaitForSingleObject(h(process_), ms);
    if (r == WAIT_TIMEOUT) return fail(Errc::timeout, "child still running");
    if (r != WAIT_OBJECT_0) return std::unexpected(win_error("WaitForSingleObject"));
    DWORD code = 0;
    GetExitCodeProcess(h(process_), &code);
    exited_ = Exit{static_cast<int>(code), 0};
    return *exited_;
}

void Process::terminate() noexcept { kill_tree(); }

void Process::kill_tree() noexcept {
    if (!exited_ && valid(job_)) TerminateJobObject(h(job_), 1);
}

void Process::reset() noexcept {
    close_handle(in_);
    close_handle(out_);
    close_handle(err_);
    if (valid(process_) && !exited_) {
        kill_tree();
        WaitForSingleObject(h(process_), INFINITE);
    }
    close_handle(process_);
    close_handle(job_);
    pid_ = -1;
    exited_.reset();
}

#endif

Process::Process(Process&& other) noexcept
    : pid_(std::exchange(other.pid_, -1)),
      in_(std::exchange(other.in_, -1)),
      out_(std::exchange(other.out_, -1)),
      err_(std::exchange(other.err_, -1)),
#ifdef _WIN32
      process_(std::exchange(other.process_, -1)),
      job_(std::exchange(other.job_, -1)),
#endif
      exited_(std::exchange(other.exited_, std::nullopt)) {
}

Process& Process::operator=(Process&& other) noexcept {
    if (this != &other) {
        reset();
        pid_ = std::exchange(other.pid_, -1);
        in_ = std::exchange(other.in_, -1);
        out_ = std::exchange(other.out_, -1);
        err_ = std::exchange(other.err_, -1);
#ifdef _WIN32
        process_ = std::exchange(other.process_, -1);
        job_ = std::exchange(other.job_, -1);
#endif
        exited_ = std::exchange(other.exited_, std::nullopt);
    }
    return *this;
}

Process::~Process() { reset(); }

Result<ProcOutput> run(ProcSpec spec, std::string_view input, std::optional<std::chrono::milliseconds> timeout) {
    spec.in = input.empty() ? Stdio::null : Stdio::pipe;
    spec.out = Stdio::pipe;
    spec.err = Stdio::pipe;
    auto p = Process::spawn(spec);
    if (!p) return std::unexpected(std::move(p.error()));

    ProcOutput result;
    auto drain = [&p](auto read, std::string& sink) {
        char buf[65536];
        for (;;) {
            auto n = (*p.*read)(std::span<char>(buf));
            if (!n || *n == 0) return;
            sink.append(buf, *n);
        }
    };
    std::thread writer;
    if (!input.empty())
        writer = std::thread([&] {
            (void)p->write(input); // a child that ignores stdin closes it early; not an error here
            p->close_in();
        });
    std::thread err_reader([&] { drain(&Process::read_err, result.err); });
    std::thread out_reader([&] { drain(&Process::read_out, result.out); });

    auto status = p->wait(timeout);
    if (!status) {
        p->kill_tree();
        (void)p->wait();
    }
    out_reader.join();
    err_reader.join();
    if (writer.joinable()) writer.join();
    if (!status) {
        if (status.error().code == Errc::timeout)
            return fail(Errc::timeout, spec.program.string() + " timed out");
        return std::unexpected(std::move(status.error()));
    }
    result.status = *status;
    return result;
}

} // namespace loa::runtime
