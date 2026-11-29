#pragma once

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "../kit.hpp"
#include "wire.hpp"

namespace loa::harness::omp2 {

inline constexpr std::string_view HANDLE_ATTR = "x-omp2-handle";

// Replicates omp2's DOM and projects it onto the app's.
class Omp2Mapper {
  public:
    explicit Omp2Mapper(core::NodeId root);
    Omp2Mapper(Omp2Mapper&&) noexcept;
    Omp2Mapper& operator=(Omp2Mapper&&) noexcept;
    ~Omp2Mapper();
    [[nodiscard]] static Omp2Mapper from_dom(const core::Dom& dom);
    [[nodiscard]] loa::Result<core::NodeId> begin(const core::DomWriter& w, const contracts::Prompt& prompt);
    [[nodiscard]] loa::Result<> finish(const core::DomWriter& w, core::TurnStatus status);
    loa::Result<std::vector<wire::Reply>> apply(wire::Input input, const core::DomWriter& w);
    loa::Result<std::optional<wire::Reply>> answer(core::NodeId decision, const contracts::Answer& answer,
                                                         const core::DomWriter& w);
    [[nodiscard]] const kit::TurnLedger<std::string>& ledger() const;
    kit::TurnLedger<std::string>& ledger_mut();

  private:
    struct Impl;
    explicit Omp2Mapper(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace loa::harness::omp2
