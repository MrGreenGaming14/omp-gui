#pragma once

#include <filesystem>
#include <memory>
#include <string_view>

#include "loa/contracts/harness.hpp"
#include "loa/harness/omp/launch.hpp"

namespace loa::harness::omp {

inline constexpr std::string_view HARNESS = "omp";

class OmpAdapter final : public loa::contracts::Adapter {
  public:
    explicit OmpAdapter(OmpAdapterConfig config) : config(std::move(config)) {}
    OmpAdapterConfig config;

    [[nodiscard]] std::string_view harness() const override { return HARNESS; }
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Availability> availability() const override;
    [[nodiscard]] loa::contracts::Capabilities capabilities() const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>>
    start(loa::contracts::SessionConfig config, std::shared_ptr<loa::core::PatchSink> sink) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>>
    resume(loa::contracts::SessionConfig config, const loa::core::Dom& dom,
           std::shared_ptr<loa::core::PatchSink> sink) const override;
    [[nodiscard]] loa::contracts::Awaitable<loa::contracts::Result<loa::contracts::SessionPtr>>
    fork(loa::contracts::SessionConfig config, const loa::core::Dom& dom,
         std::shared_ptr<loa::core::PatchSink> sink) const override;
    [[nodiscard]] loa::contracts::Result<> import(const std::filesystem::path& native,
                                                  loa::core::PatchSink& sink) const override;
    [[nodiscard]] loa::contracts::Result<> export_(const loa::core::Dom& dom,
                                                   const std::filesystem::path& out) const override;
};

} // namespace loa::harness::omp
