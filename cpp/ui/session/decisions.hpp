#pragma once

// Decision cards (approval, question, plan review, form) drawn in place of each `<decision>` of the
// transcript, answered through the session's harness. Number keys pick an option of the focused card,
// Enter confirms, Esc dismisses (deny, skip, reject). A waiting decision nobody answers gets its own
// default or the `unattended` policy's after the timeout; a desktop notification announces new ones
// while the window is in the background.

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <QObject>
#include <QTimer>

#include "core/workbench.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/schema.hpp"
#include "session/runtime.hpp"

class QWidget;

namespace loa::ui {

// One `<decision>` node as plain data.
struct Decision {
    core::NodeId id;
    core::DecisionKind kind = core::DecisionKind::Approval;
    core::DecisionStatus status = core::DecisionStatus::Waiting;
    std::optional<std::string> title, by, reason, fields, tool;
    // Command or diff preview, question, plan markdown.
    std::string body;
    std::vector<std::string> options, answer, defaults;
    bool multi = false;
    std::optional<std::int64_t> timeout_ms, created;

    [[nodiscard]] static std::optional<Decision> read(const core::Dom& dom, core::NodeId id);
    // The labels of the buttons a card shows, with the answer each gives.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> buttons() const;
    // The answer Esc gives: deny, reject, skip; none for a form.
    [[nodiscard]] std::optional<contracts::Answer> dismissal(std::string by) const;
    // The answer given when nobody answered by the deadline: its own default, else `policy`'s.
    [[nodiscard]] std::optional<contracts::Answer> timeout_answer(const settings::app::UnattendedSettings& policy) const;
};

// One line saying what was answered ("Allowed", "Denied", "a, b"); empty is "Skipped".
[[nodiscard]] std::string answer_summary(core::DecisionKind kind, const std::vector<std::string>& values);
// A JSON object of a form's fields filled from `values` (field name → text); the error names a field.
[[nodiscard]] Result<std::string> form_answer(std::string_view schema, const std::map<std::string, std::string>& values);

class Decisions : public QObject {
    Q_OBJECT
  public:
    explicit Decisions(Workbench& wb);

    // The card for decision `id` of the shown session (the transcript's decision rows).
    QWidget* card(const core::Dom& dom, core::NodeId id);
    void answer(const SessionId& session, core::NodeId decision, contracts::Answer answer);
    // Esc on the focused card; false when no card has focus.
    bool dismiss();
    // Waiting decisions over every open session.
    [[nodiscard]] std::size_t waiting() const;
    // Features that answer some decisions themselves (app plan reviews, remote host prompts); the
    // first that returns true took the answer, the rest go to the harness.
    std::vector<std::function<bool(const LiveSession&, core::NodeId, const contracts::Answer&)>> routes;

  private:
    void observe(const SessionId& session);
    void tick();

    struct Waiting {
        Decision decision;
        std::int64_t since = 0;
        bool fired = false;
    };
    Workbench& wb_;
    std::map<std::string, std::map<core::NodeId, Waiting>, std::less<>> waiting_;
    std::set<std::pair<std::string, core::NodeId>> sending_;
    QTimer timer_;
};

} // namespace loa::ui
