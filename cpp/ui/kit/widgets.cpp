#include "kit/widgets.hpp"

#include <algorithm>

#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPainter>
#include <QScreen>
#include <QStyle>
#include <QVBoxLayout>

namespace loa::ui {

void style(QWidget* w, const char* property, const char* value) {
    w->setProperty(property, value ? QString::fromLatin1(value) : QString());
    if (qstrcmp(property, "look") == 0) w->setAttribute(Qt::WA_StyledBackground);
    w->style()->unpolish(w);
    w->style()->polish(w);
}

QLabel* label(const QString& text, const char* size, const char* tone, QWidget* parent) {
    auto* l = new QLabel(text, parent);
    // Not `text`: that is QLabel's own property, and setting it would replace the label's text.
    l->setProperty("textSize", QString::fromLatin1(size));
    if (tone) l->setProperty("tone", QString::fromLatin1(tone));
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return l;
}

QPushButton* button(const QString& text, const char* kind, Callback on, QWidget* parent) {
    auto* b = new QPushButton(text, parent);
    b->setProperty("look", QString::fromLatin1(kind));
    b->setCursor(Qt::PointingHandCursor);
    b->setEnabled(bool(on));
    if (on) QObject::connect(b, &QPushButton::clicked, b, [on = std::move(on)] { on(); });
    return b;
}

QPushButton* icon_button(Icon icon, const QString& tip, Callback on, QWidget* parent) {
    auto* b = button({}, "ghost", std::move(on), parent);
    b->setIcon(qicon(icon));
    b->setToolTip(tip);
    b->setAccessibleName(tip);
    return b;
}

QPushButton* row_button(const QString& title, const QString& detail, bool selected, Callback on, QWidget* parent) {
    auto* b = button({}, "row", std::move(on), parent);
    b->setCheckable(true);
    b->setChecked(selected);
    b->setAccessibleName(title);
    auto* box = new QVBoxLayout(b);
    box->setContentsMargins(theme().size(Size::s), theme().size(Size::xs), theme().size(Size::s), theme().size(Size::xs));
    box->setSpacing(0);
    auto* t = label(title, "body");
    t->setAttribute(Qt::WA_TransparentForMouseEvents);
    box->addWidget(t);
    if (!detail.isEmpty()) {
        auto* d = label(detail, "caption", "faint");
        d->setAttribute(Qt::WA_TransparentForMouseEvents);
        box->addWidget(d);
    }
    b->setMinimumHeight(box->sizeHint().height());
    return b;
}

QFrame* rule(bool vertical) {
    auto* f = new QFrame;
    f->setFrameShape(vertical ? QFrame::VLine : QFrame::HLine);
    return f;
}

QFrame* card(QWidget* content, const char* kind) {
    auto* f = new QFrame;
    look(f, kind);
    auto* box = column(f);
    box->addWidget(content);
    return f;
}

QWidget* dot(Role role, QWidget* parent) {
    auto* d = new QLabel(parent);
    const int side = theme().size(Size::xs) + theme().size(Size::xs) / 2;
    QPixmap pm(side, side);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(theme().color(role));
    p.drawEllipse(pm.rect());
    p.end();
    d->setPixmap(pm);
    return d;
}

QWidget* section_header(const QString& title, const std::vector<QWidget*>& actions) {
    auto* w = new QWidget;
    auto* row = new QHBoxLayout(w);
    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(label(title, "heading"), 1);
    for (auto* a : actions) row->addWidget(a);
    return w;
}

QWidget* empty_state(Icon icon, const QString& title, const QString& hint) {
    auto* w = new QWidget;
    auto* box = column(w, Size::xl);
    box->addStretch();
    auto* i = new QLabel;
    i->setPixmap(pixmap(icon, Size::title, Role::text3));
    i->setAlignment(Qt::AlignCenter);
    box->addWidget(i);
    for (auto* l : {label(title, "heading"), label(hint, "label", "faint")}) {
        l->setAlignment(Qt::AlignCenter);
        l->setWordWrap(true);
        box->addWidget(l);
    }
    box->addStretch();
    return w;
}

QScrollArea* scroller(QWidget* content) {
    auto* s = new QScrollArea;
    s->setFrameShape(QFrame::NoFrame);
    s->setWidgetResizable(true);
    s->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    s->setWidget(content);
    return s;
}

void clear(QLayout* layout) {
    // QFormLayout warns on `takeAt` past its end.
    while (layout->count() > 0) {
        auto* item = layout->takeAt(0);
        if (auto* w = item->widget()) w->deleteLater();
        else if (auto* l = item->layout()) clear(l);
        delete item;
    }
}

QVBoxLayout* column(QWidget* w, Size margin, Size spacing) {
    auto* box = new QVBoxLayout(w);
    const int m = theme().size(margin);
    box->setContentsMargins(m, m, m, m);
    box->setSpacing(theme().size(spacing));
    return box;
}

Meter::Meter(QWidget* parent) : QWidget(parent) { setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed); }

