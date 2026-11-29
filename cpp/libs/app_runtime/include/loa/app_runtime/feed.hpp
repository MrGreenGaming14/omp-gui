#pragma once

// In-house channels whose receivers are `Source`s; each ends once every sender is gone and
// nothing is left to read:
// - `BroadcastReceiver<T>` yields `T`, or `std::unexpected(skipped)` after it fell `skipped` items behind;
// - `WatchReceiver<T>` yields once per change of the watched value;
// - `UnboundedReceiver<T>` yields each item sent.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>

#include "loa/app_runtime/source.hpp"

namespace loa::app_runtime {

// A wake-up for one waiting coroutine. A `notify` without a waiter is kept until the next
// `wait`, so no wake-up is lost between a check and the wait.
class Signal {
  public:
    Signal();
    ~Signal();
    Signal(const Signal&) = delete;
    Signal& operator=(const Signal&) = delete;
    // Thread-safe.
    void notify();
    // One waiter at a time.
    [[nodiscard]] contracts::Awaitable<void> wait();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace detail {

// State every channel core shares: its lock, sender count and receiver wake-ups.
struct CoreBase {
    std::mutex mutex;
    std::size_t senders = 0;
    std::vector<std::weak_ptr<Signal>> waiters;

    // Wakes every live receiver, forgets the dropped ones and returns how many are live.
    std::size_t notify_all() {
        std::erase_if(waiters, [](const std::weak_ptr<Signal>& weak) {
            auto signal = weak.lock();
            if (signal) signal->notify();
            return !signal;
        });
        return waiters.size();
    }
};

// Counts the senders of a channel core; the last one gone closes it.
template <typename Core>
class SenderHandle {
  public:
    explicit SenderHandle(std::shared_ptr<Core> core) : core_(std::move(core)) {
        std::scoped_lock lock(core_->mutex);
        ++core_->senders;
    }
    SenderHandle(const SenderHandle& other) : SenderHandle(other.core_) {}
    SenderHandle(SenderHandle&& other) noexcept = default;
    SenderHandle& operator=(SenderHandle other) noexcept {
        std::swap(core_, other.core_);
        return *this;
    }
    ~SenderHandle() {
        if (!core_) return;
        std::scoped_lock lock(core_->mutex);
        if (--core_->senders == 0) core_->notify_all();
    }

  protected:
    std::shared_ptr<Core> core_;
};

// A receiver registered for wake-ups with its core.
template <typename Core>
class ReceiverHandle {
  public:
    explicit ReceiverHandle(std::shared_ptr<Core> core) : core_(std::move(core)) {
        std::scoped_lock lock(core_->mutex);
        core_->waiters.push_back(signal_);
    }

  protected:
    // Runs `poll` under the lock until it yields a value, waiting for a wake-up in between.
    template <typename Poll>
    auto until(Poll poll) -> contracts::Awaitable<typename decltype(poll())::value_type> {
        for (;;) {
            {
                std::scoped_lock lock(core_->mutex);
                if (auto out = poll()) co_return std::move(*out);
            }
            co_await signal_->wait();
        }
    }

    std::shared_ptr<Core> core_;
    std::shared_ptr<Signal> signal_ = std::make_shared<Signal>();
};

template <typename T>
struct BroadcastCore : CoreBase {
    std::size_t capacity = 1;
    std::deque<T> items;
    // Sequence of `items.front()`; `tail` is the next sequence sent.
    std::uint64_t head = 0;
    std::uint64_t tail = 0;
};

template <typename T>
struct WatchCore : CoreBase {
    T value;
    std::uint64_t version = 0;
};

template <typename T>
struct UnboundedCore : CoreBase {
    std::deque<T> items;
    bool receiver_gone = false;
};

} // namespace detail

template <typename T>
class BroadcastReceiver;

// Sends to every receiver; each keeps the last `capacity` items it hasn't read.
template <typename T>
class BroadcastSender : public detail::SenderHandle<detail::BroadcastCore<T>> {
  public:
    using detail::SenderHandle<detail::BroadcastCore<T>>::SenderHandle;

    // Returns how many receivers can still read it.
    std::size_t send(T value) const {
        auto& core = *this->core_;
        std::scoped_lock lock(core.mutex);
        core.items.push_back(std::move(value));
        ++core.tail;
        for (; core.items.size() > core.capacity; ++core.head) core.items.pop_front();
        return core.notify_all();
    }

    // A receiver of what is sent from now on.
    [[nodiscard]] BroadcastReceiver<T> subscribe() const { return BroadcastReceiver<T>(this->core_); }
};

template <typename T>
class BroadcastReceiver final : public Source<std::expected<T, std::uint64_t>>, detail::ReceiverHandle<detail::BroadcastCore<T>> {
    using Item = std::expected<T, std::uint64_t>;

  public:
    explicit BroadcastReceiver(std::shared_ptr<detail::BroadcastCore<T>> core) : detail::ReceiverHandle<detail::BroadcastCore<T>>(std::move(core)) {
        std::scoped_lock lock(this->core_->mutex);
        next_ = this->core_->tail;
    }

    // The next item without waiting: `nullopt` when none is ready. `closed` is set once nothing will follow.
    [[nodiscard]] std::optional<Item> try_recv(bool* closed = nullptr) {
        std::scoped_lock lock(this->core_->mutex);
        return poll(closed);
    }

    contracts::Awaitable<std::optional<Item>> next() override {
        co_return co_await this->until([&]() -> std::optional<std::optional<Item>> {
            bool closed = false;
            if (auto item = poll(&closed)) return item;
            if (closed) return std::optional<Item>{};
            return std::nullopt;
        });
    }

