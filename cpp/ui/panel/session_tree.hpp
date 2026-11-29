#pragma once

// The Session tree tab: the fork family of the shown session (forks under the session they branched
// off, by `parent_session`/`forked_at`) with the turns of the shown session and its ancestors, each
// turn offering Fork here and Rewind here. Journal reads run off the GUI thread.

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <QWidget>

#include "loa/core/dom.hpp"
#include "loa/session/session.hpp"

class QTreeWidget;

namespace loa::ui {

struct TreeSession {
    std::string id, title;
    std::optional<std::string> parent;
    std::optional<std::uint64_t> forked_at;
    // (turn node, journal sequence that started it, first line of its prompt)
    std::vector<std::tuple<core::NodeId, std::uint64_t, std::string>> turns;
};

// The family of `current`: its oldest stored ancestor and everything forked from it, from `links` (every
// stored session's root); `turns_of` reads the turn rows of the sessions on the path.
[[nodiscard]] std::vector<TreeSession> family(const std::map<std::string, TreeSession>& links, const std::string& current);
// Every stored session's links and title, with the turns of `current` and its ancestors. Reads journals.
[[nodiscard]] std::vector<TreeSession> read_family(const session::Library& library, const std::string& current);
// The first line of the user prompt in `turn`.
[[nodiscard]] std::string first_line(const core::Dom& dom, core::NodeId turn);

class SessionTree : public QWidget {
    Q_OBJECT
  public:
    explicit SessionTree(QWidget* parent = nullptr);
    void show_family(const std::vector<TreeSession>& family, const std::string& current);

  Q_SIGNALS:
    void open(const QString& session);
    void fork(const QString& session, core::NodeId turn);
    void rewind(const QString& session, core::NodeId turn);

  private:
    QTreeWidget* tree_;
    QWidget* empty_;
};

} // namespace loa::ui
