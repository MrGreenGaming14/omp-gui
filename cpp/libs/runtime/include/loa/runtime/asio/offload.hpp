#pragma once

// Blocking work off the executor (Rust `spawn_blocking`). Includes Asio, so it lives in
// this subdirectory, apart from the Asio-free public headers; include it from `.cpp` files.
//
// A thread outside an `io_context` must not post into it while the context is being
// destroyed: the post's wake-up signal races the destructor. `Completion` keeps the
// context running until the result is posted, and a context destroyed first (e.g.
// `Executor::stop()` while a call is still blocked) makes the late result a no-op, so
// shutdown never waits for blocked work.

#include <asio.hpp>

#include <cstddef>
#include <functional>
#include <memory>
#include <list>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace loa::runtime::offload_detail {

// A pending handler, type-erased so its context can destroy it.
struct Pending {
    virtual ~Pending() = default;
};

template <typename Handler>
struct PendingHandler final : Pending {
    explicit PendingHandler(Handler h) : handler(std::move(h)) {}
    Handler handler;
};

// Liveness of one execution context, shared with the threads completing into it.
struct Home {
    std::mutex mutex;
    bool alive = true;
    // Handlers waiting for a completion; the context owns them until it is posted.
    std::list<std::unique_ptr<Pending>> pending;
    // Outstanding work on the context while any handler is pending.
    std::optional<asio::any_io_executor> work;
};

class Service final : public asio::execution_context::service {
  public:
    inline static asio::execution_context::id id;

    explicit Service(asio::execution_context& context) : asio::execution_context::service(context) {}
    [[nodiscard]] std::shared_ptr<Home> home() const { return home_; }

  private:
    // Runs first in the context's destructor (services shut down newest first, and this one
    // is created after the scheduler); waits out any post in flight. Handlers still pending
    // are destroyed now, while the scheduler can still take the coroutine unwinding they post,
    // as Asio does with its own unfinished operations.
    void shutdown() override {
        std::list<std::unique_ptr<Pending>> abandoned;
        {
            std::lock_guard lock(home_->mutex);
            home_->alive = false;
            home_->work.reset();
            abandoned.swap(home_->pending);
        }
    }

    std::shared_ptr<Home> home_ = std::make_shared<Home>();
};

} // namespace loa::runtime::offload_detail

namespace loa::runtime {

// Completes `handler` from any thread exactly once, as `asio::post` to its associated
// executor would. Create it on a thread that owns the context (the initiating function).
template <typename Handler>
class Completion {
    using Slot = offload_detail::PendingHandler<Handler>;

  public:
    explicit Completion(Handler handler) : executor_(asio::get_associated_executor(handler)) {
        auto& context = asio::query(executor_, asio::execution::context);
        home_ = asio::use_service<offload_detail::Service>(context).home();
        auto slot = std::make_unique<Slot>(std::move(handler));
        std::lock_guard lock(home_->mutex);
        if (home_->pending.empty()) home_->work.emplace(asio::prefer(executor_, asio::execution::outstanding_work.tracked));
        home_->pending.push_back(std::move(slot));
        slot_ = std::prev(home_->pending.end());
    }
    Completion(Completion&&) noexcept = default;
    Completion& operator=(Completion&&) = delete;
    Completion(const Completion&) = delete;
    ~Completion() {
        if (home_) finish([](Handler&) { return false; });
    }

    // Posts `handler(args...)`, after detaching any cancellation handler the initiation
    // installed; a no-op once the context is gone.
    template <typename... Args>
    void complete(Args&&... args) && {
        finish([this, args = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)](Handler& handler) mutable {
            asio::post(executor_, [handler = std::move(handler), args = std::move(args)]() mutable {
                auto slot = asio::get_associated_cancellation_slot(handler);
                if (slot.is_connected()) slot.clear();
                std::apply(std::move(handler), std::move(args));
            });
            return true;
        });
    }

  private:
    // `post(handler)` returns whether it took the handler.
    template <typename Post>
    void finish(Post post) {
        auto home = std::move(home_);
        std::unique_ptr<offload_detail::Pending> unused; // destroyed after the lock is released
        std::lock_guard lock(home->mutex);
        if (!home->alive) return; // the context destroyed the handler at shutdown
        auto owned = std::move(*slot_);
        home->pending.erase(slot_);
        if (!post(static_cast<Slot&>(*owned).handler)) unused = std::move(owned);
        if (home->pending.empty()) home->work.reset();
    }

    asio::associated_executor_t<Handler> executor_;
    std::shared_ptr<offload_detail::Home> home_;
    std::list<std::unique_ptr<offload_detail::Pending>>::iterator slot_;
};

// Runs `work()` on a thread of its own and resumes the awaiting coroutine on its executor
// with the result. The thread is detached: a call still blocked at shutdown is abandoned.
template <typename F>
auto offload(F work) -> asio::awaitable<std::invoke_result_t<F&>, asio::any_io_executor> {
    using T = std::invoke_result_t<F&>;
    // Asio's awaitable handler needs a default-constructible result.
    auto out = co_await asio::async_initiate<const asio::use_awaitable_t<>&, void(std::optional<T>)>(
        [](auto handler, F work) {
            std::thread([done = Completion(std::move(handler)), work = std::move(work)]() mutable {
                std::optional<T> result(work());
                std::move(done).complete(std::move(result));
            }).detach();
        },
        asio::use_awaitable, std::move(work));
    co_return std::move(*out);
}

} // namespace loa::runtime
