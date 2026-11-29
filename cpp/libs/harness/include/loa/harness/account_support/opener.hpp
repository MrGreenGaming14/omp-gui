#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "loa/contracts/account.hpp"

namespace loa::harness::account_support {

// Opens web URLs with the platform opener (`xdg-open`, `open`, or `rundll32
// url.dll,FileProtocolHandler`) without a shell; the opener is reaped on a background thread.
class SystemUrlOpener final : public loa::contracts::UrlOpener {
  public:
    enum class Os { Windows, Mac, Other };
    [[nodiscard]] static Os current_os() noexcept;
    // The URL is always one argument.
    [[nodiscard]] static std::pair<std::string_view, std::vector<std::string>> command_for(Os os, std::string_view url);
    [[nodiscard]] std::expected<void, std::string> open_url(std::string_view url) const override;
};

} // namespace loa::harness::account_support
