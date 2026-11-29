#pragma once

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "loa/harness/kit/mapper.hpp"
#include "loa/harness/omp2/wire.hpp"

namespace loa::harness::omp2 {

inline constexpr std::string_view HANDLE_ATTR = "x-omp2-handle";

// Replicates omp2's DOM and projects it onto the app's.
class Omp2Mapper final : public kit::EventMapper<wire::Input, wire::Reply> {
  public:
    explicit Omp2Mapper(core::NodeId root);
    Omp2Mapper(Omp2Mapper&&) noexcept;
    Omp2Mapper& operator=(Omp2Mapper&&) noexcept;
    ~Omp2Mapper() override;
    [[nodiscard]] static Omp2Mapper from_dom(const core::Dom& dom);
    [[nodiscard]] contracts::Result<core::NodeId> begin(const core::DomWriter& w, const contracts::Prompt& prompt);
    [[nodiscard]] contracts::Result<> finish(const core::DomWriter& w, core::TurnStatus status);
    contracts::Result<std::vector<wire::Reply>> apply(wire::Input input, const core::DomWriter& w) override;
    contracts::Result<std::optional<wire::Reply>> answer(core::NodeId decision, const contracts::Answer& answer,
                                                         const core::DomWriter& w) override;
    [[nodiscard]] const kit::TurnLedger<std::string>& ledger() const override;
    kit::TurnLedger<std::string>& ledger_mut() override;

  private:
    struct Impl;
    explicit Omp2Mapper(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace loa::harness::omp2
