#pragma once
// Runs the Rust helper (`cpp/tests/interop/rust`, path in `LOA_INTEROP_RUST`):
// one-shot commands, and a `peer` process driven by stdin lines.

#include <doctest/doctest.h>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <string>
#include <vector>

#include "loa/runtime/json.hpp"

namespace interop {

namespace json = loa::runtime::json;

inline std::string rust_binary() {
    const char* path = std::getenv("LOA_INTEROP_RUST");
    REQUIRE_MESSAGE(path != nullptr, "set LOA_INTEROP_RUST to the loa-interop binary (cpp/tests/interop/run.sh does)");
    return path;
}

// A child process with piped stdin and stdout; stderr is inherited.
class Process {
  public:
    explicit Process(std::vector<std::string> args) {
        args.insert(args.begin(), rust_binary());
        int in[2], out[2];
        REQUIRE(pipe2(in, O_CLOEXEC) == 0);
        REQUIRE(pipe2(out, O_CLOEXEC) == 0);
        pid_ = fork();
        REQUIRE(pid_ >= 0);
        if (pid_ == 0) {
            dup2(in[0], 0);
            dup2(out[1], 1);
            std::vector<char*> argv;
            for (auto& a : args) argv.push_back(a.data());
            argv.push_back(nullptr);
            execv(argv[0], argv.data());
            _exit(127);
        }
        close(in[0]);
        close(out[1]);
        stdin_ = in[1];
        stdout_ = out[0];
    }
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process() { finish(); }

    void write_line(const std::string& line) {
        std::string data = line + "\n";
        for (std::size_t done = 0; done < data.size();) {
            auto n = ::write(stdin_, data.data() + done, data.size() - done);
            REQUIRE(n > 0);
            done += static_cast<std::size_t>(n);
        }
    }

    // The next stdout line; fails after `timeout`.
    std::string read_line(std::chrono::milliseconds timeout = std::chrono::seconds(60)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            if (auto nl = buffer_.find('\n'); nl != std::string::npos) {
                std::string line = buffer_.substr(0, nl);
                buffer_.erase(0, nl + 1);
                return line;
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
            REQUIRE_MESSAGE(left.count() > 0, "timed out reading from the Rust process");
            pollfd p{stdout_, POLLIN, 0};
            if (poll(&p, 1, static_cast<int>(left.count())) <= 0) continue;
            char chunk[65536];
            auto n = ::read(stdout_, chunk, sizeof chunk);
            REQUIRE_MESSAGE(n > 0, "the Rust process closed its stdout; partial: " << buffer_);
            buffer_.append(chunk, static_cast<std::size_t>(n));
        }
    }

    // Everything until EOF, then the exit status.
    int wait_all(std::string& out) {
        if (stdin_ >= 0) close(std::exchange(stdin_, -1));
        out = std::move(buffer_);
        char chunk[65536];
        for (ssize_t n; (n = ::read(stdout_, chunk, sizeof chunk)) > 0;) out.append(chunk, static_cast<std::size_t>(n));
        return finish();
    }

    int finish() {
        if (stdin_ >= 0) close(std::exchange(stdin_, -1));
        if (pid_ <= 0) return status_;
        // Give a peer a moment to stop its node on EOF, then kill it.
        for (int i = 0; i < 100; ++i) {
            int status = 0;
            if (waitpid(pid_, &status, WNOHANG) == pid_) {
                pid_ = -1;
                status_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
                break;
            }
            usleep(50'000);
        }
        if (pid_ > 0) {
            kill(pid_, SIGKILL);
            waitpid(pid_, nullptr, 0);
            pid_ = -1;
            status_ = 137;
        }
        if (stdout_ >= 0) close(std::exchange(stdout_, -1));
        return status_;
    }

  private:
    pid_t pid_ = -1;
    int stdin_ = -1;
    int stdout_ = -1;
    int status_ = -1;
    std::string buffer_;
};

// Runs a one-shot command; fails unless it exits 0. Returns its stdout.
inline std::string run(std::vector<std::string> args) {
    std::string joined;
    for (auto& a : args) joined += a + " ";
    Process p(std::move(args));
    std::string out;
    const int status = p.wait_all(out);
    REQUIRE_MESSAGE(status == 0, "loa-interop " << joined << "exited " << status);
    return out;
}

inline json::Value run_json(std::vector<std::string> args) {
    auto out = run(std::move(args));
    auto value = json::parse(out);
    REQUIRE_MESSAGE(value.has_value(), "not JSON: " << out);
    return *value;
}

// A Rust `loa_p2p::Node` (`loa-interop peer`).
class RustPeer {
  public:
    explicit RustPeer(std::vector<std::string> flags = {}) : process_([&] {
          flags.insert(flags.begin(), "peer");
          return flags;
      }()) {
        info_ = call("info");
    }

    // Sends one command; returns the JSON of its `OK` reply, fails on `ERR`.
    json::Value call(const std::string& command) {
        auto reply = try_call(command);
        REQUIRE_MESSAGE(reply.has_value(), "Rust peer refused `" << command.substr(0, 200) << "`: " << reply.error());
        return *reply;
    }

    std::expected<json::Value, std::string> try_call(const std::string& command) {
        process_.write_line(command);
        auto line = process_.read_line();
        if (line.starts_with("ERR ")) return std::unexpected(line.substr(4));
        REQUIRE_MESSAGE(line.starts_with("OK "), "unexpected reply: " << line);
        auto value = json::parse(std::string_view(line).substr(3));
        REQUIRE(value.has_value());
        return *value;
    }

    [[nodiscard]] std::string key() const { return str(info_, "key"); }
    [[nodiscard]] std::string udp() const { return *info_.find("udp")->as_array()->at(0).as_string(); }
    [[nodiscard]] std::string tcp() const { return str(info_, "tcp"); }
    [[nodiscard]] std::string share() const { return str(info_, "share"); }

    static std::string str(const json::Value& v, std::string_view key) {
        const auto* field = v.find(key);
        REQUIRE_MESSAGE((field && field->as_string()), "no string " << key << " in " << json::dump(v));
        return *field->as_string();
    }

  private:
    Process process_;
    json::Value info_;
};

} // namespace interop
