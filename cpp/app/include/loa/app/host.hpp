#pragma once

// The Qt side of the app (iced's `daemon` runtime for `App`): runs the `Task`s `App::update`
// returns (messages, executor jobs, widget and window operations), keeps the app's
// subscriptions running, and draws the app in its windows (`AppView`).

#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

#include <QObject>
#include <QPointer>
#include <QWidget>

#include "loa/app/app.hpp"

class QHBoxLayout;
class QLabel;
class QStackedWidget;
class QTimer;
class QVBoxLayout;

namespace loa::ui::app {
class AsioBridge;
}
namespace loa::ui::shell {
class ShellView;
class PaletteView;
} // namespace loa::ui::shell
namespace loa::ui::session::composer {
class ComposerView;
}
namespace loa::ui::session::transcript {
class TranscriptView;
}
namespace loa::ui::panel {
class DiffView;
class FilesView;
} // namespace loa::ui::panel
namespace loa::ui::terminal {
class TerminalView;
class Runner;
} // namespace loa::ui::terminal

namespace loa::app {

// The main window's content: the shell frame with the center (an area's screen, the active
// session's transcript and composer, or the start screen), the panel tabs, the overlay
// windows and the palette.
class AppView : public QWidget {
  public:
    AppView(Emit send, QWidget* parent = nullptr);
    ~AppView() override;

    void render(const App& app);
    // Runs the widget operations of a task on the views they name.
    void apply(const UiOp& op);
    // Redraws the terminal pane alone, for terminal messages.
    void render_terminal(const App& app);
    // The built-in pane (diff, files, terminal) for panel tab `tab`, rendered, for a detached window to
    // hold; `nullptr` for area tabs.
    [[nodiscard]] QWidget* pane_widget(const App& app, std::string_view tab);
    // Gives the panes that `window` holds back to the panel before the window goes.
    void dock_panes(const QWidget* window);

    [[nodiscard]] ui::shell::ShellView* shell() const { return shell_; }
    [[nodiscard]] ui::shell::PaletteView* palette() const { return palette_; }
    [[nodiscard]] ui::session::composer::ComposerView* composer() const { return composer_; }

  protected:
    void resizeEvent(QResizeEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

  private:
    void render_center(const App& app);
    void render_start(const App& app);
    void render_panel(const App& app);
    void render_overlay(const App& app);
    void place_overlays();

    Emit emit_;
    ui::shell::ShellView* shell_ = nullptr;
    ui::shell::PaletteView* palette_ = nullptr;
    QWidget* center_ = nullptr;
    QStackedWidget* pages_ = nullptr;
    QWidget* screen_page_ = nullptr;
    QWidget* screen_ = nullptr;
    QWidget* session_page_ = nullptr;
    QVBoxLayout* session_layout_ = nullptr;
    // The transcript with the composer floating over its bottom edge.
    QWidget* session_body_ = nullptr;
    // Under the composer: clear at the top, fading into the ground.
    QWidget* composer_dock_ = nullptr;
    QHBoxLayout* dock_layout_ = nullptr;
    QWidget* child_strip_ = nullptr;
    // The picked subagent's tab, shown in place of the conversation.
    QWidget* child_body_ = nullptr;
    QWidget* start_page_ = nullptr;
    QVBoxLayout* start_layout_ = nullptr;
    QWidget* start_body_ = nullptr;
    QLabel* notice_ = nullptr;
    ui::session::transcript::TranscriptView* transcript_ = nullptr;
    ui::session::composer::ComposerView* composer_ = nullptr;
    QStackedWidget* panel_ = nullptr;
    ui::panel::DiffView* diff_ = nullptr;
    ui::panel::FilesView* files_ = nullptr;
    ui::terminal::TerminalView* terminal_ = nullptr;
    // The area tab's body and the tab it draws, for areas that redraw it in place.
    QPointer<QWidget> area_body_;
    std::string area_body_id_;
    QWidget* area_tab_ = nullptr;
    QWidget* scrim_ = nullptr;
    QWidget* overlay_ = nullptr;
};

// Runs an `App` in Qt windows.
class AppHost : public QObject {
  public:
    AppHost(std::unique_ptr<App> app, ui::app::AsioBridge& bridge);
    ~AppHost() override;

    // Runs the first task (`App::build`'s, then `App::open_main`'s) and draws the app.
    void start(Task task);
    // Runs `message` through `App::update` and does what it asks. The redraw it needs is queued:
    // every message pending in this event-loop turn is handled first, then the app draws once
    // (iced's redraw on the next frame).
    void dispatch(Message message);
    // Draws what the messages since the last draw changed, now.
    void flush();

    // What the host did, for tests and `LOA_HOST_STATS`.
    struct Stats {
        std::uint64_t dispatches = 0;
        // Whole-view renders, and the scoped ones (terminal pane, composer).
        std::uint64_t renders = 0;
        std::uint64_t partial_renders = 0;
    };
    [[nodiscard]] const Stats& stats() const { return stats_; }

    [[nodiscard]] App& app() { return *app_; }
    // The main window, once `open_main` ran.
    [[nodiscard]] QWidget* main_window() const { return main_; }
    [[nodiscard]] AppView* view() const { return view_; }

  protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    bool event(QEvent* event) override;

  private:
    void run(Task task);
    void render();
    void rebuild_view();
    void query_system_theme();
    void resubscribe();
    void open_window(const ui_op::OpenWindow& op);
    void render_detached();
    [[nodiscard]] Emit emitter();

    // The token generation the app palette, stylesheet and views were built from.
    std::uint64_t theme_generation_ = 0;
    // Follows the desktop's light/dark preference.
    std::unique_ptr<QObject> theme_watch_;

    std::unique_ptr<App> app_;
    ui::app::AsioBridge& bridge_;
    std::unique_ptr<ui::terminal::Runner> runner_;
    QPointer<QWidget> main_;
    AppView* view_ = nullptr;
    std::map<WindowId, QPointer<QWidget>> detached_;
    struct Running {
        QPointer<QTimer> timer;
        std::stop_source stop;
    };
    std::map<std::string, Running> subscriptions_;
    // The redraws queued since the last flush (`Dirty` bits), and whether a flush is posted.
    unsigned dirty_ = 0;
    bool flush_posted_ = false;
    void mark(unsigned dirty);
    Stats stats_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

} // namespace loa::app
