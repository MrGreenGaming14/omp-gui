#include "support/fixtures.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <stdexcept>

#include <QElapsedTimer>

namespace loa::ui::test {

QApplication& app() {
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    static int argc = 1;
    static char name[] = "loa_ui_tests";
    static char* argv[] = {name, nullptr};
    static QApplication instance(argc, argv);
    return instance;
}

void pump(int ms) {
    QElapsedTimer timer;
    timer.start();
    do QApplication::processEvents(QEventLoop::AllEvents, 10);
    while (timer.elapsed() < ms);
}

TempDir::TempDir() {
    static std::atomic<int> counter = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() / std::format("loa-ui-test-{}-{}", stamp, counter++);
    std::filesystem::create_directories(path);
}

TempDir::~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

App::App() {
    app();
    auto services = Services::load(std::nullopt, dir.path);
    if (!services) throw std::runtime_error("Services::load: " + services.error().to_string());
    application = std::make_unique<Application>(std::move(*services));
    pump();
}

App::~App() {
    application.reset();
    pump();
}

} // namespace loa::ui::test
