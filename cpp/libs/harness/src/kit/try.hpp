#pragma once

// Private: early-return error propagation for `std::expected` results, and `Attrs` literals.

#include <expected>
#include <initializer_list>
#include <string_view>
#include <utility>

#include "loa/contracts/harness.hpp"
#include "loa/core/writer.hpp"

namespace loa::harness::kit {

inline loa::contracts::AdapterError commit_error(loa::core::CommitError e) {
    return loa::contracts::AdapterError::Commit{std::move(e)};
}
inline loa::contracts::AdapterError commit_error(loa::contracts::AdapterError e) { return e; }

// `Attrs` from `(name, value)` pairs.
inline loa::core::Attrs attrs_of(std::initializer_list<std::pair<std::string_view, loa::core::Value>> pairs) {
    return loa::core::into_attrs(pairs);
}

} // namespace loa::harness::kit

// `auto var = expr;`, returning its error (mapped by `conv`) when it holds none.
#define LOA_BIND_AS(var, conv, ...)                                                                  \
    auto var = (__VA_ARGS__);                                                                        \
    if (!var) return std::unexpected(conv(std::move(var).error()))
#define LOA_BIND(var, ...) LOA_BIND_AS(var, , __VA_ARGS__)
#define LOA_COMMIT(var, ...) LOA_BIND_AS(var, ::loa::harness::kit::commit_error, __VA_ARGS__)

// Evaluates `expr`, returning its error (mapped by `conv`) on failure.
#define LOA_CHECK_AS(conv, ...)                                                                        \
    do {                                                                                             \
        if (auto loa_r_ = (__VA_ARGS__); !loa_r_) return std::unexpected(conv(std::move(loa_r_).error())); \
    } while (false)
#define LOA_CHECK(...) LOA_CHECK_AS(, __VA_ARGS__)
#define LOA_CHECK_COMMIT(...) LOA_CHECK_AS(::loa::harness::kit::commit_error, __VA_ARGS__)
