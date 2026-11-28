// Byte-exact check against `cpp/tests/golden/projects/digest-write.pb`: the patches the Rust `write_drafts` drafts
// commit when session `d` (the golden fixture's) gets its full digest over the `first` one, as length-delimited
// prost `Patch` messages (`cpp/tests/format_golden_gen`). The drafts here must commit to the same bytes, and the
// golden patches must decode and re-encode to themselves.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>

#include "loa/bus/proto.hpp"
#include "loa/runtime/proto.hpp"
#include "testing.hpp"

using namespace loa::projects;
using namespace loa::projects::test;
using loa::settings::DigestContent;
using loa::settings::FileNote;
namespace proto = loa::runtime::proto;

TEST_CASE("golden: write_drafts commits the Rust x-own_patches digest patches byte for byte") {
    std::ifstream in(std::filesystem::path(LOA_GOLDEN_DIR) / "projects" / "digest-write.pb", std::ios::binary);
    REQUIRE(in);
    const std::vector<std::uint8_t> golden{std::istreambuf_iterator<char>(in), {}};

    Builder d("d", "loa", 50);
    const auto t1 = d.turn("Write the relay docs", "Wrote docs/relay.md with a \"quoted\" note.", 60);
    d.turn("héllo wörld ✓", "multi\nline\n  reply", 70);
    d.digest("first");
    DigestContent full;
    full.summary = "Documented the relay.\nTwo lines.";
    full.decisions = {"Use a self hosted relay", "Keep port 31415"};
    full.files = {FileNote{"docs/relay.md", "written"}, FileNote{"README.md", ""}};
    full.open_items = {"link from the README"};
    full.pointers = {t1};

    auto dom = d.dom();
    const auto drafts = write_drafts(dom, full, dom.seq(), "smol", 1'700'000'000'123);
    REQUIRE(drafts.size() == 2); // remove the old digest, insert the new one
    proto::Bytes ours;
    std::vector<loa::core::Patch> patches;
    for (const auto& draft : drafts) {
        auto patch = dom.commit(draft, 1'700'000'000'456);
        REQUIRE(patch.has_value());
        const auto bytes = loa::bus::proto::encode_patch(*patch);
        proto::put_varint(ours, bytes.size());
        ours.insert(ours.end(), bytes.begin(), bytes.end());
        patches.push_back(*patch);
    }
    CHECK(ours == golden);

    proto::Reader reader(golden);
    std::size_t i = 0;
    while (!reader.done()) {
        auto message = reader.len();
        REQUIRE(message.has_value());
        auto decoded = loa::bus::proto::decode_patch(*message);
        REQUIRE(decoded.has_value());
        REQUIRE(i < patches.size());
        CHECK(*decoded == patches[i++]);
        CHECK(loa::bus::proto::encode_patch(*decoded) == proto::Bytes(message->begin(), message->end()));
    }
    CHECK(i == patches.size());
    CHECK(digest_of(dom)->content == full);
}
