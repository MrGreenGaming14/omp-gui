#pragma once

// omp2 (oh-my-pi `omp2` branch, commit 2f92f3b5) speaks RPC v1 frames (`type`) plus `patch@1`,
// `stream@1` and `snapshot@1` DOM records (`kind`); `set_dom_subscription` is assumed: omp2's
// public RPC stream carries no DOM yet.

#include <memory>
#include <optional>
#include <string_view>

#include "../kit.hpp"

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
    // One stdout line; `Errc::parse` when it is neither a DOM record nor a frame, `Errc::protocol`
    // when it doesn't fit the replicated DOM.
    loa::Result<> apply(const Json& msg, const core::DomWriter& w);
    // The frame answering `decision`: `{"type":"approve",…}` or `{"type":"extension_ui_response",…}`.
    loa::Result<std::optional<Json>> answer(core::NodeId decision, const contracts::Answer& answer, const core::DomWriter& w);
    [[nodiscard]] const kit::TurnLedger<std::string>& ledger() const;
    kit::TurnLedger<std::string>& ledger_mut();

  private:
    struct Impl;
    explicit Omp2Mapper(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace loa::harness::omp2
