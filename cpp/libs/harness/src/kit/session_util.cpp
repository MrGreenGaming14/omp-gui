#include "session_util.hpp"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <span>

#include "loa/core/base64.hpp"

namespace loa::harness::kit {

using loa::contracts::AdapterError;

std::optional<AdapterError> admit(bool closed, bool idle) {
    if (closed) return AdapterError(AdapterError::Closed{});
    if (!idle) return AdapterError(AdapterError::Busy{});
    return std::nullopt;
}

loa::contracts::Result<> settled(loa::contracts::SessionState state) {
    if (state == loa::contracts::SessionState::Idle) return {};
    return std::unexpected(AdapterError(AdapterError::Closed{}));
}

std::optional<std::string> read_base64(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    const std::string bytes(std::istreambuf_iterator<char>{file}, {});
    return loa::core::base64::encode(std::span(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

std::optional<std::pair<std::string, std::string>> split_model(std::string_view model) {
    const auto slash = model.find('/');
    if (slash == std::string_view::npos) return std::nullopt;
    return std::pair{std::string(model.substr(0, slash)), std::string(model.substr(slash + 1))};
}

} // namespace loa::harness::kit
