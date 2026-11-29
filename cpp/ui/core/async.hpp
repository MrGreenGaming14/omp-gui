#pragma once

// Background work for the GUI. `async` runs a blocking job on the global thread pool; `spawn` runs a
// library coroutine on the app's executor. Either posts its result back to the GUI thread and drops it
// when `owner` is gone.

#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

#include <asio/awaitable.hpp>
#include <asio/any_io_executor.hpp>

#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>
#include <QThreadPool>

#include "loa/runtime/executor.hpp"

namespace loa::ui {

// Runs `then` on the GUI thread unless `owner` is gone by then.
inline void post(QObject* owner, std::function<void()> then) {
    QMetaObject::invokeMethod(QCoreApplication::instance(), [guard = QPointer<QObject>(owner), then = std::move(then)] {
        if (guard) then();
    }, Qt::QueuedConnection);
}

template <class Job, class Then>
void async(QObject* owner, Job job, Then then) {
    using R = std::invoke_result_t<Job&>;
    auto state = std::make_shared<std::pair<Job, Then>>(std::move(job), std::move(then));
    QThreadPool::globalInstance()->start([owner = QPointer<QObject>(owner), state] {
        if constexpr (std::is_void_v<R>) {
            state->first();
            post(owner.data(), [state] { state->second(); });
        } else {
            auto result = std::make_shared<R>(state->first());
            post(owner.data(), [state, result] { state->second(std::move(*result)); });
        }
    });
}

// Starts `task` on the app's executor; `done` runs on the GUI thread once it finished (defined by
// `Application`).
void run_task(runtime::Task task, std::function<void()> done);
// The app's executor (defined by `Application`).
[[nodiscard]] runtime::Executor& executor();

template <class T, class Then>
void spawn(QObject* owner, asio::awaitable<T, asio::any_io_executor> work, Then then) {
    auto box = std::make_shared<std::optional<T>>();
    auto task = [](asio::awaitable<T, asio::any_io_executor> w, std::shared_ptr<std::optional<T>> out) -> runtime::Task {
        out->emplace(co_await std::move(w));
    }(std::move(work), box);
    run_task(std::move(task), [owner = QPointer<QObject>(owner), box, then = std::move(then)]() mutable {
        if (owner && *box) then(std::move(**box));
    });
}

} // namespace loa::ui
