#pragma once

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/runtime/json.hpp"
#include "loa/harness/opencode/client.hpp"

namespace loa::harness::opencode {

inline constexpr std::string_view DEFAULT_URL = "http://127.0.0.1:4096";
inline constexpr std::chrono::seconds PROBE_TIMEOUT{2};

[[nodiscard]] std::vector<loa::contracts::HarnessModel> provider_models(const loa::runtime::json::Value& providers);

class OpenCodeAdapter final : public loa::contracts::Adapter {
  public:
    explicit OpenCodeAdapter(std::string base = std::string(DEFAULT_URL), std::optional<ServerAuth> auth = std::nullopt);
    [[nodiscard]] const std::string& base() const noexcept { return base_; }
    [[nodiscard]] std::string_view harness() const override { return "opencode"; }
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Availability> availability() const override;
    [[nodiscard]] loa::contracts::Capabilities capabilities() const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>> start(
        loa::contracts::SessionConfig config, std::shared_ptr<loa::core::PatchSink> sink) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>> resume(
        loa::contracts::SessionConfig config, const loa::core::Dom& dom, std::shared_ptr<loa::core::PatchSink> sink) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>> fork(
        loa::contracts::SessionConfig config, const loa::core::Dom& dom, std::shared_ptr<loa::core::PatchSink> sink) const override;
    [[nodiscard]] loa::contracts::Result<> import(const std::filesystem::path& path, loa::core::PatchSink& sink) const override;
    [[nodiscard]] loa::contracts::Result<> export_(const loa::core::Dom& dom, const std::filesystem::path& path) const override;

  private:
    std::string base_;
    std::optional<ServerAuth> auth_;
};

void register_factory();

} // namespace loa::harness::opencode

namespace loa::harness {
using opencode::OpenCodeAdapter;
} // namespace loa::harness
