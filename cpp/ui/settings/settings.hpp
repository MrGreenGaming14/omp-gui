#pragma once

// The settings screen: a section list beside the shown section. Sections: general (theme and its
// overrides, project tabs, surfaces), models (`models.cpp`), agents (omp agent files), workflows
// (`modelRoles` plus RULES.md sections), updates (the updater), harnesses (availability,
// executables, the default), rules (RULES.md and the skills omp finds) and peers (`peers.cpp`).

#include <functional>
#include <vector>

#include <QStringList>
#include <QWidget>

#include "core/workbench.hpp"
#include "kit/icons.hpp"

class QListWidget;
class QStackedWidget;

namespace loa::ui {

// Sections other slices provide.
[[nodiscard]] QWidget* models_section(Workbench& wb);
[[nodiscard]] QWidget* peers_section(Workbench& wb);

class SettingsHost : public QWidget {
    Q_OBJECT
  public:
    explicit SettingsHost(Workbench& wb);

    // Shows the settings screen on section `id`; an unknown id shows the first section.
    void open(const QString& id);

  private:
    // `shown` refreshes the section each time it is shown.
    void add(const QString& id, const QString& title, Icon icon, QWidget* body, std::function<void()> shown = {});

    Workbench& wb_;
    QListWidget* nav_;
    QStackedWidget* stack_;
    QStringList ids_;
    std::vector<std::function<void()>> shown_;
};

} // namespace loa::ui
