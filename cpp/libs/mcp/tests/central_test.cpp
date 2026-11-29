// Port of `central.rs`'s test.

#include <doctest/doctest.h>

#include "loa/mcp/central.hpp"
#include "loa/runtime/tempfile.hpp"

using namespace loa::mcp;
using namespace loa::mcp::central;
namespace app = loa::settings::app;

TEST_CASE("the central config stores servers without touching other keys") {
    auto dir = loa::runtime::TempDir::create();
    REQUIRE(dir);
    const auto store = app::ConfigStore::in_dir(dir->path());
    auto config = store.load();
    REQUIRE(config);
    config->harness.default_ = "claude";
    REQUIRE(store.save(*config));

    const ConfigServers servers(store);
    CHECK(servers.load()->empty());
    auto fs = *ServerSpec::make("fs", *StdioSpec::parse("K=v mcp-fs /tmp"));
    auto web = *ServerSpec::make("web", *HttpSpec::make("https://mcp.example.com/mcp"));
    web.enabled = false;
    REQUIRE(servers.save({fs, web}));
    CHECK(*servers.load() == std::vector{fs, web});
    CHECK(store.load()->harness.default_ == "claude");

    const auto session = session_spec(fs);
    const auto* stdio = std::get_if<loa::contracts::McpStdio>(&session.transport);
    REQUIRE(stdio);
    CHECK(stdio->command == "mcp-fs");
    CHECK(stdio->env.at("K") == "v");
    CHECK(from_session_spec(session) == fs);

    app::ProjectSettings settings;
    settings.disabled_tools.insert("bash");
    settings.disabled_mcp_tools["git"].insert("git_push");
    const auto filter = project_filter(settings);
    CHECK(!filter("git", "git_push"));
    CHECK(filter("git", "git_log"));
    CHECK(session_disabled_tools(settings) == std::vector<std::string>{"bash", "mcp__git__git_push"});
    CHECK(harness_tool_name("s", "t") == "mcp__s__t");
}
