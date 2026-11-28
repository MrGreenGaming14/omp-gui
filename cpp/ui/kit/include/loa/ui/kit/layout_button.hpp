#pragma once

// A push button whose content is a child layout (icon, label, chevron, …) rather than its own
// text. `QPushButton::sizeHint` only measures the button's own text and icon, so a plain
// QPushButton with a child layout is laid out too small and clips its content.

#include <QPushButton>

namespace loa::ui::kit {

class LayoutButton : public QPushButton {
  public:
    using QPushButton::QPushButton;

    [[nodiscard]] QSize sizeHint() const override;
    [[nodiscard]] QSize minimumSizeHint() const override;
};

} // namespace loa::ui::kit
