// Byte-exact checks against `cpp/tests/golden/surface/hub/*`: the `omp/surface` MCP resources of
// `crates/loa-surfaces/src/hub/mcp.rs` (`resources.jsonl`, by `cpp/tests/format_golden_gen`) and the
// `surface_*` tool specs of every `tool_set` scope (`tools.json`), re-serialized here.

#include <doctest/doctest.h>

#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "loa/runtime/json.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/surfaces/hub.hpp"
#include "loa/surfaces/hub/mcp.hpp"

using namespace loa::surfaces::hub;
namespace json = loa::runtime::json;

namespace {

std::string golden_file(const std::string& name) {
    std::ifstream in(std::string(LOA_GOLDEN_DIR) + "/surface/hub/" + name, std::ios::binary);
    REQUIRE(in);
    return {std::istreambuf_iterator<char>(in), {}};
}

cs::SurfaceInfo info(std::string_view server, std::string_view name, std::string label, std::uint32_t w, std::uint32_t h,
                     cs::SurfaceMode mode, std::optional<std::string> mime) {
    auto uri = cs::SurfaceUri::make(server, name);
    REQUIRE(uri);
    return {*uri, std::move(label), w, h, mode, std::move(mime)};
}

} // namespace

TEST_CASE("hub format: surface resources match the Rust MCP resource bytes") {
    const std::vector<cs::SurfaceInfo> infos{
        info("browser", "tab1", "Example", 1280, 720, cs::SurfaceMode::Pixel, std::nullopt),
        info("files", "report", "report \"Q3\" ✓.pdf", 0, 0, cs::SurfaceMode::Document, "application/pdf"),
        info("vm", "desk-1", "Desk", 4294967295u, 1, cs::SurfaceMode::Pixel, std::nullopt),
    };
    const auto text = golden_file("resources.jsonl");
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < text.size();) {
        const auto end = text.find('\n', at);
        REQUIRE(end != std::string::npos);
        lines.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    REQUIRE(lines.size() == infos.size());
    for (std::size_t i = 0; i < infos.size(); ++i) {
        INFO(lines[i]);
        CHECK(json::dump(resource(infos[i])) == lines[i]);
        auto parsed = json::parse(lines[i]);
        REQUIRE(parsed);
        auto decoded = parse_resource(*parsed);
        REQUIRE(decoded);
        REQUIRE(decoded->has_value());
        CHECK(**decoded == infos[i]);
        CHECK(json::dump(resource(**decoded)) == lines[i]);
    }
}

TEST_CASE("hub format: tools.json re-serializes byte for byte") {
    auto dir = loa::runtime::TempDir::create();
    REQUIRE(dir);
    auto config = HubConfig::discover(dir->path());
    config.browser = std::nullopt;
    auto hub = SurfaceHub::make(std::move(config));
    json::Object scopes;
    const std::pair<const char*, std::optional<std::string_view>> keys[] = {
        {"all", std::nullopt}, {"browser", "browser"}, {"docs", "docs"}, {"vm", "vm"}};
    for (const auto& [key, scope] : keys) {
        json::Array specs;
        for (const auto& spec : tool_set(hub, scope).specs())
            specs.emplace_back(json::Object{{"name", spec.name}, {"description", spec.description}, {"input_schema", spec.input_schema}});
        scopes.emplace_back(key, std::move(specs));
    }
    CHECK(json::dump_pretty(json::Value(std::move(scopes))) + "\n" == golden_file("tools.json"));
}
