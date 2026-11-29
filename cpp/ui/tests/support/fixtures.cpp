#include "support/fixtures.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <stdexcept>

#include <doctest/doctest.h>

#include <QElapsedTimer>

namespace loa::ui::test {
namespace {

std::unique_ptr<QApplication> g_app;

// Destroys the QApplication when the run ends: left to static teardown it outlives Qt's own
// thread-local state and crashes deleting its windows.
struct AppTeardown : doctest::IReporter {
    explicit AppTeardown(const doctest::ContextOptions&) {}
    void report_query(const doctest::QueryData&) override {}
    void test_run_start() override {}
    void test_run_end(const doctest::TestRunStats&) override { g_app.reset(); }
    void test_case_start(const doctest::TestCaseData&) override {}
    void test_case_reenter(const doctest::TestCaseData&) override {}
    void test_case_end(const doctest::CurrentTestCaseStats&) override {}
    void test_case_exception(const doctest::TestCaseException&) override {}
    void subcase_start(const doctest::SubcaseSignature&) override {}
    void subcase_end() override {}
    void log_assert(const doctest::AssertData&) override {}
    void log_message(const doctest::MessageData&) override {}
    void test_case_skipped(const doctest::TestCaseData&) override {}
};
DOCTEST_REGISTER_LISTENER("app-teardown", 1, AppTeardown);

} // namespace

QApplication& app() {
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    static int argc = 1;
    static char name[] = "loa_ui_tests";
    static char* argv[] = {name, nullptr};
    if (!g_app) g_app = std::make_unique<QApplication>(argc, argv);
    return *g_app;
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
