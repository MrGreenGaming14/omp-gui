#pragma once

// OpenCode server events (and export files) onto the session DOM: a `<turn>` per user message,
// text/reasoning parts as `<message>`, tool parts as `<call>` (task child sessions as `<job>`),
// other parts and assistant info as `<ext>`, permissions/questions as `<decision>`, todos and
// summaries as `<todo>`/`<compaction>`. Unmodelled native fields stay as JSON in `x-oc`.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/harness/kit/ledger.hpp"
#include "loa/harness/kit/mapper.hpp"
#include "loa/harness/opencode/event.hpp"
#include "loa/runtime/json.hpp"

namespace loa::harness::opencode {

inline constexpr std::string_view HARNESS = "opencode";

struct RootInfo {
    std::string session_id, node;
    std::optional<std::string> cwd, project, model, model_role, effort;
    std::optional<loa::core::SessionMode> mode;
    // The native session object.
    json::Value native;
};

// `POST path` with `body`.
struct Reply {
    std::string path;
    std::optional<json::Value> body;
    friend bool operator==(const Reply&, const Reply&) = default;
};

// One native session (and its subagent children) onto one DOM.
class Mapper final : public kit::EventMapper<Event, Reply> {
  public:
    using NodeId = loa::core::NodeId;
    using Result = loa::contracts::Result<>;

    [[nodiscard]] static loa::contracts::Result<Mapper> start(const loa::core::DomWriter& w, RootInfo info);
    // Rebuilds the mapper's view of a session from its DOM (resume, fork).
    [[nodiscard]] static loa::contracts::Result<Mapper> from_dom(const loa::core::Dom& dom);

    [[nodiscard]] NodeId root() const { return root_; }
    [[nodiscard]] const std::string& native_id() const { return native_id_; }
    // After a native fork.
    [[nodiscard]] Result set_native_id(const loa::core::DomWriter& w, std::string_view id);
    // `provider/model` of the latest assistant message or selection.
    [[nodiscard]] const std::optional<std::string>& model() const { return model_; }
    [[nodiscard]] Result set_model(const loa::core::DomWriter& w, std::string_view model);
    [[nodiscard]] loa::contracts::SessionState state() const { return ledger_.state(); }

    // The `<turn>` and user `<message>` of a prompt sent as native message `message_id`.
    [[nodiscard]] loa::contracts::Result<NodeId> begin_turn(const loa::core::DomWriter& w, std::string_view message_id,
                                                            std::string_view text, std::string_view by);
    [[nodiscard]] Result fail_turn(const loa::core::DomWriter& w, NodeId turn, std::string_view message);
    [[nodiscard]] Result cancel_turn(const loa::core::DomWriter& w);
    // An import reached the end of the file.
    [[nodiscard]] Result finish(const loa::core::DomWriter& w);
    [[nodiscard]] Result apply_event(const loa::core::DomWriter& w, const Event& event);
    [[nodiscard]] Result message_updated(const loa::core::DomWriter& w, const json::Value& info);
    [[nodiscard]] Result part_updated(const loa::core::DomWriter& w, const json::Value& part);
    // The request answering `decision`; `nullopt` while other questions of the request still wait.
    [[nodiscard]] loa::contracts::Result<std::optional<Reply>> plan_reply(NodeId decision,
                                                                          const loa::contracts::Answer& answer) const;
    [[nodiscard]] Result record_answer(const loa::core::DomWriter& w, NodeId decision, const loa::contracts::Answer& answer);

    loa::contracts::Result<std::vector<Reply>> apply(Event ev, const loa::core::DomWriter& w) override;
    loa::contracts::Result<std::optional<Reply>> answer(NodeId decision, const loa::contracts::Answer& answer,
                                                        const loa::core::DomWriter& w) override;
    [[nodiscard]] const kit::TurnLedger<std::string>& ledger() const override { return ledger_; }
    kit::TurnLedger<std::string>& ledger_mut() override { return ledger_; }

  private:
    struct Usage {
        std::int64_t input = 0, output = 0, reasoning = 0, cache_read = 0, cache_write = 0;
        double cost = 0;
    };
    struct TurnState {
        std::map<std::string, Usage> steps;
        bool error = false, aborted = false;
        std::int64_t last_ts = 0;
        std::optional<std::string> model;
    };
    struct Msg {
        NodeId turn;
        bool user = false;
        std::optional<NodeId> ext;
        std::string oc;
        std::optional<std::string> model;
        bool summary = false, compacted = false;
    };
    struct Call {
        NodeId node, input;
        std::string input_text;
        std::optional<std::pair<NodeId, std::string>> result;
        loa::core::CallStatus status;
        std::optional<std::string> title;
        std::optional<std::int64_t> started, ended;
        std::optional<NodeId> job;
    };
    struct TextPart {
        NodeId node;
        std::string text;
        loa::core::MessageStatus status;
    };
    struct ExtPart {
        NodeId node;
        std::string text;
    };
    struct Part {
        NodeId turn;
        std::string message, oc;
        std::variant<TextPart, Call, ExtPart> kind;
        [[nodiscard]] NodeId node() const;
    };
    struct Owner {
        NodeId turn;
        bool user;
        std::optional<std::string> model;
    };
    struct Pending {
        std::string request_id;
        bool question = false;
        std::size_t index = 0, count = 0;
        std::optional<NodeId> turn;
        bool waiting = true;
        std::optional<std::vector<std::string>> answer;
    };
    struct Child {
        std::optional<NodeId> job, call;
        // Set while the job runs; routes the child's decisions.
        std::optional<NodeId> turn;
    };
    struct ToolState;
    struct Place {
        NodeId parent;
        std::optional<NodeId> call, turn;
    };

