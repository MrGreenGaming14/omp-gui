#pragma once

// The main window: sidebar (machines, projects, sessions), top bar, an optional project tab strip, the
// center (start page, the session page, or a feature's screen), the resizable right panel with its
// tabs, the notice line and the palette.

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <QPointer>
#include <QWidget>

#include "core/workbench.hpp"
#include "kit/icons.hpp"
#include "loa/contracts/session.hpp"

class QHBoxLayout;
class QLabel;
class QLineEdit;
class QPushButton;
class QSplitter;
class QStackedWidget;
class QTimer;
class QVBoxLayout;

namespace loa::ui {

class Meter;
class Palette;

// A machine the sidebar lists sessions of: `key` as in `<session node>`.
struct Node {
    std::string key, name;
    bool online = false, local = false;
};

class Sidebar : public QWidget {
    Q_OBJECT
  public:
    explicit Sidebar(Workbench& wb);

    void upsert(const contracts::SessionSummary& s);
    void remove(const std::string& id);
    [[nodiscard]] const contracts::SessionSummary* session(std::string_view id) const;
    void set_projects(std::vector<std::string> projects);
    void set_nodes(std::vector<Node> nodes);
    void set_usage(std::optional<std::pair<float, QString>> meter);
    void set_updates(int count);
    // Pinned then Recents ids as listed (for Ctrl+1…9 and next/previous).
    [[nodiscard]] std::vector<std::string> order() const;
    void toggle_pin(const std::string& id);
    void toggle_project_pin(const std::string& project);
    [[nodiscard]] const std::vector<std::string>& projects() const { return projects_; }
    [[nodiscard]] bool project_pinned(std::string_view project) const { return pinned_projects_.contains(project); }
    void focus_search();
    // Rebuilds once control returns to the event loop.
    void refresh();
    // The project whose row lists its sessions (a project page, else the active project).
    std::optional<std::string> shown_project;

  private:
    void rebuild();
    void add_session_row(QVBoxLayout* box, const contracts::SessionSummary& s, bool indent);
    void session_menu(const std::string& id);
    void machine_menu();
    [[nodiscard]] bool matches(const contracts::SessionSummary& s) const;

    Workbench& wb_;
    std::map<std::string, contracts::SessionSummary, std::less<>> sessions_;
    std::vector<std::string> projects_;
    std::set<std::string, std::less<>> pinned_, pinned_projects_;
    std::vector<Node> nodes_;
    // `nullopt`: this computer; empty string: every machine.
    std::optional<std::string> machine_;
    int recent_pages_ = 1;
    bool queued_ = false;
    // Set once a rebuild highlighted the active session, so it shows as one row.
    bool marked_ = false;
    QPushButton* machine_button_;
    QLineEdit* search_;
    QVBoxLayout* rows_;
    QPushButton* updates_;
    Meter* meter_;
    QLabel* usage_;
};

class MainWindow : public QWidget {
    Q_OBJECT
  public:
    MainWindow(Workbench& wb, QWidget* session_page);
    ~MainWindow() override;

    [[nodiscard]] Sidebar& sidebar() { return *sidebar_; }
    [[nodiscard]] Palette& palette() { return *palette_; }
    // `tone`: the label tone ("warn", "ok"); the notice clears itself after a few seconds.
    void notify(const QString& text, const char* tone = "warn");

    // A feature's screen replaces the chat until `close_screen`, Esc, or a session opens.
    void show_screen(const QString& id, QWidget* screen);
    void close_screen();
    [[nodiscard]] QString screen() const { return screen_id_; }

    // Panel tabs: `listed` ones show in the strip from the start, the others once opened.
    void add_tab(const QString& id, const QString& title, Icon icon, QWidget* body, bool listed = false);
    void open_tab(const QString& id);
    // Lists `id` without taking the panel from the shown tab; a closed panel opens on it.
    void reveal_tab(const QString& id);
    [[nodiscard]] QStringList tabs() const;
    void toggle_panel();
    // Shows tab `id` in its own window until that window closes.
    void detach_tab(const QString& id);
    // Esc: the innermost thing open closes, else the running turn is interrupted.
    void escape();
    void set_project_tabs(bool on);
    [[nodiscard]] bool project_tabs() const { return project_tabs_; }
    // Activates the project tab after (or before) the active project's.
    void step_project_tab(bool forward);
    // Toggles `what` ("chat" or "panel") filling the window; the same `what` again restores.
    void full_screen(const QString& what);

  protected:
    // Ctrl+PgUp/PgDn switch project tabs even while a text field has focus.
    bool eventFilter(QObject* watched, QEvent* event) override;

  private:
    struct Tab {
        QString title;
        Icon icon;
        QWidget* body;
        bool listed;
        QPointer<QWidget> window;
    };
    void rebuild_tabs();
    void rebuild_topbar();
    void rebuild_project_tabs();
    void register_commands();
    // The shown session's project, else the project new sessions start in.
    [[nodiscard]] std::optional<std::string> current_project() const;

    Workbench& wb_;
    QTimer* notice_timer_;
    Sidebar* sidebar_;
    Palette* palette_;
    QSplitter* split_;
    QWidget* center_;
    QStackedWidget* pages_;
    QWidget* session_page_;
    QString screen_id_;
    QPointer<QWidget> screen_;
    QLabel* notice_;
    QHBoxLayout* topbar_;
    QHBoxLayout* project_strip_;
    QWidget* project_bar_;
    bool project_tabs_ = false;
    std::vector<std::string> open_projects_;
    QWidget* panel_;
    QHBoxLayout* tab_strip_;
    QHBoxLayout* tab_tools_;
    QWidget* tab_scroll_;
    QString full_;
    bool panel_was_ = true;
    QStackedWidget* tab_stack_;
    std::map<QString, Tab> tabs_;
    QStringList order_;
    QString current_tab_;
};

} // namespace loa::ui
