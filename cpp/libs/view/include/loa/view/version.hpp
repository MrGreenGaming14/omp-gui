#pragma once

// Presentation API between the app and the UI modules, versioned by `VERSION` and
// snapshotted in `cpp/libs/view/api.txt` (major bump for removals and changes, minor for additions).

#include <string_view>

namespace loa::view {

inline constexpr std::string_view VERSION = "6.1.0";

} // namespace loa::view

// A plain value with member-wise equality: `LOA_VIEW_RECORD(Name, std::string a; int b = 0)`.
#define LOA_VIEW_RECORD(Name, ...)                                                                                    \
    struct Name {                                                                                                     \
        __VA_OPT__(__VA_ARGS__;)                                                                                      \
        friend bool operator==(const Name&, const Name&) = default;                                                   \
    }
