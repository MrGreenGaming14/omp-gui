// Ports of the `crates/loa-harness/tests/claude_driver.rs` tests that run the adapter
// against `fixtures/claude/fake-cli.sh` and check what the CLI process receives.

#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <sstream>

#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include "../kit/support.hpp"
#include "loa/core/sink.hpp"
#include "loa/harness/claude/driver.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/tempfile.hpp"

using namespace loa::harness::claude;
using loa::contracts::SessionState;
using loa::core::Dom;
using loa::core::ElementKind;
using loa::core::MemorySink;
using loa::harness::test::block_on;
using loa::harness::test::read_file;

namespace {

struct NoTools final : loa::contracts::HostTools {
    loa::contracts::Awaitable<std::expected<std::string, std::string>> call(std::string, std::string, std::string) const override {
        co_return std::string("3 hits in auth.rs");
    }
};

struct Files {
    loa::runtime::TempDir dir = loa::runtime::TempDir::create().value();

    Files() {
        REQUIRE(loa::runtime::exec::write_executable(dir.path() / "claude", read_file(loa::harness::test::fixture("claude/fake-cli.sh"))));
    }
    std::vector<std::string> args() const {
        std::vector<std::string> out;
        std::istringstream in(read_file(dir.path() / "args"));
        for (std::string line; std::getline(in, line);) out.push_back(line);
        return out;
    }
    bool has_arg(std::string_view arg) const {
        const auto a = args();
        return std::find(a.begin(), a.end(), arg) != a.end();
    }
    loa::contracts::SessionConfig config(bool tools = false) const {
        loa::contracts::SessionConfig c;
        c.session_id = "app-1";
        c.node = "node-1";
        c.cwd = dir.path();
        c.model = "fake-model";
        c.executable = dir.path() / "claude";
        c.env["ARGS_FILE"] = (dir.path() / "args").string();
        c.env["LOG_FILE"] = (dir.path() / "stdin").string();
        if (tools) {
            c.host_tools.push_back({"project_search", "Search project sessions", R"({"type":"object"})"});
            c.host_tool_handler = std::make_shared<NoTools>();
        }
        return c;
    }
};

std::optional<std::string> status_of(const Dom& dom, ElementKind kind) {
    for (const auto& node : dom.iter())
        if (node.kind == kind) return node.str_attr(loa::core::attr::STATUS).transform([](auto s) { return std::string(s); });
    return std::nullopt;
}

loa::contracts::Awaitable<bool> until_waiting(std::shared_ptr<MemorySink> sink) {
    asio::steady_timer timer(co_await asio::this_coro::executor);
    for (int i = 0; i < 1000; ++i) {
        if (sink->with_dom([](const Dom& d) { return status_of(d, ElementKind::Decision); }) == "waiting") co_return true;
        timer.expires_after(std::chrono::milliseconds(10));
        co_await timer.async_wait(asio::use_awaitable);
    }
    co_return false;
}

} // namespace

TEST_CASE("claude: a crashing CLI fails the turn and closes the session") {
    Files files;
    auto sink = std::make_shared<MemorySink>();
    loa::runtime::Executor executor(2);
    ClaudeAdapter adapter;
    auto session = block_on(executor, adapter.start(files.config(), sink));
    REQUIRE(session);
    REQUIRE(block_on(executor, (*session)->send({"die now", {}, "alice"})));
    REQUIRE(block_on(executor, (*session)->wait_idle()));
    CHECK((*session)->state() == SessionState::Closed);
    CHECK(sink->with_dom([](const Dom& d) { return status_of(d, ElementKind::Turn); }) == "error");
    auto again = block_on(executor, (*session)->send({"again", {}, "alice"}));
    REQUIRE_FALSE(again);
    CHECK(again.error().get<loa::contracts::AdapterError::Closed>());
}

TEST_CASE("claude: resume and fork pass the native session to the CLI") {
    Files files;
    auto sink = std::make_shared<MemorySink>();
    loa::runtime::Executor executor(2);
    ClaudeAdapter adapter;
    auto session = block_on(executor, adapter.start(files.config(true), sink));
    REQUIRE(session);
    REQUIRE(block_on(executor, (*session)->send({"use the tool", {}, "alice"})));
    REQUIRE(block_on(executor, until_waiting(sink)));
    // The process goes away while the decision waits.
    REQUIRE(block_on(executor, (*session)->shutdown()));
    const Dom dom = sink->dom();

    auto resumed_sink = std::make_shared<MemorySink>(dom);
    auto resumed = block_on(executor, adapter.resume(files.config(), dom, resumed_sink));
    REQUIRE(resumed);
    CHECK(files.has_arg("--resume=cc-fake"));
    CHECK_FALSE(files.has_arg("--fork-session"));
    // The turn the old process left open can't finish any more.
    CHECK(resumed_sink->with_dom([](const Dom& d) { return status_of(d, ElementKind::Turn); }) == "cancelled");
    CHECK(resumed_sink->with_dom([](const Dom& d) { return status_of(d, ElementKind::Decision); }) == "cancelled");
    CHECK((*resumed)->state() == SessionState::Idle);
    REQUIRE(block_on(executor, (*resumed)->shutdown()));

    auto forked = block_on(executor, adapter.fork(files.config(), dom, std::make_shared<MemorySink>(dom)));
    REQUIRE(forked);
    CHECK(files.has_arg("--resume=cc-fake"));
    CHECK(files.has_arg("--fork-session"));
    CHECK(files.has_arg("--resume-session-at=a-1b"));
    REQUIRE(block_on(executor, (*forked)->shutdown()));
}

TEST_CASE("claude: a missing executable is reported as not installed") {
    Files files;
    auto config = files.config();
    config.executable = files.dir.path() / "no-such-claude";
    loa::runtime::Executor executor(2);
    ClaudeAdapter adapter;
    auto started = block_on(executor, adapter.start(config, std::make_shared<MemorySink>()));
    REQUIRE_FALSE(started);
    CHECK(started.error().get<loa::contracts::AdapterError::NotInstalled>());
}
