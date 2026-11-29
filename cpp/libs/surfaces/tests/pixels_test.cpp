// Pixels (still codecs, regions, the frame feed) and video (software H.264 round trip).

#include "loa/surfaces/pixels.hpp"
#include "loa/surfaces/video.hpp"
#include "support.hpp"

namespace surfaces = loa::surfaces;
namespace video = loa::surfaces::video;

TEST_CASE("image sizes from headers") {
    struct Case {
        const char* name;
        cs::Bytes bytes;
        std::optional<std::pair<std::uint32_t, std::uint32_t>> size;
    };
    const Case cases[] = {
        {"png", *surfaces::RgbaImage::filled(5, 3, {1, 2, 3, 255}).to_png(), std::pair{5U, 3U}},
        {"gif", {'G', 'I', 'F', '8', '9', 'a', 7, 0, 9, 0}, std::pair{7U, 9U}},
        {"bmp", [] {
             cs::Bytes b(26);
             b[0] = 'B', b[1] = 'M', b[14] = 40, b[18] = 4, b[22] = 0xfe, b[23] = 0xff, b[24] = 0xff, b[25] = 0xff;
             return b;
         }(), std::pair{4U, 2U}},
        {"truncated png", {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'}, std::nullopt},
        {"text", {'h', 'i'}, std::nullopt},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            const auto size = surfaces::image_size(c.bytes);
            CHECK((size ? std::optional(*size) : std::nullopt) == c.size);
        }
    }
}

TEST_CASE("still frames apply to a picture") {
    auto red = surfaces::RgbaImage::filled(2, 2, {255, 0, 0, 255});
    struct Case {
        const char* name;
        cs::Frame frame;
        bool ok;
    };
    const Case cases[] = {
        {"rgba region", {1, 0, 0, 4, 4, {1, 1, 2, 2}, cs::Encoding::Rgba, false, red.data}, true},
        {"png region", {1, 0, 0, 4, 4, {2, 2, 2, 2}, cs::Encoding::Png, false, *red.to_png()}, true},
        {"outside", {1, 0, 0, 4, 4, {3, 3, 2, 2}, cs::Encoding::Rgba, false, red.data}, false},
        {"video is not still", {1, 0, 0, 4, 4, {0, 0, 2, 2}, cs::Encoding::H264, false, {}}, false},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto canvas = surfaces::RgbaImage::make(4, 4);
            CHECK(surfaces::apply_still(canvas.data, 4, 4, c.frame).has_value() == c.ok);
            if (c.ok) CHECK(canvas.pixel(c.frame.region.x, c.frame.region.y) == surfaces::Pixel{255, 0, 0, 255});
        }
    }
}

TEST_CASE("the frame feed numbers frames and replays the last keyframe") {
    asio::io_context io;
    surfaces::FrameFeed feed(io.get_executor(), 4);
    CHECK(!feed.republish_keyframe());
    auto rx = feed.subscribe();
    feed.publish(test::frame(99, cs::Encoding::Rgba, true, 4));
    feed.publish(test::frame(99, cs::Encoding::Rgba, false, 4));
    CHECK(feed.republish_keyframe());
    std::vector<std::pair<std::uint64_t, bool>> got;
    while (auto f = rx->try_recv()) got.emplace_back(f->seq, f->keyframe);
    CHECK(got == std::vector<std::pair<std::uint64_t, bool>>{{1, true}, {2, false}, {3, true}});
    surfaces::InputLog log;
    log.record(5, 100);
    log.record(7, 200);
    CHECK(log.seq_before(50) == 0);
    CHECK(log.seq_before(150) == 5);
    CHECK(log.seq_before(250) == 7);
}

TEST_CASE("software H.264 decodes back to the picture") {
    const auto live = video::LiveVideo::with_probed(std::nullopt, {{{"openh264", video::Codec::H264, video::Accel::Software}, std::nullopt}});
    const std::array<cs::Encoding, 1> h264{cs::Encoding::H264};
    auto info = live.choose(h264);
    REQUIRE(info);
    CHECK(!live.choose(std::array<cs::Encoding, 1>{cs::Encoding::Hevc}));
    CHECK(video::stream_info(*info).encoding == cs::Encoding::H264);
    auto encoder = live.open(*info, 64, 48);
    REQUIRE(encoder);
    CHECK(!live.open(*info, 63, 48)); // odd sizes are not 4:2:0
    const auto picture = surfaces::RgbaImage::filled(64, 48, {200, 40, 40, 255});
    auto unit = (*encoder)->encode(picture.data, true);
    REQUIRE(unit);
    CHECK(unit->keyframe);
    video::VideoDecoder decoder;
    auto out = surfaces::RgbaImage::make(64, 48);
    auto decoded = decoder.decode({1, 0, 0, 64, 48, {0, 0, 64, 48}, cs::Encoding::H264, true, unit->data}, out.data);
    REQUIRE(decoded);
    CHECK(*decoded);
    const auto px = *out.pixel(10, 10);
    CHECK(std::abs(int(px[0]) - 200) < 12);
    CHECK(std::abs(int(px[1]) - 40) < 12);
}
