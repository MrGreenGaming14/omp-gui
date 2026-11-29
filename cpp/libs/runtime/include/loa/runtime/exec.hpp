#pragma once

// Legacy name kept for libs/p2p (being rewritten); new code calls `fs::which` from fs.hpp.

#include "loa/runtime/fs.hpp"

namespace loa::runtime::exec {
using fs::which;
} // namespace loa::runtime::exec
