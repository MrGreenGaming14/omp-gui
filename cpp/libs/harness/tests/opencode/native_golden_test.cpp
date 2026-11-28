// Byte-exact check against `cpp/tests/golden/harness/opencode/native.export.json`: what the Rust
// `OpenCodeNative::export` writes (`serde_json::to_string_pretty`, no trailing newline) after importing
// `fixtures/opencode/native.json` (`cpp/tests/format_golden_gen`).

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>

#include "loa/core/sink.hpp"
#include "loa/harness/opencode/native.hpp"
#include "loa/runtime/json.hpp"
#include "loa/runtime/tempfile.hpp"

namespace {
namespace fs = std::filesystem;

std::string slurp(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in);
    return {std::istreambuf_iterator<char>(in), {}};
}
} // namespace

TEST_CASE("opencode golden: the export file matches the Rust bytes") {
    const auto expected = slurp(fs::path(LOA_GOLDEN_DIR) / "harness" / "opencode" / "native.export.json");
    const loa::harness::opencode::OpenCodeNative codec;
    loa::core::MemorySink sink;
    auto imported = codec.import(fs::path(LOA_HARNESS_FIXTURES) / "opencode" / "native.json", sink);
    REQUIRE_MESSAGE(imported.has_value(), (imported ? std::string() : imported.error().message()));
    auto dir = loa::runtime::TempDir::create().value();
    const auto out = dir.path() / "out.json";
    auto exported = codec.export_(sink.dom(), out);
    REQUIRE_MESSAGE(exported.has_value(), (exported ? std::string() : exported.error().message()));
    CHECK(slurp(out) == expected);
    CHECK(loa::runtime::json::dump_pretty(loa::harness::opencode::export_value(sink.dom()).value()) == expected);

    // The golden decodes and re-encodes to itself.
    auto parsed = loa::runtime::json::parse(expected);
    REQUIRE(parsed.has_value());
    CHECK(loa::runtime::json::dump_pretty(*parsed) == expected);
}
