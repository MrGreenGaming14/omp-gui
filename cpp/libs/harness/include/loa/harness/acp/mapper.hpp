#pragma once

// ACP traffic as session DOM writes: chunks become messages, tool calls `<call>`s, plans
// `<todo>`s, permission requests approval `<decision>`s; anything else `<ext harness="acp">`.

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "loa/harness/kit/mapper.hpp"
#include "loa/runtime/json.hpp"

namespace loa::harness::acp {

using Json = loa::runtime::json::Value;

inline constexpr std::string_view X_MODE = "x-acp-mode";
inline constexpr std::string_view X_AGENT = "x-acp-agent";

// What the session feeds the `AcpMapper`.
namespace input {
// The user's prompt, sent as `session/prompt` request `id`; opens the turn.
struct Prompt { std::string id; loa::contracts::Prompt prompt; };
// The agent's response to request `id`; the error holds the failure.
struct Response { std::string id; std::expected<Json, std::string> result; };
// `session/load` request `id` replays history the DOM already has.
struct Load { std::string id; };
struct Interrupt {};
// The agent is gone; `shutdown` when the app closed it.
struct Closed { bool shutdown = false; };
// The params of a `session/update`.
struct Update { Json params; };
struct Permission { Json id; Json params; };
struct Answer { Json request; loa::contracts::Answer answer; };
} // namespace input
using Input = std::variant<input::Prompt, input::Response, input::Load, input::Interrupt, input::Closed, input::Update,
                           input::Permission, input::Answer>;

// A fixture line: `{"$":"send"|"result"|"interrupt"|"closed"|"load"|"loaded"|"answer",…}` or
// a JSON-RPC message from the agent. The prompt is request `1`, the load `99`.
[[nodiscard]] Input decode_fixture(Json raw);

namespace reply {
struct Respond { Json id; Json result; friend bool operator==(const Respond&, const Respond&) = default; };
// A JSON-RPC "invalid params" error.
struct Reject { Json id; std::string message; friend bool operator==(const Reject&, const Reject&) = default; };
// `session/cancel`.
struct Cancel { friend bool operator==(const Cancel&, const Cancel&) = default; };
} // namespace reply
using Reply = std::variant<reply::Respond, reply::Reject, reply::Cancel>;

class AcpMapper final : public kit::EventMapper<Input, Reply> {
  public:
    // Writes under the `<session>` `root`; assistant messages carry `model`.
    AcpMapper(core::NodeId root, std::optional<std::string> model);
    AcpMapper(AcpMapper&&) noexcept;
    ~AcpMapper() override;

    contracts::Result<std::vector<Reply>> apply(Input input, const core::DomWriter& w) override;
    contracts::Result<std::optional<Reply>> answer(core::NodeId decision, const contracts::Answer& answer,
                                                   const core::DomWriter& w) override;
    [[nodiscard]] const kit::TurnLedger<std::string>& ledger() const override;
    kit::TurnLedger<std::string>& ledger_mut() override;

    // Takes over the todos and mode a resumed session already has.
    void adopt(const core::Dom& dom);
    [[nodiscard]] core::NodeId root() const { return ledger().session; }
    std::expected<void, core::CommitError> set_native(const core::DomWriter& w, std::string_view id);
    // Names the agent session updates are matched against.
    void adopt_native(std::string_view id);
    std::expected<void, core::CommitError> model_changed(const core::DomWriter& w, std::string_view model);
    [[nodiscard]] std::optional<std::string_view> mode_id() const;
    std::expected<void, core::CommitError> mode_changed(const core::DomWriter& w, std::string_view mode_id);

    struct Impl;

  private:
    std::unique_ptr<Impl> impl_;
};

} // namespace loa::harness::acp
