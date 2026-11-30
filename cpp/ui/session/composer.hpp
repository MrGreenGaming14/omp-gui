#pragma once

// The message composer under the transcript: an editor (Enter sends, Shift+Enter breaks the line,
// native undo/redo) with `/` command and `@` file popups and token highlighting, pasted or dropped
// images shown as cards and sent as attachments, the folder/project/mode chips above it and the
// harness/model/effort/access/workflow pickers and Send/Stop below. Messages written while a turn
// runs queue and go out one per finished turn. A working indicator says what the agent does. Each
// session keeps its unsent draft.

#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <QTimer>
#include <QWidget>

#include "core/workbench.hpp"
#include "kit/icons.hpp"
#include "session/runtime.hpp"
#include "loa/contracts/harness.hpp"
#include "loa/core/dom.hpp"
#include "loa/core/schema.hpp"

class QLabel;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QHBoxLayout;
class QVBoxLayout;

namespace loa::ui {

// One choice of a picker: `id` is what is acted on, `label` what shows.
struct Choice {
    QString id, label, detail;
    bool enabled = true;
};

// A picker chip: its choices, the current one, and extra action rows under them.
struct PickerSpec {
    QString title;
    std::vector<Choice> choices;
    QString current;
    std::vector<Choice> actions;
    std::function<void(const QString& id)> picked;
};

// What the agent is doing, from the shown session's latest turn.
struct Activity {
    bool running = false, waiting = false;
    QString label;
    std::optional<std::int64_t> started;
    [[nodiscard]] static Activity of(const core::Dom& dom);
};

class Composer : public QWidget {
    Q_OBJECT
  public:
    explicit Composer(Workbench& wb, QWidget* parent = nullptr);

    [[nodiscard]] QString text() const;
    void set_text(const QString& text);
    void focus();
    // Pickers features fill: `model`, `effort`, `workflow`, `mode`, `project`. Empty choices hide one.
    void set_picker(const QString& name, PickerSpec spec);
    // Opens the picker chip titled `title` (`Model`); false when it isn't shown.
    bool open_picker(const QString& title);
    // Files the `@` popup offers, relative to the folder; listed from the folder on first `@`.
    void set_files(QStringList files) { files_ = std::move(files); }
    // `/` commands of the shown session's harness, besides the app's.
    void set_harness_commands(std::vector<std::pair<QString, QString>> commands) { harness_commands_ = std::move(commands); }
    // Adds a pasted or dropped image: `[Image #n]` at the cursor, its card above the editor.
    void attach_image(const std::filesystem::path& path);
    // Mentions a dropped file by path, as the `@` popup does.
    void mention(const QString& path);
    [[nodiscard]] const std::deque<QString>& queue() const { return queue_; }
    // Recent folders the folder chip lists.
    void remember_folder(const std::filesystem::path& folder);

  Q_SIGNALS:
    void browseFolders();
    void showFiles();

  protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* e) override;
    void dropEvent(QDropEvent* e) override;
    // The fade from clear into the ground the transcript scrolls under.
    void paintEvent(QPaintEvent* e) override;

  private:
    struct Draft {
        QString text;
        int cursor = 0;
        std::vector<std::pair<int, std::filesystem::path>> images;
        std::deque<QString> queue;
    };
    void submit();
    void send(const QString& text);
    void on_event(const SessionEvent& e);
    void rebuild_chips();
    void rebuild_cards();
    void rebuild_queue();
    void update_indicator();
    void update_popup();
    void accept_popup();
    void paste_image();
    // The shown session's folder, else where new sessions run.
    [[nodiscard]] std::filesystem::path folder() const;
    // Lists `folder()` for the `@` popup in the background, once per folder.
    void load_files();
    QPushButton* chip(const PickerSpec& spec, Icon icon);

    Workbench& wb_;
    QPlainTextEdit* editor_;
    QListWidget* popup_ = nullptr;
    QHBoxLayout* bar_;
    QHBoxLayout* controls_;
    QHBoxLayout* cards_;
    QVBoxLayout* queued_;
    QLabel* indicator_;
    QPushButton* send_;
    QTimer clock_;
    std::map<QString, PickerSpec> pickers_;
    QStringList files_;
    std::optional<std::filesystem::path> files_for_;
    std::vector<std::pair<QString, QString>> harness_commands_;
    std::vector<std::pair<int, std::filesystem::path>> images_;
    std::vector<std::filesystem::path> folders_;
    std::deque<QString> queue_;
    std::map<std::optional<std::string>, Draft> drafts_;
    std::optional<std::string> shown_;
    // Bytes of the popup's trigger word: `/` or `@` and where it starts.
    QChar trigger_;
    int trigger_at_ = -1;
    bool dismissed_ = false;
    bool starting_ = false;
};

// `[Image #n]`.
[[nodiscard]] QString image_token(int n);
// `@path` mentions in `text` whose path `known` accepts, as attachments; images whose token is in the text too.
[[nodiscard]] std::vector<contracts::Attachment> attachments(const QString& text, const std::function<bool(const QString&)>& known,
                                                             const std::vector<std::pair<int, std::filesystem::path>>& images);
// `12s`, `1m 05s`, `1h 02m`.
[[nodiscard]] QString elapsed(std::int64_t ms);

} // namespace loa::ui
