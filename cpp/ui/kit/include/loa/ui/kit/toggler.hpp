#pragma once

// An on/off switch drawn as iced's `toggler`: a pill twice as wide as it is high, with a round
// knob inset by a tenth of the height. Checkable; `toggled(bool)` reports changes.

#include <QAbstractButton>

namespace loa::ui::kit {

class Toggler : public QAbstractButton {
  public:
    // `size` is the height in pixels; iced sizes it from a text size.
    explicit Toggler(int size, QWidget* parent = nullptr);

    [[nodiscard]] QSize sizeHint() const override;
    [[nodiscard]] QSize minimumSizeHint() const override { return sizeHint(); }

  protected:
    void paintEvent(QPaintEvent* event) override;

  private:
    int size_;
};

} // namespace loa::ui::kit
