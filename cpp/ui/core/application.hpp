#pragma once

// The app's boot and shutdown: the services, the executor library coroutines run on, every feature
// built over one `Workbench` in dependency order, the chat wired to the runtime, the theme kept in
// line with the config and the desktop.

#include <memory>
#include <vector>

#include <QObject>
#include <QPointer>

#include "core/commands.hpp"
#include "core/workbench.hpp"

namespace loa::runtime {
class Executor;
}

class QWidget;

namespace loa::ui {

class DiffPane;
class FilesPane;

class Application : public QObject {
    Q_OBJECT
  public:
    // Needs a `QApplication`; the window is built but hidden until `show`.
    explicit Application(std::unique_ptr<Services> services);
    ~Application() override;

    [[nodiscard]] Workbench& workbench() { return *wb_; }
    [[nodiscard]] MainWindow& window() { return *wb_->window; }
    // Shows the main window and then the boot warnings.
    void show();

  private:
    QWidget* session_page();
    void build_features();
    void wire_chat();
    void follow_cwd();
    void apply_theme();

    std::unique_ptr<Services> services_;
    std::unique_ptr<runtime::Executor> executor_;
    std::unique_ptr<SessionRuntime> runtime_;
    CommandTable commands_;
    std::unique_ptr<Workbench> wb_;
    std::unique_ptr<MainWindow> window_;
    DiffPane* diff_ = nullptr;
    FilesPane* files_ = nullptr;
    // Feature widgets shown only on demand (screens); deleted here unless something adopted them.
    std::vector<QPointer<QWidget>> loose_;
    settings::Appearance appearance_;
};

// `loa-qt [folder]`: parses the arguments Qt left, boots and runs the event loop; the exit code.
int run_app(int& argc, char** argv);

} // namespace loa::ui
