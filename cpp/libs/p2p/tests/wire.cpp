#include <doctest/doctest.h>

#include <string>

#include "loa/core/patch.hpp"
#include "loa/p2p/wire.hpp"

using namespace loa::p2p;
using namespace loa::p2p::wire;

namespace {

// The framed bytes `send` writes for `message`.
template <class M>
Bytes framed(const M& message) {
    auto [a, b] = duplex(4 * MAX_FRAME_SIZE);
    REQUIRE(send(*a.send, message).has_value());
    REQUIRE(a.send->shutdown().has_value());
    Bytes out;
    std::uint8_t buf[4096];
    for (;;) {
        auto n = b.recv->read(buf);
        REQUIRE(n.has_value());
        if (*n == 0) break;
        out.insert(out.end(), buf, buf + *n);
    }
    return out;
}

// Frames `message`, decodes it back, checks it re-frames identically, returns the decoded one.
template <class M>
M round_trip(const M& original) {
    const auto bytes = framed(original);
    REQUIRE(bytes.size() > 4);
    auto [a, b] = duplex(4 * MAX_FRAME_SIZE);
    REQUIRE(a.send->write_all(bytes).has_value());
    REQUIRE(a.send->shutdown().has_value());
    auto message = recv<M>(*b.recv);
    REQUIRE(message.has_value());
    REQUIRE(message->has_value());
    CHECK(framed(**message) == bytes);
    auto eof = recv<M>(*b.recv);
    REQUIRE(eof.has_value());
    CHECK_FALSE(eof->has_value());
    return **message;
}

Bytes fill(std::size_t n, std::uint8_t v) { return Bytes(n, v); }

} // namespace

TEST_CASE("frames round trip and bounds are enforced") {
    auto [a, b] = duplex(64 * 1024);
    const ControlFrame delivery{Control(GrantDelivery{{1, 2}, fill(32, 9)})};
    REQUIRE(send(*a.send, delivery).has_value());
    auto got = recv<ControlFrame>(*b.recv);
    REQUIRE(got.has_value());
    CHECK(*got == std::optional(delivery));

    REQUIRE(ack<Frame>(*a.send, "no").has_value());
    auto refused = expect<Frame>(*b.recv);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().kind() == NodeError::Kind::refused);
    CHECK(refused.error().message() == "no");

    CHECK_FALSE(send(*a.send, GrantDelivery{fill(MAX_FRAME_SIZE, 0), {}}).has_value());
    CHECK_FALSE(send(*a.send, ListSessions{}).has_value()); // empty encoding

    const auto too_big = static_cast<std::uint32_t>(MAX_FRAME_SIZE + 1);
    const std::uint8_t header[4] = {static_cast<std::uint8_t>(too_big >> 24), static_cast<std::uint8_t>(too_big >> 16),
                                    static_cast<std::uint8_t>(too_big >> 8), static_cast<std::uint8_t>(too_big)};
    REQUIRE(a.send->write_all(header).has_value());
    auto bad = recv<Frame>(*b.recv);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().kind() == NodeError::Kind::protocol);
}

TEST_CASE("a zero-length frame is refused on read") {
    auto [a, b] = duplex(64);
    const std::uint8_t zero[4] = {0, 0, 0, 0};
    REQUIRE(a.send->write_all(zero).has_value());
    auto bad = recv<Frame>(*b.recv);
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().kind() == NodeError::Kind::protocol);
}

TEST_CASE("envelopes: empty frames and folder refusals") {
    CHECK(into_ack(Frame{}).error().kind() == NodeError::Kind::protocol);
    CHECK(into_ack(ControlFrame{Control(Ack{})}).has_value());
    auto folder = make_ack(std::type_identity<FolderReply>{}, "denied");
    CHECK((folder.done && !folder.ready && folder.error == "denied"));
    CHECK(into_ack(folder).error().kind() == NodeError::Kind::refused);
    auto ok = make_ack(std::type_identity<FolderReply>{}, std::nullopt);
    CHECK((ok.ready && !ok.done && into_ack(ok).has_value()));
}

TEST_CASE("control frames round-trip byte for byte") {
    const Bytes token{1, 2, 3, 4};
    const Bytes id = fill(16, 0xab);
    const ControlFrame expected[] = {
        {Control(Hello{"0.1.0", {{"omp/control", 1}, {"omp/session", 1}, {"omp/folder", 1}}, "node"})},
        {Control(Presence{true, 1'800'000'000'000})},
        {Control(GrantDelivery{token, fill(32, 9)})},
        {Control(GrantRenewal{id})},
        {Control(GrantRenewalResult{token, ""})},
        {Control(GrantRenewalResult{std::nullopt, "revoked"})},
        {Control(GrantRevocation{id})},
        {Control(Ack{})},
        {Control(Ack{"no"})},
    };
    for (const auto& frame : expected) CHECK(round_trip(frame) == frame);
}

TEST_CASE("session frames round-trip byte for byte") {
    const Bytes token{1, 2, 3, 4};
    Bytes nonce;
    for (std::uint8_t i = 0; i < 32; ++i) nonce.push_back(i);
    const std::string draft = R"({"op":"append"})";
    const Frame expected[] = {
        {Body(Subscribe{"s1", 7})},
        {Body(Drive{"s1", 2, Bytes(draft.begin(), draft.end()), -5})},
        {Body(Challenge{nonce})},
        {Body(Present{{PresentedGrant{token, fill(64, 0x5a)}}})},
        {Body(ListSessions{})},
        {Body(SessionList{{
            SessionEntry{"s1", "Title ✓", "omp", 1'700'000'000'000, {"view", "prompt"}, false, 2},
            SessionEntry{"part", "", "omp", 0, {"view"}, true, 0},
        }})},
        {Body(DriveResult{std::nullopt, 9, "conflict"})},
        {Body(Prompt{"s1", "hello\nworld"})},
        {Body(Ack{})},
        {Body(Ack{"no"})},
        {Body(Answer{"s1", 3, {"yes", "a"}, "because"})},
    };
    for (const auto& frame : expected) CHECK(round_trip(frame) == frame);
}

TEST_CASE("folder messages round-trip byte for byte") {
    const WireEntry entry{"a.txt", false, 12};
    const FolderRequest list{"list", "docs", "sub", 0, {}};
    const FolderRequest write{"write", "docs", "a.txt", 3, {'a', 'b', 'c'}};
    const FolderReply entries{"", true, {entry, WireEntry{"sub", true, 0}}, {}, true};
    const auto refused = make_ack(std::type_identity<FolderReply>{}, "denied");
    CHECK(round_trip(list) == list);
    CHECK(round_trip(write) == write);
    CHECK(round_trip(entries) == entries);
    CHECK(round_trip(refused) == refused);
    CHECK(round_trip(entry) == entry);
}

TEST_CASE("unknown fields are skipped and wrong wire types fail") {
    Bytes bytes = encode(Ack{"x"});
    bytes.insert(bytes.end(), {0x48, 0x05}); // field 9 varint
    CHECK(decode<Ack>(bytes).value() == Ack{"x"});
    const Bytes wrong{0x08, 0x01}; // field 1 as varint
    CHECK(decode<Ack>(wrong).error().kind() == NodeError::Kind::decode);
}
