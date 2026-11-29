#include "proto/codec.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "loa/runtime/proto.hpp"

using namespace loa::surfaces::proto;
namespace pb = loa::surfaces::pb;
namespace cs = loa::contracts::surface;

namespace {

Bytes golden(const std::string& name) {
    std::ifstream in(std::filesystem::path(LOA_GOLDEN_DIR) / "surface" / name, std::ios::binary);
    REQUIRE_MESSAGE(in, "missing golden " << name);
    return {std::istreambuf_iterator<char>(in), {}};
}

// One length delimited message from the front of `bytes`, advancing it.
pb::StreamMessage take_delimited(std::span<const std::uint8_t>& bytes) {
    loa::runtime::proto::Reader r(bytes);
    auto body = r.len();
    REQUIRE(body);
    auto msg = decode<pb::StreamMessage>(*body);
    REQUIRE(msg);
    bytes = bytes.subspan(r.position());
    return *msg;
}

} // namespace

TEST_CASE("inputs round trip and unknown bodies decode as none") {
    const cs::Modifiers mods{.shift = true, .ctrl = false, .alt = true, .meta = true};
    const std::vector<cs::Input> inputs{
        cs::input::MouseMove{.x = 1.5F, .y = 2.25F},
        cs::input::MouseButton{.x = 3, .y = 4, .button = cs::MouseButton::Forward, .pressed = true, .modifiers = mods},
        cs::input::Scroll{.x = 5, .y = 6, .dx = -1, .dy = 120, .modifiers = mods},
        cs::input::Key{.key = "Enter", .code = "Enter", .pressed = false, .modifiers = mods},
        cs::input::Text{.text = "héllo"},
        cs::input::Resize{.width = 800, .height = 600},
    };
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const cs::InputEvent event{.seq = i + 1, .sent_us = 42, .input = inputs[i]};
        pb::InputMsg msg;
        input_msg(msg, event);
        auto decoded = decode<pb::InputMsg>(encode_to_vec(msg));
        REQUIRE(decoded);
        CHECK(into_event(*decoded) == event);
    }
    // Field 15, length delimited, 2 bytes: a body this version has no tag for.
    const Bytes unknown{15 << 3 | 2, 2, 0xAA, 0xBB};
    auto msg = decode<pb::StreamMessage>(unknown);
    REQUIRE(msg);
    CHECK(msg->body_case() == pb::StreamMessage::BODY_NOT_SET);
}

TEST_CASE("every golden stream message and the datagram round trip byte for byte") {
    CHECK(VERSION == 1);
    const char* names[] = {"open", "accept", "accept-document", "reject", "resize", "close", "keyframe-request", "frame",
                           "document-header", "document-chunk", "input-mouse-move", "input-mouse-button", "input-scroll",
                           "input-key", "input-text", "input-resize"};
    const std::size_t body_index[] = {0, 1, 1, 2, 5, 9, 4, 6, 7, 8, 3, 3, 3, 3, 3, 3};
    for (std::size_t i = 0; i < std::size(names); ++i) {
        CAPTURE(names[i]);
        const auto bytes = golden(std::string("stream-") + names[i] + ".bin");
        std::span<const std::uint8_t> rest(bytes);
        auto msg = take_delimited(rest);
        CHECK(rest.empty());
        CHECK(static_cast<std::size_t>(msg.body_case()) == body_index[i] + 1);
        Bytes again;
        encode_length_delimited(again, msg);
        CHECK(again == bytes);
    }

    const auto open = golden("stream-open.bin");
    std::span<const std::uint8_t> rest(open);
    const auto o = take_delimited(rest).open();
    CHECK(o.uri() == "x11://:0/0x1");
    CHECK(std::vector<std::int32_t>(o.encodings().begin(), o.encodings().end()) == std::vector<std::int32_t>{4, 2, 1});

    const auto key = golden("stream-input-mouse-button.bin");
    rest = key;
    const auto input = take_delimited(rest).input();
    REQUIRE(input.has_mouse_button());
    CHECK(input.mouse_button().button() == 5); // WireButton::Forward
    CHECK(input.mouse_button().modifiers() == 0b1011);

    const auto dg = golden("datagram-fragment.bin");
    auto datagram = decode<pb::Datagram>(dg);
    REQUIRE(datagram);
    REQUIRE(datagram->has_fragment());
    const auto& f = datagram->fragment();
    CHECK(f.seq() == 7);
    CHECK(f.count() == 2);
    REQUIRE(f.has_header());
    CHECK(f.header().captured_us() == 1'700'000'000'000'000ULL);
    CHECK(f.header().encoding() == 4); // WireEncoding::H264
    CHECK(f.data() == "\xde\xad\xbe\xef");
    CHECK(encode_to_vec(*datagram) == dg);
}

TEST_CASE("the golden unknown body follows a Close and decodes as none") {
    const auto bytes = golden("stream-unknown-body.bin");
    std::span<const std::uint8_t> rest(bytes);
    const auto first = take_delimited(rest);
    REQUIRE(first.has_close());
    CHECK(first.close().reason() == "bye");
    CHECK(take_delimited(rest).body_case() == pb::StreamMessage::BODY_NOT_SET);
    CHECK(rest.empty());
}
