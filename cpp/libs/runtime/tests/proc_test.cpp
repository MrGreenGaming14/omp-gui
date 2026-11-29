#include <doctest/doctest.h>

#include "loa/runtime/fs.hpp"
#include "loa/runtime/proc.hpp"

using namespace loa::runtime;
using namespace std::chrono_literals;

TEST_CASE("run") {
#ifdef _WIN32
    MESSAGE("POSIX shell cases");
#else
    auto dir = TempDir::create();
    REQUIRE(dir);
    REQUIRE(fs::write_executable(dir->path() / "hello", "#!/bin/sh\necho from-path\n"));
    struct Case {
        const char* name;
        ProcSpec spec;
        std::string input;
        std::optional<int> code;
        int signal;
        std::string out, err;
    };
    const Case cases[] = {
        {"exit code", {.program = "sh", .args = {"-c", "exit 3"}}, "", 3, 0, "", ""},
        {"stdout and stderr", {.program = "sh", .args = {"-c", "echo out; echo err >&2"}}, "", 0, 0, "out\n", "err\n"},
        {"signal", {.program = "sh", .args = {"-c", "kill -9 $$"}}, "", std::nullopt, 9, "", ""},
        {"env override", {.program = "sh", .args = {"-c", "printf %s \"$X\""}, .env = {{"X", "1"}}}, "", 0, 0, "1", ""},
        {"env remove", {.program = "sh", .args = {"-c", "printf %s \"${HOME-unset}\""}, .env_remove = {"HOME"}}, "", 0, 0, "unset", ""},
        {"no inherit", {.program = "/bin/sh", .args = {"-c", "printf %s \"${HOME-unset}\""}, .inherit_env = false}, "", 0, 0, "unset", ""},
        {"PATH override", {.program = "hello", .env = {{"PATH", dir->path().string()}}}, "", 0, 0, "from-path\n", ""},
        {"cwd", {.program = "pwd", .cwd = dir->path()}, "", 0, 0, fs::canonicalize(dir->path())->string() + "\n", ""},
        {"stdin feed", {.program = "cat"}, "fed", 0, 0, "fed", ""},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto r = run(c.spec, c.input);
            REQUIRE(r);
            CHECK(r->status.code == c.code);
            CHECK(r->status.signal == c.signal);
            CHECK(r->out == c.out);
            CHECK(r->err == c.err);
        }
    }
    SUBCASE("missing program") {
        auto r = run({.program = "loa-no-such-program"});
        REQUIRE_FALSE(r);
        CHECK(r.error().code == loa::Errc::not_found);
    }
    SUBCASE("timeout kills the tree") {
        const auto start = std::chrono::steady_clock::now();
        auto r = run({.program = "sh", .args = {"-c", "sleep 30 & sleep 30"}}, {}, 100ms);
        REQUIRE_FALSE(r);
        CHECK(r.error().code == loa::Errc::timeout);
        CHECK(std::chrono::steady_clock::now() - start < 10s);
    }
#endif
}

TEST_CASE("Process") {
#ifndef _WIN32
    auto p = Process::spawn({.program = "cat", .in = Stdio::pipe});
    REQUIRE(p);
    REQUIRE(p->write("ping"));
    p->close_in();
    char buf[16];
    auto n = p->read_out(buf);
    REQUIRE(n);
    CHECK(std::string_view(buf, *n) == "ping");
    auto exit = p->wait(5s);
    REQUIRE(exit);
    CHECK(exit->ok());

    auto sleeper = Process::spawn({.program = "sleep", .args = {"30"}});
    REQUIRE(sleeper);
    CHECK(sleeper->wait(20ms).error().code == loa::Errc::timeout);
    CHECK_FALSE(sleeper->try_wait());
    sleeper->kill_tree();
    auto killed = sleeper->wait(5s);
    REQUIRE(killed);
    CHECK(killed->to_string() == "signal: 9 (SIGKILL)");
#endif
}
