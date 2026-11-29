#include "proto/codec.hpp"

#include <doctest/doctest.h>

#include <string>

#include "loa/runtime/proto.hpp"

using namespace loa::surfaces::proto;
namespace pb = loa::surfaces::pb;
namespace cs = loa::contracts::surface;

namespace {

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

TEST_CASE("a datagram fragment round trips byte for byte") {
    CHECK(VERSION == 1);
    pb::Datagram datagram;
    auto* f = datagram.mutable_fragment();
    f->set_seq(7);
    f->set_count(2);
    f->mutable_header()->set_captured_us(1'700'000'000'000'000ULL);
    f->mutable_header()->set_encoding(4); // WireEncoding::H264
    f->set_data("\xde\xad\xbe\xef", 4);
    const auto dg = encode_to_vec(datagram);
    auto decoded = decode<pb::Datagram>(dg);
    REQUIRE(decoded);
    REQUIRE(decoded->has_fragment());
    CHECK(decoded->fragment().seq() == 7);
    CHECK(decoded->fragment().count() == 2);
    REQUIRE(decoded->fragment().has_header());
    CHECK(decoded->fragment().header().captured_us() == 1'700'000'000'000'000ULL);
    CHECK(decoded->fragment().header().encoding() == 4);
    CHECK(decoded->fragment().data() == "\xde\xad\xbe\xef");
    CHECK(encode_to_vec(*decoded) == dg);
}

TEST_CASE("an unknown body after a Close decodes as none") {
    pb::StreamMessage close;
    close.mutable_close()->set_reason("bye");
    Bytes bytes;
    encode_length_delimited(bytes, close);
    const Bytes unknown{4, 15 << 3 | 2, 2, 0xAA, 0xBB};
    bytes.insert(bytes.end(), unknown.begin(), unknown.end());
    std::span<const std::uint8_t> rest(bytes);
    const auto first = take_delimited(rest);
    REQUIRE(first.has_close());
    CHECK(first.close().reason() == "bye");
    CHECK(take_delimited(rest).body_case() == pb::StreamMessage::BODY_NOT_SET);
    CHECK(rest.empty());
}