    Mapper(NodeId root, std::optional<std::string> model);
    [[nodiscard]] std::optional<NodeId> active() const;
    void open_turn(std::string_view message_id, NodeId turn, std::int64_t ts);
    void adopt(NodeId turn, std::int64_t ts, std::optional<std::string> model);
    [[nodiscard]] Result close_active(const loa::core::DomWriter& w, std::optional<loa::core::TurnStatus> forced);
    [[nodiscard]] Result session_updated(const loa::core::DomWriter& w, const json::Value& info);
    [[nodiscard]] Result session_error(const loa::core::DomWriter& w, const json::Value& error);
    [[nodiscard]] Result user_message(const loa::core::DomWriter& w, const std::string& id, const json::Value& info);
    [[nodiscard]] Result assistant_message(const loa::core::DomWriter& w, const std::string& id, const json::Value& info);
    [[nodiscard]] Result record_compaction(const loa::core::DomWriter& w, const std::string& message, NodeId turn);
    [[nodiscard]] Result message_removed(const loa::core::DomWriter& w, const std::string& id);
    [[nodiscard]] Result part_delta(const loa::core::DomWriter& w, const std::string& part, std::string_view field,
                                    std::string_view delta);
    [[nodiscard]] Result text_part(const loa::core::DomWriter& w, const std::string& id, const std::string& message,
                                   const json::Value& part, const Owner& owner, bool thinking);
    [[nodiscard]] loa::contracts::Result<NodeId> new_text(const loa::core::DomWriter& w, const std::string& message,
                                                          const json::Value& part, const std::string& oc, const Owner& owner,
                                                          bool thinking, loa::core::MessageStatus status);
    [[nodiscard]] Result tool_part(const loa::core::DomWriter& w, const std::string& id, const std::string& message,
                                   const json::Value& part, NodeId turn);
    [[nodiscard]] Result task_job(const loa::core::DomWriter& w, const std::string& part, NodeId turn, const json::Value& state);
    [[nodiscard]] Result ext_part(const loa::core::DomWriter& w, const std::string& id, const std::string& message,
                                  const json::Value& part, NodeId turn);
    [[nodiscard]] Result sync_todos(const loa::core::DomWriter& w, const std::vector<Todo>& todos);
    [[nodiscard]] Place request_place(const std::optional<ToolRef>& tool, std::optional<std::string_view> child) const;
    [[nodiscard]] Result waiting(const loa::core::DomWriter& w, NodeId node, const std::string& request_id, Pending pending);
    [[nodiscard]] Result permission_asked(const loa::core::DomWriter& w, const PermissionRequest& request,
                                          std::optional<std::string_view> child);
    [[nodiscard]] Result question_asked(const loa::core::DomWriter& w, const QuestionRequest& request,
                                        std::optional<std::string_view> child);
    [[nodiscard]] Result resume_turn(const loa::core::DomWriter& w, std::optional<NodeId> turn) const;
    [[nodiscard]] std::vector<NodeId> waiting_on(std::string_view request_id) const;
    [[nodiscard]] Result permission_replied(const loa::core::DomWriter& w, const std::string& request_id, std::string_view reply);
    [[nodiscard]] Result question_replied(const loa::core::DomWriter& w, const std::string& request_id,
                                          const std::vector<std::vector<std::string>>& answers);
    [[nodiscard]] Result request_closed(const loa::core::DomWriter& w, const std::string& request_id);
    [[nodiscard]] Result child_event(const loa::core::DomWriter& w, const std::string& child, const Event& event);
    void index_turn(const loa::core::Dom& dom, const loa::core::Node& turn);
    void index_decision(const loa::core::Node& node, NodeId turn);

    NodeId root_;
    std::string native_id_, session_oc_;
    std::optional<std::string> title_, revert_;
    kit::TurnLedger<std::string> ledger_;
    // State of the ledger's open turn.
    TurnState current_;
    std::unordered_map<std::string, NodeId> turns_;
    std::vector<NodeId> turn_seq_;
    // Index into `turn_seq_` of the first turn the next compaction covers.
    std::size_t covered_ = 0;
    // The user message `begin_turn` inserted, waiting for its native text part: (message id, node, text).
    struct Binding {
        std::string message;
        NodeId node;
        std::string text;
    };
    std::optional<Binding> bind_;
    std::unordered_map<std::string, Msg> messages_;
    std::unordered_map<std::string, Part> parts_;
    // Native call id to (`<call>`, `<turn>`).
    std::unordered_map<std::string, std::pair<NodeId, NodeId>> calls_;
    std::map<NodeId, Pending> decisions_;
    std::vector<std::pair<NodeId, Todo>> todos_;
    std::unordered_map<std::string, Child> children_;
    std::optional<std::string> model_;
};

} // namespace loa::harness::opencode
