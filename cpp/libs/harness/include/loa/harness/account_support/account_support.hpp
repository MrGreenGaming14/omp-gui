#pragma once

#include <string_view>

#include "loa/contracts/account.hpp"
#include "loa/settings/models/error.hpp"

namespace loa::harness::account_support {

using loa::contracts::LoginKind;
using loa::contracts::SignInMethod;
using loa::contracts::SignInState;

// Not empty and free of whitespace and control characters.
[[nodiscard]] loa::settings::models::Result<> validate_model_name(std::string_view field, std::string_view name);
[[nodiscard]] loa::contracts::AdapterError account_error(const loa::settings::models::Error& error);

} // namespace loa::harness::account_support
