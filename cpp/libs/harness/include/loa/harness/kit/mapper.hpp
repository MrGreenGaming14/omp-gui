#pragma once

// `EventMapper` turns decoded harness events into DOM writes and replies; `StateWatch`
// publishes the session state to coroutines.

#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <vector>

#include "loa/contracts/async.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/core/sink.hpp"
#include "loa/core/writer.hpp"
#include "loa/harness/kit/ledger.hpp"

namespace loa::harness::kit {

using loa::contracts::Awaitable;

// Pure protocol-to-DOM translation of one harness. `Reply` is what the mapper needs sent
// back (auto-approvals, decision answers).
template <typename Ev, typename Rep>
class EventMapper {
  public:
    using Event = Ev;
    using Reply = Rep;

    virtual ~EventMapper() = default;
    virtual loa::contracts::Result<std::vector<Reply>> apply(Event ev, const loa::core::DomWriter& w) = 0;
    // The reply answering `decision`; `nullopt` when the harness needs none.
    virtual loa::contracts::Result<std::optional<Reply>> answer(loa::core::NodeId decision,
                                                                const loa::contracts::Answer& answer,
                                                                const loa::core::DomWriter& w) = 0;
    [[nodiscard]] virtual const TurnLedger<std::string>& ledger() const = 0;
    virtual TurnLedger<std::string>& ledger_mut() = 0;
};

class StateWatch {
  public:
    explicit StateWatch(loa::contracts::SessionState initial);
    ~StateWatch();

    [[nodiscard]] loa::contracts::SessionState get() const;
    void set(loa::contracts::SessionState state);
    // Resolves with the first state that is `Idle` or `Closed`.
    [[nodiscard]] Awaitable<loa::contracts::SessionState> wait_settled() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Why a prompt can't start now: `Closed`, then `Busy` unless idle; `nullopt` when it can.
[[nodiscard]] std::optional<loa::contracts::AdapterError> admit(bool closed, bool idle);
[[nodiscard]] inline std::optional<loa::contracts::AdapterError> admit(loa::contracts::SessionState state) {
    return admit(state == loa::contracts::SessionState::Closed, state == loa::contracts::SessionState::Idle);
}

// The `wait_idle` result for a settled state: ok when `Idle`, `Closed` otherwise.
[[nodiscard]] loa::contracts::Result<> settled(loa::contracts::SessionState state);

} // namespace loa::harness::kit
