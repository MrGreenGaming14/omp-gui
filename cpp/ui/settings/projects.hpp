#pragma once

// Projects: groups of sessions, not folders. A project may have a folder, where its new chats start
// and whose `.omgui` folder links to the directories its sessions run in. This feature lists them for
// the sidebar and the palette, creates them (the New project screen), moves sessions between them,
// changes a project's folder, deletes projects (keeping their sessions), and runs the project screen:
// shared instructions, the ideas notes, pinned files, the digest model, every session with its digest
// and context toggle, and the OMP terminal history of its folder (import or delete omp's own
// conversations). It also feeds digest rebuilds, the context new chats receive and the
// `project_search` / `project_read` host tools.

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <QWidget>

#include "core/workbench.hpp"
#include "loa/harness/harness.hpp"
#include "loa/projects/projects.hpp"

class QCheckBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QVBoxLayout;

namespace loa::ui {

struct SessionEvent;

class Projects final : public QWidget {
  public:
    explicit Projects(Workbench& wb);
    ~Projects() override;

    // Every project, most recently active first.
    [[nodiscard]] const std::vector<projects::ProjectSummary>& list() const { return list_; }
    // Makes `project` the active one (with its folder) and shows its screen.
    void open(const std::string& project);
    // The New project screen.
    void create();
    // A new session in `project`, in its folder.
    void new_session_in(const std::string& project);
    // The project's screen asking to confirm its deletion.
    void ask_delete(const std::string& project);
    // Moves `session` to `project`, or out of every project.
    void move(const std::string& session, std::optional<std::string> project);

  private:
    using Service = std::shared_ptr<const projects::Service>;
    using Row = harness::ProjectSession;
    struct NewChat {
        std::string project;
        std::optional<std::filesystem::path> cwd;
    };
    // The OMP terminal history of the shown project's folder.
    struct History {
        std::uint64_t scan = 0;
        std::optional<std::filesystem::path> folder;
        bool loading = false;
        std::optional<std::string> error;
        std::vector<Row> rows;
        // A row is being imported or deleted.
        bool busy = false;
        std::optional<std::string> confirm;
    };

    void register_commands();
    void on_event(const SessionEvent& event);
    void on_rebuilt(const projects::RebuildOutcome& outcome);
    void refresh_list();
    void refresh_context(const std::string& project);
    void refresh_contexts();
    [[nodiscard]] std::optional<std::filesystem::path> folder(const std::string& project) const;
    void activate(const std::string& project);
    void set_content(QWidget* page);

    // ---- project screen
    void build_page();
    void load_overview();
    void overview_loaded(std::uint64_t request, Result<projects::ProjectOverview> result);
    void seed_editors(bool ideas_only);
    void refresh();
    void refresh_header();
    void refresh_pins();
    void refresh_actions();
    void refresh_sessions();
    void refresh_delete();
    [[nodiscard]] projects::ProjectSettings draft() const;
    [[nodiscard]] std::optional<std::string> ideas_edit() const;
    [[nodiscard]] bool dirty() const;
    void add_pin();
    void save();
    void saved(projects::ProjectSettings settings, std::optional<std::string> notes,
               Result<std::optional<runtime::fs::Snapshot>> result);
    void revert();
    void reload_ideas();
    void set_included(const std::string& session, bool included);
    void change_folder();
    void remove(const std::string& project);
    void new_chat(const std::string& project, std::optional<std::filesystem::path> cwd);

    // ---- terminal history
    void scan_history(std::optional<std::filesystem::path> folder);
    void refresh_history();
    void open_history(const Row& row);
    void delete_history(const Row& row);

    // ---- New project screen
    void build_form();
    void submit_form();

    Workbench& wb_;
    Service service_;
    std::vector<contracts::ToolSpec> tools_;
    std::vector<projects::ProjectSummary> list_;
    // Projects whose folder change or deletion is in flight.
    std::set<std::string, std::less<>> changing_;

    // Read by `contribute`, which may run off the GUI thread.
    mutable std::mutex mutex_;
    std::map<std::string, std::optional<std::string>, std::less<>> contexts_;
    std::optional<NewChat> new_chat_;

    QVBoxLayout* root_;
    QWidget* content_ = nullptr;

    // The project screen; `project_` empty while none was opened.
    std::string project_;
    std::uint64_t request_ = 0;
    std::optional<projects::ProjectOverview> overview_;
    // The ideas file as the notes editor saw it; reset to take the next overview's notes over an edit.
    std::optional<runtime::fs::Snapshot> ideas_file_;
    std::vector<projects::PinnedFile> pinned_;
    bool saving_ = false, ideas_changed_ = false, reloading_ = false, confirm_delete_ = false;
    std::optional<QString> error_;
    History history_;
    QWidget *header_ = nullptr, *history_box_ = nullptr, *ideas_notice_ = nullptr, *pins_box_ = nullptr,
            *actions_ = nullptr, *sessions_box_ = nullptr, *delete_box_ = nullptr, *settings_box_ = nullptr;
    QLabel* loading_ = nullptr;
    QPlainTextEdit *instructions_ = nullptr, *ideas_ = nullptr;
    QCheckBox* share_ideas_ = nullptr;
    QLineEdit *pin_path_ = nullptr, *pin_note_ = nullptr, *digest_model_ = nullptr;

    // The New project screen while open.
    bool creating_ = false;
    QLineEdit *form_name_ = nullptr, *form_folder_ = nullptr;
    QPlainTextEdit* form_instructions_ = nullptr;
    QLabel* form_error_ = nullptr;
    QPushButton* form_create_ = nullptr;
};

} // namespace loa::ui
