#pragma once

// Private: `errno` values worded like Rust's `io::Error` display.

#include <cerrno>
#include <cstring>
#include <string>

#include "loa/contracts/harness.hpp"

namespace loa::harness::kit::detail {

[[nodiscard]] inline loa::Error os_error(int err) {
    const auto code = err == ENOENT ? loa::ErrorCode::not_found
                      : err == EACCES || err == EPERM ? loa::ErrorCode::permission_denied : loa::ErrorCode::io;
    return loa::Error(code, std::string(std::strerror(err)) + " (os error " + std::to_string(err) + ")");
}

[[nodiscard]] inline loa::contracts::AdapterError io_error(int err) { return loa::contracts::AdapterError::Io{os_error(err)}; }

} // namespace loa::harness::kit::detail
