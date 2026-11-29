#pragma once

// Ordered omp RPC frames and sent prompts mapped to session DOM writes.
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "../kit.hpp"

namespace loa::harness::omp {

inline constexpr std::string_view COMMANDS = "available_commands_update";
inline constexpr std::string_view RENAME = "/rename";

struct Sent { std::string id; loa::contracts::Prompt prompt; };
struct Answered { std::string request; loa::contracts::Answer answer; };
using Json = loa::runtime::json::Value;
struct InputFrame { Json frame; };
using Input = std::variant<Sent, Answered, InputFrame>;

// Fixture lines: `{"$":"send","id","text"}`, `{"$":"answer","request","values","reason"?,"by"?}`
// or an omp frame.
[[nodiscard]] Input input_from_json(Json raw);

struct Reply {
    Json response; // the `extension_ui_response` frame
    std::optional<std::string> steer;
    friend bool operator==(const Reply&, const Reply&) = default;
};

class Mapper {
  public:
    explicit Mapper(loa::core::NodeId session);
    Mapper& titled(bool value);
    [[nodiscard]] loa::Result<std::vector<Reply>> apply(Input input, const loa::core::DomWriter& w);
    [[nodiscard]] loa::Result<std::optional<Reply>> answer(loa::core::NodeId decision,
        const loa::contracts::Answer& answer, const loa::core::DomWriter& w);
    [[nodiscard]] const kit::TurnLedger<std::string>& ledger() const { return ledger_; }
    kit::TurnLedger<std::string>& ledger_mut() { return ledger_; }
    [[nodiscard]] loa::contracts::SessionState state() const;
    [[nodiscard]] loa::core::NodeId session() const { return ledger_.session; }
    [[nodiscard]] bool take_rename();
    void rename_failed();
    void withdraw(std::string_view id);

  private:
    using NodeId = loa::core::NodeId;
    using Writer = loa::core::DomWriter;
    using Result = loa::Result<>;
    struct Open {
        std::optional<std::string> prompt;
        bool echo = false;
        std::unordered_map<std::string, NodeId> calls, messages, jobs, subagents, decisions, inputs;
        std::unordered_map<NodeId, Json> requests;
        std::unordered_map<std::uint32_t, std::string> blocks;
        std::unordered_map<std::string, std::string> text, input_text;
        std::unordered_set<NodeId> closed;
        std::optional<std::string> typed;
    };
    enum class Rename { Idle, Due, Sent, Done };
    [[nodiscard]] std::optional<NodeId> turn() const;
    loa::Result<NodeId> open_turn(const Writer& w);
    loa::Result<NodeId> ensure_turn(const Writer& w);
    Result finish(const Writer& w, loa::core::TurnStatus status);
    Result event(const Writer& w, const Json& f);
    Result assistant(const Writer& w, const Json& step, const std::optional<std::string>& id);
    Result ui(const Writer& w, const Json& request);
    Result answered(const Writer& w, NodeId decision, const loa::contracts::Answer& answer);
    [[nodiscard]] loa::Result<Reply> reply(NodeId decision, const loa::contracts::Answer& answer) const;
    [[nodiscard]] std::optional<Json> auto_reply(const Json& request);
    Result prompt_result(const Writer& w, const Json& result);
    Result unknown(const Writer& w, const Json& raw);
    Result ext(const Writer& w, std::string_view kind, const Json& raw);
    Result close(const Writer& w, NodeId node, loa::core::Value status);
    Result todos(const Writer& w, const Json& items);
    kit::TurnLedger<std::string> ledger_;
    Open open_;
    std::deque<std::pair<std::string, loa::contracts::Prompt>> queued_;
    std::vector<NodeId> turns_;
    std::unordered_map<std::string, NodeId> todos_;
    std::optional<std::string> current_message_;
    std::optional<Json> commands_;
    bool titled_ = false;
    Rename rename_ = Rename::Idle;
};

} // namespace loa::harness::omp
