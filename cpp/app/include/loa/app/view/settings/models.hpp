#pragma once

// A harness login update as the sign in page's `loa::view::settings::models::LoginUpdate`.

#include "loa/contracts/account.hpp"
#include "loa/view/settings_models.hpp"

namespace loa::app::view::settings {

[[nodiscard]] ::loa::view::settings::models::LoginUpdate login_update_to_view(::loa::contracts::LoginUpdate update);

} // namespace loa::app::view::settings
