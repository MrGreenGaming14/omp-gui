#include "loa/ui/kit/layout_button.hpp"

#include <QLayout>

namespace loa::ui::kit {

QSize LayoutButton::sizeHint() const {
    if (const QLayout* l = layout()) return l->totalSizeHint().expandedTo(l->totalMinimumSize());
    return QPushButton::sizeHint();
}

QSize LayoutButton::minimumSizeHint() const {
    if (const QLayout* l = layout()) return l->totalMinimumSize();
    return QPushButton::minimumSizeHint();
}

} // namespace loa::ui::kit
