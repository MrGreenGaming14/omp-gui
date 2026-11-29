// `omp/surface/1` end to end over the in-memory transport, plus fragmentation.

#include "loa/surfaces/proto.hpp"
#include "support.hpp"

using namespace loa::surfaces::proto;

namespace {

const std::vector<cs::Encoding> ALL{cs::Encoding::Rgba, cs::Encoding::Jpeg, cs::Encoding::Png, cs::Encoding::H264};

std::shared_ptr<test::FakeSurface> pixel_surface(const asio::any_io_executor& ex) {
    return std::make_shared<test::FakeSurface>(ex, cs::SurfaceInfo{test::uri("test", "s"), "s", 64, 32, cs::SurfaceMode::Pixel, std::nullopt});
}

asio::awaitable<void> wait_until(const std::function<bool()>& ready) {
    asio::steady_timer t(co_await asio::this_coro::executor);
    for (int i = 0; i < 2000 && !ready(); ++i) {
        t.expires_after(std::chrono::milliseconds(2));
        co_await t.async_wait(asio::use_awaitable);
    }
}

} // namespace

TEST_CASE("pixel sessions deliver frames and inputs") {
    struct Case {
        const char* name;
        std::optional<std::size_t> max_datagram;
        std::size_t frame_len;
    };
    const Case cases[] = {{"datagrams, one fragment", 1200, 100}, {"datagrams, many fragments", 1200, 20'000}, {"stream fallback", std::nullopt, 20'000}};
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            test::run([&]() -> asio::awaitable<void> {
                auto ex = co_await asio::this_coro::executor;
                auto surface = pixel_surface(ex);
                auto [server, client] = memory_pair(ex, c.max_datagram);
                bool served = false;
                asio::co_spawn(ex, serve(surface, std::move(server)), [&](std::exception_ptr, auto) { served = true; });
                auto opened = co_await open(std::move(client), surface->info_.uri, ViewerOptions{ALL});
                REQUIRE(opened);
                auto& viewer = std::get<PixelViewer>(*opened);
                CHECK(viewer.info().width == 64);
                co_await wait_until([&] { return surface->keyframes > 0; });
                surface->sender.send(std::make_shared<const cs::Frame>(test::frame(1, cs::Encoding::Rgba, true, c.frame_len)));
                auto event = co_await viewer.next_event();
                REQUIRE(event);
                CHECK(std::get<cs::Frame>(*event).data == test::frame(1, cs::Encoding::Rgba, true, c.frame_len).data);
                CHECK(viewer.input().send(cs::input::Text{"hi"}) == 1U);
                co_await wait_until([&] {
                    std::lock_guard lock(surface->mutex);
                    return !surface->inputs.empty();
                });
                std::lock_guard lock(surface->mutex);
                REQUIRE(surface->inputs.size() == 1);
                CHECK(std::get<cs::input::Text>(surface->inputs[0].input).text == "hi");
                viewer.close();
                co_await wait_until([&] { return served; });
                CHECK(served);
            });
        }
    }
}

TEST_CASE("document sessions and rejections") {
    test::run([]() -> asio::awaitable<void> {
        auto ex = co_await asio::this_coro::executor;
        const cs::Bytes data(200'000, 7);
        auto doc = std::make_shared<test::FakeSurface>(ex, cs::SurfaceInfo{test::uri("docs", "1"), "a.pdf", 1, 1, cs::SurfaceMode::Document, "application/pdf"},
                                                       cs::Document{"a.pdf", "application/pdf", data});
        auto [server, client] = memory_pair(ex, 1200);
        asio::co_spawn(ex, serve(doc, std::move(server)), asio::detached);
        auto opened = co_await open(std::move(client), doc->info_.uri, ViewerOptions{ALL});
        REQUIRE(opened);
        auto received = co_await std::get<DocumentViewer>(*opened).receive();
        REQUIRE(received);
        CHECK(received->data == data);

        auto [server2, client2] = memory_pair(ex, 1200);
        asio::co_spawn(ex, serve(doc, std::move(server2)), asio::detached);
        auto wrong = co_await open(std::move(client2), test::uri("docs", "2"), ViewerOptions{ALL});
        REQUIRE(!wrong);
        CHECK(wrong.error().code == loa::Errc::rejected);
    });
}

TEST_CASE("reassembly drops stale frames and asks for keyframes after video loss") {
    struct Case {
        const char* name;
        std::vector<std::pair<std::uint64_t, bool>> frames; // seq, keyframe (H.264)
        std::vector<std::uint64_t> delivered;
        int keyframe_requests;
    };
    const Case cases[] = {
        {"in order", {{1, true}, {2, false}, {3, false}}, {1, 2, 3}, 0},
        {"stale dropped", {{1, true}, {3, false}, {2, false}}, {1}, 1},
        {"loss waits for keyframe", {{1, true}, {3, false}, {4, false}, {5, true}, {6, false}}, {1, 5, 6}, 1},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            Reassembler r;
            std::vector<std::uint64_t> got;
            int asks = 0;
            for (const auto& [seq, key] : c.frames) {
                std::vector<Bytes> datagrams;
                REQUIRE(fragment(test::frame(seq, cs::Encoding::H264, key, 3000), 1200, [&](Bytes d) -> loa::Result<void> {
                    datagrams.push_back(std::move(d));
                    return {};
                }));
                CHECK(datagrams.size() == 3);
                for (const auto& d : datagrams) {
                    auto pushed = r.push_datagram(d);
                    asks += pushed.request_keyframe;
                    if (pushed.frame) got.push_back(pushed.frame->seq);
                }
            }
            CHECK(got == c.delivered);
            CHECK(asks == c.keyframe_requests);
        }
    }
}
