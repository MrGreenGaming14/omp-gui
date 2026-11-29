#pragma once

// OpenCode server events (and export files) onto the session DOM: a `<turn>` per user message,
// text/reasoning parts as `<message>`, tool parts as `<call>` (task child sessions as `<job>`),
// other parts and assistant info as `<ext>`, permissions/questions as `<decision>`, todos and
// summaries as `<todo>`/`<compaction>`. Unmodelled native fields stay as JSON in `x-oc`.

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "../kit.hpp"
#include "loa/runtime/json.hpp"

namespace loa::harness::opencode {

namespace json = loa::runtime::json;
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
class Mapper {
  public:
    using NodeId = loa::core::NodeId;
    using DomWriter = loa::core::DomWriter;
    using Result = loa::Result<>;
    struct Impl;

    [[nodiscard]] static loa::Result<Mapper> start(const DomWriter& w, RootInfo info);
    // Rebuilds the mapper's view of a session from its DOM (resume, fork).
    [[nodiscard]] static loa::Result<Mapper> from_dom(const loa::core::Dom& dom);
    Mapper(Mapper&&) noexcept;
    Mapper& operator=(Mapper&&) noexcept;
    ~Mapper();

    [[nodiscard]] NodeId root() const;
    [[nodiscard]] const std::string& native_id() const;
    // After a native fork.
    [[nodiscard]] Result set_native_id(const DomWriter& w, std::string_view id);
    // `provider/model` of the latest assistant message or selection.
    [[nodiscard]] const std::optional<std::string>& model() const;
    [[nodiscard]] Result set_model(const DomWriter& w, std::string_view model);
    [[nodiscard]] loa::contracts::SessionState state() const;

    // The `<turn>` and user `<message>` of a prompt sent as native message `message_id`.
    [[nodiscard]] loa::Result<NodeId> begin_turn(const DomWriter& w, std::string_view message_id, std::string_view text,
                                                 std::string_view by);
    [[nodiscard]] Result fail_turn(const DomWriter& w, NodeId turn, std::string_view message);
    [[nodiscard]] Result cancel_turn(const DomWriter& w);
    // An import reached the end of the file.
    [[nodiscard]] Result finish(const DomWriter& w);
    // One server event `{type, properties}`; malformed known events are kept as unknown ones.
    [[nodiscard]] Result apply_event(const DomWriter& w, const json::Value& event);
    [[nodiscard]] Result message_updated(const DomWriter& w, const json::Value& info);
    [[nodiscard]] Result part_updated(const DomWriter& w, const json::Value& part);
    // The request answering `decision`; `nullopt` while other questions of the request still wait.
    [[nodiscard]] loa::Result<std::optional<Reply>> plan_reply(NodeId decision, const loa::contracts::Answer& answer) const;
    [[nodiscard]] Result record_answer(const DomWriter& w, NodeId decision, const loa::contracts::Answer& answer);

  private:
    explicit Mapper(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace loa::harness::opencode