void Meter::set(float fraction) {
    fraction_ = std::clamp(fraction, 0.0F, 1.0F);
    update();
}

QSize Meter::sizeHint() const { return {theme().size(Size::xl) * 4, theme().size(Size::xs)}; }

void Meter::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    const qreal r = height() / 2.0;
    p.setBrush(theme().color(Role::line));
    p.drawRoundedRect(rect(), r, r);
    const Role fill = fraction_ >= 0.8F ? Role::danger : fraction_ >= 0.5F ? Role::warn : Role::accent;
    p.setBrush(theme().color(fill));
    p.drawRoundedRect(QRectF(0, 0, width() * fraction_, height()), r, r);
}

Toggler::Toggler(QWidget* parent) : QAbstractButton(parent) {
    setCheckable(true);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}

QSize Toggler::sizeHint() const {
    const int h = theme().size(Size::l) + theme().size(Size::xs);
    return {2 * h, h};
}

void Toggler::paintEvent(QPaintEvent*) {
    const bool on = isChecked();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    const QRectF bounds(0, 0, 2 * height(), height());
    const qreal radius = bounds.height() / 2, pad = std::round(bounds.height() / 10), side = bounds.height() - 2 * pad;
    p.setBrush(isEnabled() ? theme().color(on ? Role::accent : Role::line_strong) : theme().color(Role::hover));
    p.drawRoundedRect(bounds, radius, radius);
    p.setBrush(theme().color(on && isEnabled() ? Role::on_accent : Role::ground));
    p.drawEllipse(QRectF(on ? bounds.width() - bounds.height() + pad : pad, pad, side, side));
}

void show_popup(QWidget* popup, QWidget* anchor, bool fit) {
    popup->setWindowFlags(Qt::Popup | Qt::FramelessWindowHint);
    look(popup, "popup");
    popup->adjustSize();
    if (fit) popup->resize(anchor->width(), popup->height());
    const QRect screen = anchor->screen() ? anchor->screen()->availableGeometry() : QRect(0, 0, 1 << 14, 1 << 14);
    const QPoint top = anchor->mapToGlobal(QPoint(0, 0));
    const int gap = theme().size(Size::xs);
    int y = top.y() - gap - popup->height();
    if (y < screen.top()) y = top.y() + anchor->height() + gap;
    const int x = std::clamp(top.x(), screen.left(), std::max(screen.left(), screen.right() - popup->width()));
    popup->move(x, y);
    popup->show();
}

ListEditor::ListEditor(const QString& placeholder, QWidget* parent) : QWidget(parent) {
    auto* box = column(this, Size::xs, Size::xs);
    box->setContentsMargins(0, 0, 0, 0);
    rows_ = new QVBoxLayout;
    rows_->setSpacing(theme().size(Size::xs));
    box->addLayout(rows_);
    input_ = new QLineEdit;
    input_->setPlaceholderText(placeholder);
    auto* add = new QHBoxLayout;
    add->addWidget(input_, 1);
    auto commit = [this] {
        const auto text = input_->text().trimmed();
        if (text.isEmpty()) return;
        items_.append(text);
        input_->clear();
        rebuild();
        Q_EMIT changed(items_);
    };
    add->addWidget(button(QStringLiteral("Add"), "secondary", commit));
    connect(input_, &QLineEdit::returnPressed, this, commit);
    box->addLayout(add);
}

void ListEditor::set_items(QStringList items) {
    items_ = std::move(items);
    rebuild();
}

void ListEditor::rebuild() {
    clear(rows_);
    for (int i = 0; i < items_.size(); ++i) {
        auto* row = new QWidget;
        auto* h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        h->addWidget(label(items_[i], "label"), 1);
        auto move = [this, i](int to) {
            return [this, i, to] {
                items_.move(i, to);
                rebuild();
                Q_EMIT changed(items_);
            };
        };
        h->addWidget(icon_button(Icon::ChevronUp, QStringLiteral("Move up"), i > 0 ? Callback(move(i - 1)) : nullptr));
        h->addWidget(icon_button(Icon::ChevronDown, QStringLiteral("Move down"),
                                 i + 1 < items_.size() ? Callback(move(i + 1)) : nullptr));
        h->addWidget(icon_button(Icon::X, QStringLiteral("Remove"), [this, i] {
            items_.removeAt(i);
            rebuild();
            Q_EMIT changed(items_);
        }));
        rows_->addWidget(row);
    }
}

} // namespace loa::ui
