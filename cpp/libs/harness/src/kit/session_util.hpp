#pragma once

// Private: session glue shared by the adapters (state guards, mapped state, attachments,
// `provider/model` selectors).

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "loa/contracts/harness.hpp"
#include "loa/core/sink.hpp"
#include "loa/core/writer.hpp"
#include "loa/harness/kit/mapper.hpp"

namespace loa::harness::kit {

// The file's bytes in standard base64; `nullopt` when it can't be opened.
[[nodiscard]] std::optional<std::string> read_base64(const std::filesystem::path& path);

// `provider/model` split at the first `/`; `nullopt` without one.
[[nodiscard]] std::optional<std::pair<std::string, std::string>> split_model(std::string_view model);

// A mapper with its sink and published state behind one lock.
template <typename M>
struct MappedState {
    mutable std::mutex mutex;
    mutable M mapper;
    std::shared_ptr<loa::core::PatchSink> sink;
    mutable StateWatch state;

    MappedState(M m, std::shared_ptr<loa::core::PatchSink> s)
        : mapper(std::move(m)), sink(std::move(s)), state(mapper.ledger().state()) {}

    // Runs `f` on the mapper under its lock and publishes the state after.
    template <typename T, typename F>
    loa::contracts::Result<T> with(F&& f) const {
        std::scoped_lock lock(mutex);
        loa::contracts::Result<T> result = f(mapper, loa::core::DomWriter(*sink));
        state.set(mapper.ledger().state());
        return result;
    }
};

} // namespace loa::harness::kit
