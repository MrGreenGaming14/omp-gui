#include "loa/ui/kit/toggler.hpp"

#include <QPainter>
#include <cmath>

#include "loa/ui/kit/qt.hpp"
#include "loa/ui/kit/theme.hpp"

namespace loa::ui::kit {

namespace {

using theme::ColorRole;

// iced's toggler: twice as wide as high, knob inset by `padding_ratio` 0.1 of the height, and a
// hovered "on" knob at half opacity.
constexpr int WIDTH_PER_HEIGHT = 2;
constexpr float PADDING_RATIO = 0.1F;
constexpr float HOVER_KNOB_ALPHA = 0.5F;

} // namespace

Toggler::Toggler(int size, QWidget* parent) : QAbstractButton(parent), size_(size) {
    setCheckable(true);
    setCursor(Qt::PointingHandCursor);
    setAttribute(Qt::WA_Hover);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

QSize Toggler::sizeHint() const { return {WIDTH_PER_HEIGHT * size_, size_}; }

void Toggler::paintEvent(QPaintEvent*) {
    // iced's default style over the extended palette: primary when on, background.strong when off;
    // the knob takes primary.base.text or background.base, weaker while hovered or disabled.
    const auto t = theme::tokens();
    const bool on = isChecked();
    const bool hovered = underMouse() && isEnabled();
    ColorRole track = on ? ColorRole::Accent : ColorRole::LineStrong;
    ColorRole knob_role = on ? ColorRole::OnAccent : ColorRole::Ground;
    if (!isEnabled()) {
        track = on ? ColorRole::LineStrong : ColorRole::Hover;
        knob_role = ColorRole::Card;
    } else if (hovered && !on) {
        knob_role = ColorRole::Hover;
    }
    auto knob = t->color(knob_role);
    if (hovered && on) knob = knob.scale_alpha(HOVER_KNOB_ALPHA);

    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    const QRectF bounds(0, 0, WIDTH_PER_HEIGHT * size_, size_);
    const qreal radius = bounds.height() / 2;
    p.setBrush(qt::qcolor(t->color(track)));
    p.drawRoundedRect(bounds, radius, radius);
    const qreal pad = std::round(PADDING_RATIO * bounds.height());
    const qreal side = bounds.height() - 2 * pad;
    const qreal x = on ? bounds.width() - bounds.height() + pad : pad;
    p.setBrush(qt::qcolor(knob));
    p.drawRoundedRect(QRectF(x, pad, side, side), radius, radius);
}

} // namespace loa::ui::kit