  private:
    std::optional<Item> poll(bool* closed) {
        auto& core = *this->core_;
        if (closed) *closed = false;
        if (next_ < core.head) {
            const std::uint64_t skipped = core.head - std::exchange(next_, core.head);
            return Item(std::unexpect, skipped);
        }
        if (next_ < core.tail) return Item(core.items[static_cast<std::size_t>(next_++ - core.head)]);
        if (closed) *closed = core.senders == 0;
        return std::nullopt;
    }

    std::uint64_t next_ = 0;
};

// A broadcast channel holding `capacity` (at least 1) unread items per receiver.
template <typename T>
[[nodiscard]] std::pair<BroadcastSender<T>, BroadcastReceiver<T>> broadcast(std::size_t capacity) {
    auto core = std::make_shared<detail::BroadcastCore<T>>();
    core->capacity = std::max<std::size_t>(capacity, 1);
    return {BroadcastSender<T>(core), BroadcastReceiver<T>(core)};
}

template <typename T>
class WatchReceiver;

// Holds one value; receivers learn of each change.
template <typename T>
class WatchSender : public detail::SenderHandle<detail::WatchCore<T>> {
  public:
    using detail::SenderHandle<detail::WatchCore<T>>::SenderHandle;

    void send(T value) const {
        auto& core = *this->core_;
        std::scoped_lock lock(core.mutex);
        core.value = std::move(value);
        ++core.version;
        core.notify_all();
    }
    [[nodiscard]] T borrow() const {
        std::scoped_lock lock(this->core_->mutex);
        return this->core_->value;
    }
    // A receiver that has seen the current value.
    [[nodiscard]] WatchReceiver<T> subscribe() const { return WatchReceiver<T>(this->core_); }
};

// Each change of the watched value, as `std::monostate`.
template <typename T>
class WatchReceiver final : public Source<std::monostate>, detail::ReceiverHandle<detail::WatchCore<T>> {
  public:
    explicit WatchReceiver(std::shared_ptr<detail::WatchCore<T>> core) : detail::ReceiverHandle<detail::WatchCore<T>>(std::move(core)) {
        std::scoped_lock lock(this->core_->mutex);
        seen_ = this->core_->version;
    }

    // The current value, marking it seen.
    [[nodiscard]] T borrow_and_update() {
        std::scoped_lock lock(this->core_->mutex);
        seen_ = this->core_->version;
        return this->core_->value;
    }
    [[nodiscard]] T borrow() const {
        std::scoped_lock lock(this->core_->mutex);
        return this->core_->value;
    }

    // Waits for a value not seen yet; `false` once the sender is gone.
    contracts::Awaitable<bool> changed() {
        co_return co_await this->until([&]() -> std::optional<bool> {
            if (this->core_->version != seen_) {
                seen_ = this->core_->version;
                return true;
            }
            if (this->core_->senders == 0) return false;
            return std::nullopt;
        });
    }

    contracts::Awaitable<std::optional<std::monostate>> next() override {
        if (co_await changed()) co_return std::monostate{};
        co_return std::nullopt;
    }

  private:
    std::uint64_t seen_ = 0;
};

template <typename T>
[[nodiscard]] std::pair<WatchSender<T>, WatchReceiver<T>> watch(T initial) {
    auto core = std::make_shared<detail::WatchCore<T>>();
    core->value = std::move(initial);
    return {WatchSender<T>(core), WatchReceiver<T>(core)};
}

// Queues items for the single receiver without bound.
template <typename T>
class UnboundedSender : public detail::SenderHandle<detail::UnboundedCore<T>> {
  public:
    using detail::SenderHandle<detail::UnboundedCore<T>>::SenderHandle;

    // `false` once the receiver is gone; the item is dropped.
    bool send(T value) const {
        auto& core = *this->core_;
        std::scoped_lock lock(core.mutex);
        if (core.receiver_gone) return false;
        core.items.push_back(std::move(value));
        core.notify_all();
        return true;
    }
};

template <typename T>
class UnboundedReceiver final : public Source<T>, detail::ReceiverHandle<detail::UnboundedCore<T>> {
  public:
    using detail::ReceiverHandle<detail::UnboundedCore<T>>::ReceiverHandle;
    UnboundedReceiver(UnboundedReceiver&&) noexcept = default;
    UnboundedReceiver& operator=(UnboundedReceiver&&) noexcept = default;
    ~UnboundedReceiver() override {
        if (!this->core_) return;
        std::scoped_lock lock(this->core_->mutex);
        this->core_->receiver_gone = true;
        this->core_->items.clear();
    }

    // `nullopt` once every sender is gone and the queue is empty.
    contracts::Awaitable<std::optional<T>> recv() {
        co_return co_await this->until([&]() -> std::optional<std::optional<T>> {
            auto& core = *this->core_;
            if (!core.items.empty()) {
                std::optional<T> item(std::move(core.items.front()));
                core.items.pop_front();
                return item;
            }
            if (core.senders == 0) return std::optional<T>{};
            return std::nullopt;
        });
    }

    contracts::Awaitable<std::optional<T>> next() override { co_return co_await recv(); }
};

template <typename T>
[[nodiscard]] std::pair<UnboundedSender<T>, UnboundedReceiver<T>> unbounded() {
    auto core = std::make_shared<detail::UnboundedCore<T>>();
    return {UnboundedSender<T>(core), UnboundedReceiver<T>(core)};
}

// A source that may be absent: no source ends at once.
template <typename T>
class OptionalSource final : public Source<T> {
  public:
    OptionalSource() = default;
    explicit OptionalSource(std::unique_ptr<Source<T>> source) : source_(std::move(source)) {}

    contracts::Awaitable<std::optional<T>> next() override {
        if (!source_) co_return std::nullopt;
        co_return co_await source_->next();
    }

  private:
    std::unique_ptr<Source<T>> source_;
};

} // namespace loa::app_runtime
