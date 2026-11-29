#pragma once

// omp2 RPC v1 adapter: one child per session; `patch@1` notifications drive the app DOM.

#include <array>
#include <filesystem>
#include <memory>
#include <string_view>

#include "loa/contracts/harness.hpp"
#include "loa/harness/omp2/mapper.hpp"

namespace loa::harness::omp2 {

inline constexpr std::string_view HARNESS = "omp2";
inline constexpr std::string_view EXECUTABLE = "omp";
inline constexpr std::array<std::string_view, 6> THINKING_LEVELS{"off", "minimal", "low", "medium", "high", "xhigh"};

class Omp2Adapter final : public loa::contracts::Adapter {
  public:
    explicit Omp2Adapter(std::filesystem::path executable = EXECUTABLE) : executable_(std::move(executable)) {}
    [[nodiscard]] static Omp2Adapter with_executable(std::filesystem::path executable) { return Omp2Adapter(std::move(executable)); }

    [[nodiscard]] std::string_view harness() const override { return HARNESS; }
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Availability> availability() const override;
    [[nodiscard]] loa::contracts::Capabilities capabilities() const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>> start(
        loa::contracts::SessionConfig config, std::shared_ptr<loa::core::PatchSink> sink) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>> resume(
        loa::contracts::SessionConfig config, const loa::core::Dom& dom, std::shared_ptr<loa::core::PatchSink> sink) const override;

  private:
    std::filesystem::path executable_;
};

} // namespace loa::harness::omp2

namespace loa::harness {
using omp2::Omp2Adapter;
using omp2::Omp2Mapper;
} // namespace loa::harness
