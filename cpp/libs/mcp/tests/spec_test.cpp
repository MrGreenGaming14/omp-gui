#include <doctest/doctest.h>

#include <fstream>

#include "loa/mcp/mcp.hpp"
#include "loa/runtime/fs.hpp"

using namespace loa::mcp;
using loa::Errc;

TEST_CASE("StdioSpec::parse") {
    struct Case {
        const char* line;
        std::optional<StdioSpec> expected;
        std::optional<std::string> back; // command_line(), when it differs from `line`
    };
    const Case cases[] = {
        {"npx -y server", StdioSpec{"npx", {"-y", "server"}, {}, {}}, {}},
        {"TOKEN=abc npx \"@scope/x y\"", StdioSpec{"npx", {"@scope/x y"}, {{"TOKEN", "abc"}}, {}}, "TOKEN=abc npx '@scope/x y'"},
        {"a 'it''s' \"q\\\"\"", StdioSpec{"a", {"its", "q\""}, {}, {}}, "a its 'q\"'"},
        {"X=1", std::nullopt, {}},
        {"cmd 'open", std::nullopt, {}},
        {"", std::nullopt, {}},
    };
    for (const auto& c : cases) {
        SUBCASE(c.line) {
            auto parsed = StdioSpec::parse(c.line);
            REQUIRE(parsed.has_value() == c.expected.has_value());
            if (!parsed) continue;
            CHECK(*parsed == *c.expected);
            CHECK(parsed->command_line() == c.back.value_or(c.line));
        }
    }
}

TEST_CASE("spec validation") {
    struct Case {
        const char* name;
        Transport transport;
        bool ok;
    };
    const Case cases[] = {
        {"ok", StdioSpec{"cmd", {}, {}, {}}, true},
        {"bad name!", StdioSpec{"cmd", {}, {}, {}}, false},
        {"blank", StdioSpec{"  ", {}, {}, {}}, false},
        {"http", HttpSpec{"https://Example.com/mcp", {{"Authorization", "Bearer x"}}}, true},
        {"scheme", HttpSpec{"ftp://example.com", {}}, false},
        {"reserved", HttpSpec{"http://h/mcp", {{"Mcp-Session-Id", "x"}}}, false},
        {"badheader", HttpSpec{"http://h/mcp", {{"a b", "x"}}}, false},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto made = ServerSpec::make(c.name, c.transport);
            CHECK(made.has_value() == c.ok);
            if (!made) CHECK(made.error().code == Errc::invalid_argument);
        }
    }
    CHECK(same_url("http://EXAMPLE.com:80/x", "http://example.com/x"));
    CHECK_FALSE(same_url("http://a/x", "http://a/y"));
    CHECK(parse_header(" X-Key :  v ") == std::pair<std::string, std::string>{"X-Key", "v"});
    CHECK_FALSE(parse_header("novalue"));
    const ServerSpec spec{"s", false, StdioSpec{"cmd", {"a"}, {{"K", "V"}}, {}}};
    CHECK(ServerSpec::from_config("s", spec.to_config()) == spec);
    CHECK(harness_tool_name("srv", "t") == "mcp__srv__t");
    CHECK(host_tool_name("s.v", "t\xC3\xA9") == "s_v__t_");
}

TEST_CASE("import") {
    auto dir = loa::runtime::TempDir::create();
    REQUIRE(dir);
    const auto home = dir->path(), project = dir->path() / "proj";
    std::filesystem::create_directories(home / ".codex");
    std::filesystem::create_directories(project);
    std::ofstream(home / ".claude.json") << R"({"mcpServers":{"b":{"command":"npx","args":["b"]},"a":{"type":"sse","url":"http://x"}},
        "projects":{")" + project.string() + R"(":{"mcpServers":{"local":{"type":"http","url":"http://l/mcp","headers":{"N":1}}}}}})";
    std::ofstream(project / ".mcp.json") << "{ not json";
    std::ofstream(home / ".codex" / "config.toml") << "[mcp_servers.c]\ncommand = \"npx\"\nargs = [\"b\"]\nenabled = false\n"
                                                      "[mcp_servers.h]\nurl = \"http://h/mcp\"\nbearer_token = \"t\"\n";
    auto report = import::scan(import::defaults(home, project));
    REQUIRE(report.file_errors.size() == 1);
    CHECK(report.file_errors[0].first == project / ".mcp.json");

    struct Case {
        const char* name;
        import::Outcome outcome;
        std::string detail;
    };
    const Case expected[] = {
        {"a", import::Outcome::unsupported, "SSE servers aren't supported, only streamable HTTP"},
        {"b", import::Outcome::imported, ""},
        {"local", import::Outcome::imported, ""},
        {"c", import::Outcome::duplicate, "b"},
        {"h", import::Outcome::imported, ""},
    };
    std::vector<import::Found> found;
    for (auto& entry : report.entries) found.push_back(entry.found);
    const auto planned = import::plan({}, std::move(found));
    REQUIRE(planned.entries.size() == std::size(expected));
    for (std::size_t i = 0; i < planned.entries.size(); ++i) {
        SUBCASE(expected[i].name) {
            CHECK(planned.entries[i].found.name == expected[i].name);
            CHECK(planned.entries[i].outcome == expected[i].outcome);
            CHECK(planned.entries[i].detail == expected[i].detail);
        }
    }
    const auto imported = planned.imported();
    REQUIRE(imported.size() == 3);
    CHECK(std::get<HttpSpec>(imported[1].transport).headers.at("N") == "1");
    CHECK(std::get<HttpSpec>(imported[2].transport).headers.at("Authorization") == "Bearer t");
}
