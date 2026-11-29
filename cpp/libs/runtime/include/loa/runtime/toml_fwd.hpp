#pragma once

// Forward declarations of the toml++ types public headers name. toml++'s own
// `<toml++/impl/forward_declarations.hpp>` costs ~68k preprocessed lines per TU; TUs that use
// the types include `<toml++/toml.hpp>` themselves. The namespace matches toml++ 3.x
// (`toml::v3`, the ABI namespace symbols are mangled with).

namespace toml {
inline namespace v3 {
class table;
} // namespace v3
} // namespace toml
