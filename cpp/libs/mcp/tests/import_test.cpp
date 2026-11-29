// The `import_fixture_table` test and the default config locations.

#include <doctest/doctest.h>

#include <fstream>

#include "loa/mcp/import.hpp"
#include "loa/runtime/tempfile.hpp"

using namespace loa::mcp;
using namespace loa::mcp::import;
namespace json = loa::runtime::json;

namespace {

void spit(const std::filesystem::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}
} // namespace

TEST_CASE("defaults lists the usual config locations") {
    auto without = defaults("/h");
    REQUIRE(without.size() == 3);
    CHECK(without[0].path == Path("/h/.claude.json"));
    CHECK(without[1].path == Path("/h/.cursor/mcp.json"));
    CHECK(without[2].path == Path("/h/.codex/config.toml"));
    CHECK(without[2].app == App::Codex);
    auto with = defaults("/h", Path("/p"));
    REQUIRE(with.size() == 5);
    CHECK(with[1].path == Path("/p/.mcp.json"));
    CHECK(with[1].app == App::Claude);
    CHECK(with[3].path == Path("/p/.cursor/mcp.json"));
    CHECK(with[3].app == App::Cursor);
}

TEST_CASE("import fixture table") {
    auto dir = loa::runtime::TempDir::create();
    REQUIRE(dir);
    const auto& d = dir->path();
    spit(d / "c.json", R"({"mcpServers": {
        "a": {"command": "srv", "args": ["-v"], "env": {"N": 1}},
        "b": {"type": "http", "url": "https://x.test/mcp", "headers": {"K": "v"}, "disabled": true},
        "c": {"type": "sse", "url": "https://x.test/sse"},
        "d": {"envFile": ".env", "command": "x"},
        "e": {"args": []}
    }, "projects": {"/p": {"mcpServers": {"f": {"command": "local"}}}}})");
    spit(d / "c.toml",
         "[mcp_servers.g]\nurl = \"https://y.test\"\nbearer_token = \"t\"\nenabled = false\n[mcp_servers.h]\ncommand = \"x\"\nbearer_token_env_var = \"T\"\n");
    spit(d / "bad.json", "{");
    std::vector<ImportSource> files;
    files.push_back(JsonServers(App::Claude, d / "c.json", Path("/p")));
    files.push_back(CodexToml(d / "c.toml"));
    files.push_back(JsonServers(App::Cursor, d / "bad.json"));
    files.push_back(CodexToml(d / "missing.toml"));
    auto [found, errors] = scan(files);
    CHECK(errors.size() == 1);
    std::vector<std::pair<std::string, bool>> names;
    for (const auto& f : found) names.emplace_back(f.name, f.spec.has_value());
    const std::vector<std::pair<std::string, bool>> expect = {{"a", true},  {"b", true},  {"c", false}, {"d", false},
                                                              {"e", false}, {"f", true},  {"g", true},  {"h", false}};
    CHECK(names == expect);
    auto spec = [&](std::string_view name) { return *std::ranges::find(found, name, &Found::name)->spec; };
    const auto a = std::get<StdioSpec>(spec("a").transport);
    CHECK(a.args == std::vector<std::string>{"-v"});
    CHECK(a.env.at("N") == "1");
    CHECK(!spec("b").enabled);
    CHECK(!spec("g").enabled);
    CHECK(std::get<HttpSpec>(spec("g").transport).headers.at("Authorization") == "Bearer t");
    auto report = plan_found(std::vector{spec("a")}, found);
    CHECK(report.entries[0].outcome == Outcome(outcome::Duplicate{"a"}));
    CHECK(report.imported().size() == 3);
}
