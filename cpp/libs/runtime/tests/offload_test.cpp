#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <optional>
#include <thread>

#include "loa/runtime/asio/offload.hpp"
#include "loa/runtime/executor.hpp"

TEST_CASE("offload resumes on the awaiting context with the result") {
    asio::io_context io;
    std::optional<int> out;
    std::thread::id resumed;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            out = co_await loa::runtime::offload([] { return 42; });
            resumed = std::this_thread::get_id();
        },
        asio::detached);
    // No work guard: the pending completion alone keeps `run` going.
    io.run();
    CHECK(out == 42);
    CHECK(resumed == std::this_thread::get_id());
}

// The race TSan reported: the worker's post wakes the context while it is being destroyed.
TEST_CASE("a context destroyed right after its offloaded call completes") {
    for (int i = 0; i < 200; ++i) {
        std::optional<int> out;
        {
            asio::io_context io;
            asio::co_spawn(
                io, [&]() -> asio::awaitable<void> { out = co_await loa::runtime::offload([i] { return i; }); }, asio::detached);
            io.run();
        }
        REQUIRE(out == i);
    }
}

TEST_CASE("stopping the executor does not wait for a blocked call, and its late result is dropped") {
    struct Mark {
        std::atomic<bool>* gone;
        ~Mark() { *gone = true; }
    };
    std::promise<void> release;
    auto released = release.get_future().share();
    std::atomic<bool> resumed{false};
    std::atomic<bool> frame_gone{false};
    {
        loa::runtime::Executor exec(2);
        std::promise<void> started;
        auto running = started.get_future();
        exec.spawn([](std::promise<void>& started, std::shared_future<void> released, std::atomic<bool>& resumed,
                      std::atomic<bool>& frame_gone) -> loa::runtime::Task {
            Mark mark{&frame_gone};
            co_await loa::runtime::offload([&started, released] {
                started.set_value();
                released.wait();
                return 0;
            });
            resumed = true;
        }(started, released, resumed, frame_gone));
        running.wait();
        exec.stop();
        // ~Executor joins its workers here while the call is still blocked, and the context
        // destroys the never-resumed coroutine.
    }
    CHECK(frame_gone);
    // The late result is then a no-op.
    release.set_value();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_FALSE(resumed);
}
