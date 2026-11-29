#pragma once

// The terminal panel tab: sub tabs, each a libvterm screen drawn on a canvas over a local PTY or a
// remote shell. Each terminal reads its PTY on its own thread and hands output to the GUI thread.

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

#include <QWidget>

#include "terminal/pty.hpp"

class QLabel;
class QStackedWidget;
class QHBoxLayout;

namespace loa::remote {
class Service;
}

namespace loa::ui {

// One terminal: emulator, canvas, selection, clipboard and the PTY it drives.
class Terminal : public QWidget {
    Q_OBJECT
  public:
    using Connect = std::function<Result<std::unique_ptr<term::Pty>>(term::Grid)>;
    Terminal(QString title, Connect connect, QWidget* parent = nullptr);
    ~Terminal() override;

    [[nodiscard]] const term::Emulator& emulator() const { return emulator_; }
    [[nodiscard]] QString title() const { return title_; }
    // Keeps the given title over the ones the program sets.
    void set_fixed_title(bool on) { fixed_title_ = on; }
    // Connecting, the program's exit or why the PTY failed; empty while running.
    [[nodiscard]] QString status() const { return status_; }
    // Feeds program output (the reader thread's, or a test's) and acts on what it asked.
    void feed(const std::string& bytes);
    // Sends a key the way a key press does.
    void key(term::Key key, std::uint8_t mods, const QString& text);
    void paste(const QString& text);
    [[nodiscard]] QSize cell() const { return cell_; }

  Q_SIGNALS:
    void titleChanged();
    void exited();

  protected:
    void paintEvent(QPaintEvent*) override;
    void resizeEvent(QResizeEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void wheelEvent(QWheelEvent*) override;
    bool focusNextPrevChild(bool) override { return false; }

  private:
    void send(std::string_view bytes);
    [[nodiscard]] term::Grid grid() const;
    [[nodiscard]] QColor color(const term::CellColor& c) const;
    std::pair<QPoint, term::Side> cell_at(QPointF at) const;
    void read_loop(std::stop_token stop, Connect connect, term::Grid grid);

    QString title_, default_title_, status_;
    term::Emulator emulator_;
    QFont font_;
    QSize cell_;
    std::mutex pty_mutex_;
    std::shared_ptr<term::Pty> pty_;
    float wheel_rest_ = 0;
    bool selecting_ = false;
    std::chrono::steady_clock::time_point last_click_;
    QPoint last_cell_;
    int clicks_ = 0;
    bool fixed_title_ = false;
    std::jthread reader_;
};

class Terminals : public QWidget {
    Q_OBJECT
  public:
    explicit Terminals(remote::Service* remote, QWidget* parent = nullptr);
    // The folder the + button opens a shell in.
    void set_cwd(std::filesystem::path cwd) { cwd_ = std::move(cwd); }
    Terminal* open_local(term::LocalShell shell);
    // The login shell on a host the remote library knows.
    Terminal* open_remote(const QString& host);
    [[nodiscard]] Terminal* active() const;
    [[nodiscard]] int count() const;

  private:
    Terminal* add(Terminal* t);
    void rebuild_tabs();

    remote::Service* remote_;
    std::filesystem::path cwd_;
    QHBoxLayout* tabs_;
    QStackedWidget* stack_;
    QWidget* empty_;
};

} // namespace loa::ui
