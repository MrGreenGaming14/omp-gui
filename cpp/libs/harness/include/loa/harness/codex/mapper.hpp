#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/core/writer.hpp"
#include "loa/harness/kit/ledger.hpp"
#include "loa/runtime/json.hpp"

namespace loa::harness::codex {

using Json = loa::runtime::json::Value;

// A server request response, or a host tool invocation delegated to the session.
struct Reply {
    enum class Kind { Result, Error, HostTool } kind = Kind::Result;
    Json id;
    Json result;
    std::int64_t code = 0;
    std::string message;
    std::string tool;
    std::string arguments;
};

class Mapper {
    template <typename T = void> using R = loa::contracts::Result<T>;
    using W = loa::core::DomWriter;
    using NodeId = loa::core::NodeId;

  public:
    static R<Mapper> start(const loa::contracts::SessionConfig& config, std::string_view thread_id,
                           std::optional<std::string_view> model, const W& w);
    static R<Mapper> attach(const loa::core::Dom& dom, const W& w);

    [[nodiscard]] loa::contracts::SessionState state() const { return ledger_.state(); }
    [[nodiscard]] std::optional<std::string_view> turn_id() const { return turn_id_; }
    [[nodiscard]] std::optional<std::string_view> model() const { return model_; }

    R<> begin_turn(const loa::contracts::Prompt& prompt, const W& w);
    R<> turn_accepted(std::string_view id, const W& w);
    R<> turn_rejected(std::string_view message, const W& w);
    R<> process_exited(std::string_view detail, const W& w);
    R<> set_model(std::string_view model, const W& w);
    R<> set_effort(std::string_view effort, const W& w);
    R<> set_mode(loa::core::SessionMode mode, const W& w);
    R<std::optional<Reply>> handle(std::optional<Json> id, std::string_view method, const Json& params, const W& w);
    R<std::optional<Reply>> answer(NodeId decision, const loa::contracts::Answer& answer, const W& w);

  private:
    enum class Kind { Message, Thinking, Call, User };
    struct Item {
        NodeId node;
        Kind kind;
        std::size_t streamed = 0;
        std::optional<NodeId> result;
        std::size_t result_streamed = 0;
        std::string diff;
    };
    enum class PendingKind { Command, FileChange, Question, Form, Url, Permissions };
    struct Pending {
        Json rpc_id;
        PendingKind kind;
        bool session_option = false;
        std::string group;
        std::string question;
        Json permissions;
    };
    struct InputGroup {
        Json rpc_id;
        std::size_t waiting;
        loa::runtime::json::Object answers;
    };

    Mapper(NodeId session, std::optional<std::string> model) : ledger_(session), model_(std::move(model)) {}
    R<NodeId> ensure_turn(std::optional<std::string_view> id, const W& w);
    R<> opened(NodeId node, std::optional<std::string_view> id, bool prompted, const W& w);
    R<> end_turn(loa::core::TurnStatus status, const W& w);
    R<NodeId> message_item(std::optional<std::string_view> turn, std::string_view id, Kind kind, std::string_view type, const W& w);
    void track(std::string_view id, NodeId node, Kind kind);
    R<> item(const Json& params, bool started, const W& w);
    R<bool> start_call(std::optional<std::string_view> turn, const Json& item, const W& w);
    R<> finish_call(std::string_view id, const Json& item, const W& w);
    R<> agent_jobs(NodeId call, const Json& item, const W& w);
    R<> text_delta(const Json& params, Kind kind, std::string_view type, const W& w);
    R<> output_delta(const Json& params, const W& w);
    R<> plan_updated(const Json& params, const W& w);
    R<> turn_completed(const Json& turn, const W& w);
    R<> request_cleared(const Json& id, const W& w);
    R<> unwait(NodeId decision, const W& w);
    void forget(NodeId decision);
    R<std::pair<NodeId, std::optional<NodeId>>> decision_target(const Json& params, const W& w);
    R<> decide(const Json& id, const Json& params, loa::core::DecisionKind kind, loa::core::Attrs attrs, std::string text,
               Pending pending, const W& w);
    R<std::optional<Reply>> approval(Json id, const Json& params, std::string title, std::string body, Pending pending, const W& w);

    loa::harness::kit::TurnLedger<std::string> ledger_;
    std::optional<std::string> model_;
    std::vector<NodeId> turns_;
    std::size_t covered_ = 0;
    std::optional<std::string> turn_id_;
    bool prompted_ = false;
    std::unordered_map<std::string, Item> items_;
    std::optional<std::array<std::int64_t, 4>> usage_;
    std::vector<NodeId> todos_;
    std::unordered_map<std::string, NodeId> jobs_;
    std::unordered_map<NodeId, Pending> decisions_;
    std::unordered_map<std::string, InputGroup> groups_;
};

} // namespace loa::harness::codex
