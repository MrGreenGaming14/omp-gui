#pragma once

#if defined(_WIN32)

#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>

namespace loa::trust::detail {

[[nodiscard]] std::expected<void, std::string> store_private_windows(const std::filesystem::path& path,
                                                                     std::span<const std::uint8_t> secret);

} // namespace loa::trust::detail

#endif
