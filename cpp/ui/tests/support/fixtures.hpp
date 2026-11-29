#pragma once

// Shared test setup: one offscreen QApplication, a temporary data dir, and the whole app built over it.

#include <filesystem>
#include <memory>

#include <QApplication>

#include "core/application.hpp"
#include "core/workbench.hpp"

namespace loa::ui::test {

// The process's QApplication (offscreen unless QT_QPA_PLATFORM says otherwise).
QApplication& app();
// Runs queued events for up to `ms`.
void pump(int ms = 0);

// A fresh directory under the temp folder, removed on destruction.
struct TempDir {
    TempDir();
    ~TempDir();
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    std::filesystem::path path;
};

// `Services` over a temp data dir, then the full `Application` (window built, not shown).
struct App {
    App();
    ~App();
    TempDir dir;
    std::unique_ptr<Application> application;
    [[nodiscard]] Workbench& wb() { return application->workbench(); }
    [[nodiscard]] MainWindow& window() { return application->window(); }
};

} // namespace loa::ui::test
