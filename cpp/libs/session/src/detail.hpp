#pragma once

// Helpers shared by the session sources; not part of the public API.

#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <type_traits>
#include <utility>

#include "loa/core/sink.hpp"
#include "loa/core/value.hpp"
#include "loa/session/error.hpp"

namespace loa::session::detail {

[[nodiscard]] core::Attrs attrs(std::initializer_list<std::pair<std::string_view, core::Value>> pairs);
// `seq` as an `Int`, saturated at `i64::MAX`.
[[nodiscard]] core::Value seq_value(std::uint64_t seq);
[[nodiscard]] Result<core::Patch> commit(core::PatchSink& sink, core::Draft draft);

// Internal failures unwind as `Raised` to a `guard` at the public boundary.
struct Raised {
    Error error;
};

[[noreturn]] inline void raise(Error e) { throw Raised{std::move(e)}; }

// The value of `r`; its error, as the session `Error` it displays as, is raised.
template <class T, class E>
T take(std::expected<T, E> r) {
    if (!r) {
        if constexpr (std::is_same_v<E, Error>) raise(std::move(r.error()));
        else if constexpr (std::is_same_v<E, bus::JournalError>) raise(Error::journal(r.error()));
        else if constexpr (std::is_same_v<E, bus::BusError>) raise(Error::bus(r.error()));
        else if constexpr (std::is_same_v<E, core::CommitError>) raise(Error::commit(r.error()));
        else raise(Error::adapter(std::move(r.error())));
    }
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}

template <class F>
auto guard(F&& f) -> Result<std::invoke_result_t<F>> {
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<F>>) {
            f();
            return {};
        } else {
            return f();
        }
    } catch (Raised& r) {
        return std::unexpected(std::move(r.error));
    }
}

[[nodiscard]] constexpr bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

[[nodiscard]] constexpr std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && is_space(text.front())) text.remove_prefix(1);
    while (!text.empty() && is_space(text.back())) text.remove_suffix(1);
    return text;
}

} // namespace loa::session::detail
