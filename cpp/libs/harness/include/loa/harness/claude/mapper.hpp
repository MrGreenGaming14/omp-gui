#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/core/writer.hpp"
#include "loa/harness/kit/ledger.hpp"
#include "loa/harness/kit/rpc.hpp"

namespace loa::harness::claude {

inline constexpr std::string_view UUID_ATTR = "x-claude-uuid";
using Json = kit::Json;

struct Write { Json value; friend bool operator==(const Write&, const Write&) = default; };
struct Mcp {
    std::string request_id;
    std::string server;
    Json message;
    friend bool operator==(const Mcp&, const Mcp&) = default;
};
using Output = std::variant<Write, Mcp>;

[[nodiscard]] Json control_response(std::string_view request_id, std::expected<Json, std::string> outcome);

class Mapper {
    template <typename T = void> using R = loa::contracts::Result<T>;
    using NodeId = loa::core::NodeId;
    using Sink = std::shared_ptr<loa::core::PatchSink>;

  public:
    [[nodiscard]] static R<Mapper> create(Sink sink, const loa::contracts::SessionConfig& config);
    [[nodiscard]] static R<Mapper> attach(Sink sink, const loa::core::Dom& dom);
    [[nodiscard]] loa::contracts::SessionState state() const { return ledger_.state(); }
    [[nodiscard]] const std::optional<std::string>& native_id() const { return native_id_; }
    [[nodiscard]] bool turn_open() const { return ledger_.turn() != nullptr; }
    [[nodiscard]] R<NodeId> open_turn(std::string_view text, std::string_view by, std::string_view uuid);
    [[nodiscard]] R<std::optional<Output>> handle(Json raw);
    [[nodiscard]] R<> interrupt();
    [[nodiscard]] R<> exited();
    [[nodiscard]] R<std::optional<Json>> answer(NodeId decision, const loa::contracts::Answer& answer);
    [[nodiscard]] R<> record_model(std::string_view model);
    [[nodiscard]] R<> record_mode(loa::core::SessionMode mode);

  private:
    using Key = std::string;
    struct StreamBlock { std::string kind; NodeId node; NodeId target; bool streamed = false; };
    struct Streaming {
        std::string message_id;
        std::optional<std::string> model;
        std::vector<std::optional<StreamBlock>> blocks;
        std::size_t finalized = 0;
    };
    struct Call { NodeId node; std::optional<NodeId> job; };
    struct Pending {
        std::string request_id;
        loa::core::DecisionKind kind;
        std::string tool;
        Json input;
        std::optional<Json> suggestions;
        std::vector<std::pair<NodeId, std::optional<loa::contracts::Answer>>> decisions;
    };

    Mapper(Sink sink, NodeId root, std::optional<std::string> native_id, std::optional<std::string> model,
           std::optional<loa::core::SessionMode> mode)
        : sink_(std::move(sink)), ledger_(root), native_id_(std::move(native_id)), model_(std::move(model)), mode_(mode) {}
    [[nodiscard]] loa::core::DomWriter w() const { return loa::core::DomWriter(*sink_); }
    [[nodiscard]] std::optional<NodeId> turn() const {
        auto t = ledger_.turn();
        return t ? std::optional(t->node) : std::nullopt;
    }
    [[nodiscard]] R<NodeId> begin_turn(std::string_view id);
    [[nodiscard]] R<std::optional<NodeId>> current_turn();
    [[nodiscard]] R<> end_turn(loa::core::TurnStatus status);
    [[nodiscard]] R<> on_system(const Json& raw);
    [[nodiscard]] R<> on_task_started(std::string_view task, const Json& raw);
    [[nodiscard]] R<> end_task(const std::string* task, loa::core::JobStatus status, const std::string* summary);
    [[nodiscard]] R<> on_stream(const Json& event);
    [[nodiscard]] R<StreamBlock> open_message(NodeId turn, std::string_view kind, const std::optional<std::string>& model,
                                              std::string_view text);
    [[nodiscard]] R<> finish_message(NodeId node);
    [[nodiscard]] R<StreamBlock> open_call(NodeId turn, std::string_view id, std::string_view tool, std::string_view input);
    [[nodiscard]] R<> complete_call(NodeId call, const Json& block, const std::string* uuid);
    [[nodiscard]] R<> on_assistant(const Json& raw);
    [[nodiscard]] std::optional<StreamBlock> next_streamed(std::string_view id, std::string_view kind);
    [[nodiscard]] R<> on_user(const Json& raw);
    [[nodiscard]] R<> on_tool_result(const Json& block, const std::string* uuid);
    [[nodiscard]] R<> on_result(const Json& raw);
    [[nodiscard]] R<std::optional<Output>> on_control(const Json& raw);
    [[nodiscard]] R<std::optional<Output>> on_can_use_tool(std::string_view request_id, const Json& request);
    [[nodiscard]] R<> on_cancel(std::string_view request_id);
    [[nodiscard]] R<> resume_turn();
    [[nodiscard]] R<> ext(std::string_view kind, const Json& raw);
    [[nodiscard]] static Json permission_response(const Pending& pending);

    Sink sink_;
    kit::TurnLedger<Key> ledger_;
    std::optional<std::string> native_id_;
    std::optional<std::string> model_;
    std::optional<loa::core::SessionMode> mode_;
    std::optional<Streaming> stream_;
    std::unordered_map<std::string, Call> calls_;
    std::unordered_map<std::string, NodeId> jobs_;
    std::vector<Pending> pending_;
    std::vector<NodeId> uncompacted_;
    std::optional<NodeId> open_compaction_;
    unsigned draining_ = 0;
};

} // namespace loa::harness::claude
