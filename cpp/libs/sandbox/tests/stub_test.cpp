// The stub protocol against the real stub, and every provider row running `echo`.

#include <cstdlib>

#include "fixture.hpp"

TEST_CASE("stub exec table") {
    Stub stub;
    write_file(stub.dir.path() / "sub/f", "x");
    struct Case {
        const char* name;
        sb::ExecRequest exec;
        std::string out, err;
        sb::ExitStatus status;
    };
    auto with_stdin = sb::ExecRequest::shell("cat");
    with_stdin.stdin_data = "fed";
    auto in_sub = sb::ExecRequest::shell("ls");
    in_sub.cwd = "sub";
    auto with_env = sb::ExecRequest::shell("printf %s \"$V\"");
    with_env.env = {{"V", "set"}};
    auto slow = sb::ExecRequest::shell("sleep 5");
    slow.timeout_ms = 100;
    const Case cases[] = {
        {"echo", sb::ExecRequest::shell("echo hi"), "hi\n", "", {0, {}, false}},
        {"args, stderr, exit code", sb::ExecRequest::shell("printf \"$1\"; printf err >&2; exit 7", {"out"}), "out", "err", {7, {}, false}},
        {"stdin", with_stdin, "fed", "", {0, {}, false}},
        {"cwd", in_sub, "f\n", "", {0, {}, false}},
        {"env", with_env, "set", "", {0, {}, false}},
        {"signal", sb::ExecRequest::shell("kill -9 $$"), "", "", {{}, 9, false}},
        {"timeout kills the tree", slow, "", "", {{}, 9, true}},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto out = stub.client->exec(c.exec);
            REQUIRE(out);
            CHECK(*out == sb::ExecOutput{c.out, c.err, c.status});
        }
    }
    SUBCASE("run fails with stderr") {
        auto out = stub.client->run(sb::ExecRequest::shell("echo nope >&2; exit 3"));
        REQUIRE_FALSE(out);
        CHECK(out.error().msg.find("nope") != std::string::npos);
    }
    SUBCASE("spawn failure is an error answer") {
        CHECK_FALSE(stub.client->exec(sb::ExecRequest{{"/no/such/program"}}));
    }
    SUBCASE("concurrent requests") {
        std::vector<std::jthread> threads;
        for (int i = 0; i < 8; ++i)
            threads.emplace_back([&, i] {
                auto out = stub.client->exec(sb::ExecRequest::shell("echo $1", {std::to_string(i)}));
                CHECK((out && out->out == std::to_string(i) + "\n"));
            });
    }
    SUBCASE("shutdown disconnects") {
        REQUIRE(stub.client->shutdown());
        CHECK_FALSE(stub.client->exec(sb::ExecRequest::shell("true")));
    }
}

TEST_CASE("provider table") {
    auto dir = std::move(*loa::runtime::TempDir::create());
    for (const auto& p : sb::providers()) {
        SUBCASE(std::string(sb::to_string(p.kind)).c_str()) {
            CHECK(sb::parse_kind(sb::to_string(p.kind)) == p.kind);
            const auto status = p.check(machine(), {}, true);
            CHECK(status.kind == p.kind);
            CHECK_FALSE(status.detail.empty());
            if (status.availability != sb::Availability::ready || p.kind == sb::Kind::ssh || p.kind == sb::Kind::peer ||
                (p.kind == sb::Kind::docker && !std::getenv("LOA_TEST_DOCKER"))) {
                MESSAGE("skipped: " << status.detail);
                continue;
            }
            auto sandbox = p.start(machine(), {}, sb::Spec{"loa-test-" + std::to_string(::getpid()), dir.path(), {}, {}});
            REQUIRE(sandbox);
            auto client = sb::Client::connect((*sandbox)->channel);
            REQUIRE(client);
            auto out = (*client)->run(sb::ExecRequest::shell("echo hi"));
            CHECK((out && *out == "hi\n"));
            CHECK((*sandbox)->stop());
        }
    }
    CHECK_FALSE(sb::parse_kind("nope"));
    CHECK(sb::find_provider(sb::Kind::peer)->check(machine(), {}, false).availability == sb::Availability::unavailable);
    sb::Machine with_peer = machine();
    with_peer.peers = sb::PeerLink{[] { return std::vector<std::string>{}; }, [](std::string_view) { return std::nullopt; }, {}};
    CHECK(sb::find_provider(sb::Kind::peer)->check(with_peer, {}, false).availability == sb::Availability::not_configured);
}

TEST_CASE("peer: serve_stub over a pipe pair") {
    // The serving side reads what the client writes and vice versa, through two OS pipes.
    int up[2], down[2];
    REQUIRE(::pipe(up) == 0);
    REQUIRE(::pipe(down) == 0);
    const auto fd_channel = [](int in, int out) {
        return sb::Channel{[in](std::span<char> b) -> loa::Result<std::size_t> { return static_cast<std::size_t>(std::max<ssize_t>(0, ::read(in, b.data(), b.size()))); },
                           [out](std::string_view s) -> loa::Result<> {
                               return ::write(out, s.data(), s.size()) == static_cast<ssize_t>(s.size()) ? loa::Result<>{} : loa::fail(loa::Errc::io, "write");
                           },
                           [out] { ::close(out); }};
    };
    std::jthread server([&] { CHECK(sb::serve_stub(fd_channel(up[0], down[1]), LOA_SANDBOX_STUB_PATH)); });
    {
        auto client = sb::Client::connect(fd_channel(down[0], up[1]));
        REQUIRE(client);
        auto out = (*client)->run(sb::ExecRequest::shell("pwd"));
        CHECK((out && out->find("tmp") != std::string::npos));
        CHECK((*client)->shutdown());
        ::close(up[1]);
    }
    server.join();
    ::close(up[0]);
    ::close(down[0]);
}
