// The Qt host's redraw model (iced's): nothing runs while the app is idle, the messages of one
// event-loop turn share one render, and typing does not pile up widgets.

#include <doctest/doctest.h>

#include <chrono>
#include <memory>
#include <thread>

#include <QApplication>
#include <QElapsedTimer>
#include <QKeyEvent>

#include "loa/app/app.hpp"
#include "loa/app/host.hpp"
#include "loa/runtime/executor.hpp"
#include "loa/runtime/tempfile.hpp"
#include "loa/settings/app/store.hpp"
#include "loa/ui/app/asio_bridge.hpp"

#include "areas/harness/harness.hpp"

namespace {

QApplication& qt_app() {
    static int argc = 1;
    static char name[] = "loa_app_tests";
    static char* argv[] = {name, nullptr};
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    // Leaked: destroying a QApplication during static destruction crashes in Qt's own teardown.
    static auto* app = new QApplication(argc, argv);
    return *app;
}

// Runs the event loop for `ms`, deferred deletes included.
void spin(int ms) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QApplication::processEvents(QEventLoop::AllEvents, 5);
        QApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// The whole app over a temporary data directory, shown in its main window.
struct Hosted {
    loa::runtime::TempDir dir;
    loa::runtime::Executor executor{2};
    std::unique_ptr<loa::ui::app::AsioBridge> bridge;
    std::unique_ptr<loa::app::AppHost> host;

    explicit Hosted(loa::runtime::TempDir d) : dir(std::move(d)) {
        bridge = std::make_unique<loa::ui::app::AsioBridge>(executor, &qt_app());
        auto memory_key = [](const std::filesystem::path&)
            -> loa::trust::Result<std::pair<loa::trust::NodeIdentity, loa::trust::KeySource>> {
            auto identity = loa::trust::NodeIdentity::generate();
            if (!identity) return std::unexpected(identity.error());
            return std::pair{std::move(*identity), loa::trust::KeySource{loa::trust::key_source::Memory{"test"}}};
        };
        // Isolated from the machine's network, as Rust's TestApp is: no mDNS or Tailscale discovery
        // (other loa instances on the LAN would feed it peer events).
        {
            const auto store = loa::settings::app::ConfigStore::in_dir(dir.path() / "loa");
            auto config = store.load();
            REQUIRE(config);
            config->network.discovery.mdns = false;
            config->network.discovery.tailscale = false;
            // No relay: a relay connect reports node changes at its own pace.
            config->network.relay.value = loa::settings::app::Relay::Off{};
            REQUIRE(store.save(*config));
        }
        auto loaded = loa::app::Services::load_in(dir.path() / "loa", memory_key, dir.path().string(), loa::app::Host::system());
        REQUIRE(loaded);
        auto services = std::move(loaded->first);
        auto library = loa::app::open_library(services.storage.dirs, services.node);
        REQUIRE(library);
        auto parts = loa::app::machine_parts(services, std::move(*library));
        auto [app, task] = loa::app::App::build(std::move(services), std::move(parts));
        auto open = app->open_main();
        task.append(std::move(open));
        host = std::make_unique<loa::app::AppHost>(std::move(app), *bridge);
        host->start(std::move(task));
        REQUIRE(host->main_window() != nullptr);
        // Startup jobs (journal scan, usage, harness probes) settle.
        spin(1500);
    }
};

// One app for every host test, leaked like the QApplication: a full app's teardown races its
// executor jobs, which is not what these tests are about.
Hosted* hosted() {
    qt_app();
    static Hosted* h = [] {
        auto dir = loa::runtime::TempDir::create();
        REQUIRE(dir);
        return new Hosted(std::move(*dir));
    }();
    return h;
}

} // namespace

TEST_CASE("host: an idle app dispatches nothing and renders nothing") {
    auto h = hosted();
    // Startup jobs (one probe per harness runs its CLI) finish at their own pace on a loaded
    // machine: wait until every probe answered, then for a quiet 1.5 s.
    const auto* harness = h->host->app().areas.get<loa::app::areas::harness::State>();
    REQUIRE(harness != nullptr);
    for (int i = 0; i < 600 && !harness->probing().empty(); ++i) spin(100);
    REQUIRE(harness->probing().empty());
    for (int i = 0; i < 40; ++i) {
        const auto d = h->host->stats().dispatches;
        spin(1500);
        if (h->host->stats().dispatches == d) break;
    }
    const auto before = h->host->stats();
    // Hundreds of event-loop turns: no timer, animation or layout loop feeds the host.
    spin(1500);
    const auto after = h->host->stats();
    CHECK(after.dispatches == before.dispatches);
    CHECK(after.renders == before.renders);
    CHECK(after.partial_renders == before.partial_renders);
}

TEST_CASE("host: the messages of one event-loop turn share one render") {
    auto h = hosted();
    const auto before = h->host->stats();
    for (int i = 0; i < 20; ++i) h->host->dispatch(loa::app::msg::Tick{});
    // Queued, not drawn yet.
    CHECK(h->host->stats().renders == before.renders);
    spin(100);
    CHECK(h->host->stats().dispatches >= before.dispatches + 20);
    CHECK(h->host->stats().renders == before.renders + 1);
}

TEST_CASE("host: 200 composer keystrokes leave the widget count bounded") {
    auto h = hosted();
    auto* window = h->host->main_window();
    QWidget* editor = nullptr;
    for (auto* w : window->findChildren<QWidget*>())
        if (w->objectName() == QStringLiteral("loa-composer-editor") && w->isVisible()) editor = w;
    REQUIRE(editor != nullptr);
    editor->setFocus();
    const auto start = window->findChildren<QWidget*>().size();
    for (int i = 0; i < 200; ++i) {
        const QString text(QChar(u'a' + i % 26));
        QKeyEvent press(QEvent::KeyPress, Qt::Key_A + i % 26, Qt::NoModifier, text);
        QApplication::sendEvent(editor, &press);
        QKeyEvent release(QEvent::KeyRelease, Qt::Key_A + i % 26, Qt::NoModifier, text);
        QApplication::sendEvent(editor, &release);
        if (i % 10 == 9) spin(5);
    }
    spin(200);
    const auto end = window->findChildren<QWidget*>().size();
    CAPTURE(start);
    CAPTURE(end);
    CHECK(end <= start + 10);
}
