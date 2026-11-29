#pragma once

// Qt view of the tools page and its `PanelPane` descriptor. Renders `const tools::State&` and
// reports input through one `message` signal; sections live in `tools::view::{Servers, Hosts, Peers}`.

#include <optional>

#include <QWidget>

#include "loa/ui/panel/tools.hpp"
#include "loa/ui/panel/view.hpp"

class QLineEdit;

namespace loa::ui::panel {

inline constexpr PanelPane TOOLS_PANE{"tools", "Tools", loa::view::theme::Icon::Wrench};

[[nodiscard]] constexpr const PanelPane& pane(const tools::State&) noexcept { return TOOLS_PANE; }

class ToolsView : public QWidget {
    Q_OBJECT

  public:
    explicit ToolsView(QWidget* parent = nullptr);
    void render(const tools::State& state);

  protected:
    // Rust lays the page out by its own width (`responsive`): crossing `TWO_COLUMNS` redraws it.
    void resizeEvent(QResizeEvent* event) override;

  signals:
    void message(const loa::ui::panel::tools::Message& m);

  private:
    // The filter input stays across renders so typing keeps focus; the rest is rebuilt.
    QLineEdit* search_ = nullptr;
    QWidget* tabs_ = nullptr;
    QWidget* controls_ = nullptr;
    QWidget* body_ = nullptr;
    // What the page was last drawn from, and whether in two columns.
    std::optional<tools::State> shown_;
    bool wide_ = false;
    void build();
};

} // namespace loa::ui::panel
