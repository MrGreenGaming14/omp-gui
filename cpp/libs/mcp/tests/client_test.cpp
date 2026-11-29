#include <doctest/doctest.h>

#include "fixture.hpp"
#include "loa/mcp/mcp.hpp"
#include "loa/mcp/server.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/fs.hpp"

using namespace loa::mcp;
using namespace std::chrono_literals;
using loa::Errc;

namespace {

const Options fast{{20ms, 200ms}, 10s};

bool running(const Status& s) { return s.kind == Status::Kind::running; }

ServerSpec stdio_spec(std::string name = "fake") { return {std::move(name), true, StdioSpec{LOA_MCP_FAKE_SERVER, {}, {}, {}}}; }

// The same calls against a stdio child and an in-process HTTP endpoint.
void exercise(const Manager& manager, const std::string& server) {
    REQUIRE(manager.wait_for(server, running, 10s));
    auto tools = manager.tools(server, AllowAll{});
    REQUIRE(tools);
    CHECK(tools->size() == 3);
    CHECK(manager.tools(server, [](auto, std::string_view t) { return t == "echo"; })->size() == 1);

    struct Case {
        const char* tool;
        bool allowed;
        std::optional<Errc> error;
        std::string text;
        bool is_error;
    };
    const Case cases[] = {
        {"echo", true, {}, "hi", false},
        {"fail", true, {}, "it failed", true},
        {"echo", false, Errc::permission_denied, "", false},
        {"missing", true, Errc::rejected, "", false},
    };
    for (const auto& c : cases) {
        SUBCASE((server + " " + c.tool + (c.allowed ? "" : " denied")).c_str()) {
            auto result = manager.call_tool(server, c.tool, JsonObject{{"text", "hi"}},
                                            [&](auto, auto) { return c.allowed; });
            REQUIRE(result.has_value() == !c.error);
            if (c.error) {
                CHECK(result.error().code == *c.error);
                continue;
            }
            CHECK(result->is_error == c.is_error);
            CHECK(result->to_output().joined_text() == c.text);
        }
    }
    CHECK(manager.list_resources(server)->empty());
}

} // namespace

TEST_CASE("Manager over stdio") {
    auto manager = Manager::make(fast);
    REQUIRE(manager.add(stdio_spec()));
    exercise(manager, "fake");

    SUBCASE("a crashed server restarts") {
        auto exited = manager.call_tool("fake", "exit", {}, AllowAll{});
        CHECK_FALSE(exited);
        auto error = manager.wait_for("fake", [](const Status& s) { return s.kind == Status::Kind::error; }, 10s);
        REQUIRE(error);
        CHECK(error->message == "the server exited: fake server starting");
        CHECK(manager.wait_for("fake", running, 10s));
    }
    SUBCASE("disable, enable, remove") {
        REQUIRE(manager.set_enabled("fake", false));
        CHECK(manager.status("fake")->kind == Status::Kind::stopped);
        CHECK(manager.call_tool("fake", "echo", {}, AllowAll{}).error().code == Errc::closed);
        REQUIRE(manager.set_enabled("fake", true));
        CHECK(manager.wait_for("fake", running, 10s));
        REQUIRE(manager.remove("fake"));
        CHECK_FALSE(manager.status("fake"));
        CHECK(manager.remove("fake").error().code == Errc::not_found);
    }
    SUBCASE("probe and failures") {
        CHECK(manager.probe(stdio_spec("other"))->size() == 3);
        CHECK(manager.add(stdio_spec()).error().code == Errc::already_exists);
        auto missing = manager.probe({"nope", true, StdioSpec{"loa-no-such-binary", {}, {}, {}}});
        CHECK(missing.error().code == Errc::not_found);
    }
    manager.shutdown();
}

TEST_CASE("Manager over HTTP and persisted") {
    loa::runtime::Executor exec(2);
    auto served = ToolSetMcp(fixture::tools(), "fake-http").serve_http(exec, "127.0.0.1", 0);
    REQUIRE(served);
    auto dir = loa::runtime::TempDir::create();
    REQUIRE(dir);
    auto store = loa::settings::app::ConfigStore::in_dir(dir->path());
    {
        auto manager = Manager::make(fast, store);
        auto installed = manager.install({"web", true, HttpSpec{served->url(), {}}});
        REQUIRE(installed);
        CHECK(installed->size() == 3);
        exercise(manager, "web");

        HostTools host(manager, AllowAll{});
        REQUIRE(host.specs().size() == 3);
        CHECK(host.run("web__echo", R"({"text":"x"})")->joined_text() == "x");
        CHECK(host.run("web__fail", "{}").error() == "it failed");
        manager.shutdown();
    }
    auto reloaded = Manager::make(fast, store);
    REQUIRE(reloaded.specs().size() == 1);
    CHECK(reloaded.specs()[0].name == "web");
    CHECK(reloaded.wait_for("web", running, 10s));
    REQUIRE(reloaded.replace("web", {"web2", false, HttpSpec{served->url(), {}}}));
    CHECK(Manager::make(fast, store).specs()[0].name == "web2");
    reloaded.shutdown();
}
