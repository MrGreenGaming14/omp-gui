#pragma once

// Commands: one table every feature adds rows to. The Ctrl+K palette lists them, the composer's `/`
// popup lists the ones with a slash name, and keyed ones become window shortcuts.

#include <functional>
#include <vector>

#include <QFrame>
#include <QKeySequence>
#include <QString>

class QLineEdit;
class QListWidget;

namespace loa::ui {

struct Command {
    QString id, title, section;
    QKeySequence keys;
    // Typed as `/slash args` in the composer, listed there with `help`.
    QString slash, help;
    // Listed and runnable only while true.
    std::function<bool()> when;
    // Runs with the arguments after the slash name (empty from the palette or a shortcut).
    std::function<void(const QString& args)> run;
    // A family: listed as the commands it returns now (theme picks, sessions by number).
    std::function<std::vector<Command>()> each;
};

class CommandTable {
  public:
    void add(Command command);
    // The listed commands, families expanded, in the order added.
    [[nodiscard]] std::vector<Command> list() const;
    // Runs command `id` (a family member too); false when none is listed.
    bool run(const QString& id, const QString& args = {}) const;
    // Runs `/name args`; false when `text` names no command.
    bool slash(const QString& text) const;
    // `(name, help)` of the `/` commands.
    [[nodiscard]] std::vector<std::pair<QString, QString>> slash_rows() const;
    // A window shortcut per keyed command, on `window`.
    void install(QWidget* window) const;

  private:
    std::vector<Command> commands_;
};

// The palette: a filter field over the listed commands, best match first; Enter runs one. In
// shortcut mode it lists the keys instead.
class Palette : public QFrame {
    Q_OBJECT
  public:
    Palette(const CommandTable& table, QWidget* parent);
    void open(bool shortcuts = false);
    void toggle();

  protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

  private:
    void refill();
    void run_current();

    const CommandTable& table_;
    QLineEdit* filter_;
    QListWidget* list_;
    std::vector<Command> shown_;
    bool shortcuts_ = false;
};

} // namespace loa::ui
