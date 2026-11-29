#pragma once

// The Agents and Jobs panel tabs: the shown session's subagent or shell `<job>`s with status, elapsed
// time and output (its tail, or all of it), marking the jobs a running `wait` call awaits.

#include <set>

#include <QWidget>

#include "loa/core/dom.hpp"
#include "loa/core/schema.hpp"

class QVBoxLayout;

namespace loa::ui {

struct Job {
    core::NodeId node;
    core::JobKind kind = core::JobKind::Shell;
    core::JobStatus status = core::JobStatus::Running;
    // The harness's id, label (title, else agent, else command) and a subagent's child session file.
    std::string id, label, session, output;
    std::optional<std::int64_t> started, ended, exit_code;
};

// The jobs of `kind` in `dom`, in document order, and whether a `wait` call awaits the running ones.
[[nodiscard]] std::pair<std::vector<Job>, bool> read_jobs(const core::Dom& dom, core::JobKind kind);

class AgentsPane : public QWidget {
    Q_OBJECT
  public:
    explicit AgentsPane(core::JobKind kind, QWidget* parent = nullptr);
    void show_dom(const core::Dom* dom);
    [[nodiscard]] bool running() const;

  Q_SIGNALS:
    // A subagent's live transcript (in its own window), by the harness's job id.
    void openSubagent(const QString& id, const QString& title);
    // A subagent's stored child session (a library id or a file path), read-only.
    void detach(const QString& reference, const QString& title);
    // Jobs stop only with the turn that runs them.
    void cancel();

  private:
    void rebuild();
    core::JobKind kind_;
    std::vector<Job> jobs_;
    bool waiting_ = false;
    std::set<core::NodeId> open_, full_;
    QVBoxLayout* rows_;
};

} // namespace loa::ui
