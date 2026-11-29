#pragma once

// The chat transcript of one session DOM: a row per message, consecutive calls of one tool grouped
// under a summary ("Read 3 files 1.2s"), jobs, todos, surfaces, compactions, extension events and a
// slot per decision the decisions feature fills with its card. Rows fold open, assistant replies are
// Markdown, user messages offer Rewind and Copy. Patches rebuild only the rows of the top-level node
// they touch; the view follows new content while scrolled to the bottom.

#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <QScrollArea>

#include "loa/core/dom.hpp"

class QVBoxLayout;
class QPushButton;

namespace loa::ui {

enum class RowKind : std::uint8_t { User, Assistant, Thinking, System, Calls, Decision, Job, Todo, Surface, Compaction, Ext };

// One transcript row: `key` is the node it starts at (a call group's first call), `top` the child of
// `<session>` it belongs to.
struct Row {
    core::NodeId key, top;
    RowKind kind;
    std::vector<core::NodeId> calls;
};

// The rows of `dom` in order.
[[nodiscard]] std::vector<Row> flatten(const core::Dom& dom);

// What a collapsed call group shows; the duration runs from the first start to the last end.
struct CallSummary {
    std::string label;
    enum class Status : std::uint8_t { Running, Done, Error, Cancelled } status = Status::Running;
    std::optional<std::int64_t> duration_ms;
    std::size_t failed = 0;
};
[[nodiscard]] CallSummary summarize(const core::Dom& dom, const std::vector<core::NodeId>& calls);

class Transcript : public QScrollArea {
    Q_OBJECT
  public:
    explicit Transcript(QWidget* parent = nullptr);

    // Read-only transcripts (detached windows) offer no Rewind.
    void set_read_only(bool on) { read_only_ = on; }
    // Builds the card shown in place of a decision node.
    std::function<QWidget*(const core::Dom&, core::NodeId)> decision_card;

    // Rebuilds every row; another session starts following its newest rows.
    void load(const core::Dom& dom);
    // `patch` was applied to `dom`: rebuilds the rows it touches.
    void apply(const core::Dom& dom, const core::Patch& patch);
    [[nodiscard]] const std::vector<Row>& rows() const { return rows_; }
    [[nodiscard]] bool expanded(core::NodeId key) const { return expanded_.contains(key); }
    void toggle(core::NodeId key);

  Q_SIGNALS:
    void rewindRequested(core::NodeId message);

  private:
    void rebuild(const core::Dom& dom, std::optional<core::NodeId> top);
    QWidget* view(const core::Dom& dom, const Row& row);
    QWidget* foldable(const QString& title, const std::vector<QWidget*>& parts, core::NodeId key, QWidget* body);
    void place_jump();
    void resizeEvent(QResizeEvent* e) override;

    const core::Dom* dom_ = nullptr;
    std::optional<std::string> session_;
    std::vector<Row> rows_;
    std::map<core::NodeId, QWidget*> widgets_;
    std::set<core::NodeId> expanded_;
    QVBoxLayout* column_;
    bool read_only_ = false;
    QPushButton* jump_;
    bool following_ = true;
};

} // namespace loa::ui
