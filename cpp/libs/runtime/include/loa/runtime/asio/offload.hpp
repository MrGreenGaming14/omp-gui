#pragma once

// Blocking work off the executor (Rust `spawn_blocking`). Includes Asio, so it lives in
// this subdirectory, apart from the Asio-free public headers; include it from `.cpp` files.
//
// A thread outside an `io_context` must not post into it while the context is being
// destroyed: the post's wake-up signal races the destructor. `Completion` keeps the
// context running until the result is posted, and a context destroyed first (e.g.
// `Executor::stop()` while a call is still blocked) destroys the waiting handler itself,
// making the late result a no-op, so shutdown never waits for blocked work.
//
// The outside thread never holds a copy of the handler's executor: a strand's executor is
// reference-counted, and releasing it there would race its release on the context's thread
// as far as TSan can tell (Asio orders the two with a fence TSan does not model). It posts
// through the context's own `io_context::executor_type`, and the handler moves to its
// associated executor from a context thread.

#include <asio.hpp>

#include <list>
#include <memory>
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

using ContextExecutor = asio::io_context::executor_type;
using TrackedExecutor = std::decay_t<decltype(asio::prefer(std::declval<ContextExecutor>(), asio::execution::outstanding_work.tracked))>;

// Liveness of one `io_context`, shared with the threads completing into it.
struct Home {
    explicit Home(ContextExecutor executor) : executor(executor) {}
    std::mutex mutex;
    bool alive = true;
    const ContextExecutor executor;
    // Handlers waiting for a completion; the context owns them until they are posted.
    std::list<std::unique_ptr<Pending>> pending;
    // Outstanding work on the context while any handler is pending.
    std::optional<TrackedExecutor> work;
};

class Service final : public asio::execution_context::service {
  public:
    inline static asio::execution_context::id id;

    explicit Service(asio::execution_context& context)
        : asio::execution_context::service(context),
          home_(std::make_shared<Home>(static_cast<asio::io_context&>(context).get_executor())) {}
    [[nodiscard]] std::shared_ptr<Home> home() const { return home_; }

  private:
    // Runs first in the context's destructor (services shut down newest first, and this one
    // is created after the scheduler); waits out any post in flight. Handlers still pending
    // are destroyed now, while the scheduler can still take the coroutine unwinding they post,
    // as Asio does with its own unfinished operations.
    void shutdown() override {
        std::list<std::unique_ptr<Pending>> abandoned;
        std::lock_guard lock(home_->mutex);
        home_->alive = false;
        home_->work.reset();
        abandoned.swap(home_->pending);
    }

    std::shared_ptr<Home> home_;
};

} // namespace loa::runtime::offload_detail

namespace loa::runtime {

// Completes `handler` from any thread exactly once, as `asio::post` to its associated
// executor would. The handler's executor must belong to an `io_context` (directly or through
// a strand); create the completion on a thread running it (the initiating function).
template <typename Handler>
class Completion {
    using Slot = offload_detail::PendingHandler<Handler>;

  public:
    explicit Completion(Handler handler) {
        auto& context = asio::query(asio::get_associated_executor(handler), asio::execution::context);
        home_ = asio::use_service<offload_detail::Service>(context).home();
        auto slot = std::make_unique<Slot>(std::move(handler));
        std::lock_guard lock(home_->mutex);
        if (home_->pending.empty()) home_->work.emplace(asio::prefer(home_->executor, asio::execution::outstanding_work.tracked));
        home_->pending.push_back(std::move(slot));
        slot_ = std::prev(home_->pending.end());
    }
    Completion(Completion&&) noexcept = default;
    Completion& operator=(Completion&&) = delete;
    Completion(const Completion&) = delete;
    ~Completion() {
        if (home_) finish([](std::unique_ptr<offload_detail::Pending>&, const offload_detail::ContextExecutor&) {});
    }

    // Posts `handler(args...)`, after detaching any cancellation handler the initiation
    // installed; a no-op once the context is gone.
    template <typename... Args>
    void complete(Args&&... args) && {
        finish([&](std::unique_ptr<offload_detail::Pending>& owned, const offload_detail::ContextExecutor& context) {
            asio::post(context, [owned = std::move(owned), args = std::tuple<std::decay_t<Args>...>(std::forward<Args>(args)...)]() mutable {
                auto handler = std::move(static_cast<Slot&>(*owned).handler);
                owned.reset();
                auto executor = asio::get_associated_executor(handler);
                asio::dispatch(executor, [handler = std::move(handler), args = std::move(args)]() mutable {
                    auto slot = asio::get_associated_cancellation_slot(handler);
                    if (slot.is_connected()) slot.clear();
                    std::apply(std::move(handler), std::move(args));
                });
            });
        });
    }

  private:
    // Takes the handler out of the context's keeping and gives it to `post`; a handler
    // `post` leaves behind is destroyed after the lock is released.
    template <typename Post>
    void finish(Post post) {
        auto home = std::move(home_);
        std::unique_ptr<offload_detail::Pending> owned;
        std::lock_guard lock(home->mutex);
        if (!home->alive) return; // the context destroyed the handler at shutdown
        owned = std::move(*slot_);
        home->pending.erase(slot_);
        post(owned, home->executor);
        if (home->pending.empty()) home->work.reset();
    }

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
