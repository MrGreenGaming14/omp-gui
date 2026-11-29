#include "loa/ui/kit/widgets.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QWheelEvent>
#include <QVBoxLayout>

#include "loa/ui/kit/layout_button.hpp"
#include "loa/ui/kit/qt.hpp"

namespace loa::ui::kit::widgets {
namespace {

using theme::SpaceRole;
using theme::TextRole;

using loa::ui::kit::qt::spi;
using loa::ui::kit::qt::qs;

void apply_label_style(QLabel& l, TextRole r, Tone tone) {
    l.setFont(qt::font(r));
    QPalette p = l.palette();
    p.setColor(QPalette::WindowText, qt::qcolor(kit::color(tone)));
    l.setPalette(p);
    // A label inside a button would otherwise inherit its ButtonText role and lose its tone.
    l.setForegroundRole(QPalette::WindowText);
}

QLabel* icon_label(Icon i, TextRole size, Tone tone, QWidget* parent = nullptr) {
    auto* l = new QLabel(parent);
    l->setPixmap(tinted(i, size, tone));
    l->setAccessibleName(qs(icon_file(i)));
    return l;
}

void connect_click(QPushButton* b, Callback on) {
    b->setEnabled(static_cast<bool>(on));
    if (on) QObject::connect(b, &QPushButton::clicked, b, [on = std::move(on)] { on(); });
}

// A row button with arbitrary content (`row_button` in Rust).
QPushButton* row_button(QLayout* content, bool selected, Callback on, QWidget* parent) {
    auto* b = new LayoutButton(parent);
    b->setLayout(content);
    content->setContentsMargins(spi(SpaceRole::S), spi(SpaceRole::Xs), spi(SpaceRole::S), spi(SpaceRole::Xs));
    b->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    b->setMinimumHeight(content->sizeHint().height());
    qt::style_button(*b, ButtonKind::row(selected));
    connect_click(b, std::move(on));
    return b;
}

class Meter final : public QWidget {
  public:
    Meter(float fraction, QWidget* parent) : QWidget(parent), fraction_(std::clamp(fraction, 0.0F, 1.0F)) {
        setAccessibleName(QStringLiteral("meter"));
        setFixedHeight(static_cast<int>(std::lround(theme::sp(SpaceRole::Xs) + 2.0F)));
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

  protected:
    void paintEvent(QPaintEvent*) override {
        const auto t = theme::tokens();
        const qreal r = std::min<qreal>(t->radius(theme::RadiusRole::Dot), height() / 2.0);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(qt::qcolor(t->color(theme::ColorRole::LineStrong)));
        p.drawRoundedRect(rect(), r, r);
        p.setBrush(qt::qcolor(t->color(meter_role(fraction_))));
        p.drawRoundedRect(QRectF(0, 0, std::max<qreal>(1.0, width() * fraction_), height()), r, r);
    }

  private:
    float fraction_;
};

} // namespace

QLabel* label(std::string_view s, TextRole r, Tone tone, QWidget* parent) {
    auto* l = new QLabel(qs(s), parent);
    apply_label_style(*l, r, tone);
    return l;
}

QWidget* card(QWidget* content, QWidget* parent) {
    auto* c = new QWidget(parent);
    c->setAccessibleName(QStringLiteral("card"));
    auto* layout = new QVBoxLayout(c);
    const int m = spi(SpaceRole::M);
    layout->setContentsMargins(m, m, m, m);
    layout->addWidget(content);
    qt::style_container(*c, Surface::Card);
    return c;
}

QWidget* badge(std::string_view s, Tone tone, QWidget* parent) {
    auto* c = new QWidget(parent);
    c->setAccessibleName(qs(s));
    auto* layout = new QHBoxLayout(c);
    layout->setContentsMargins(spi(SpaceRole::Xs), 0, spi(SpaceRole::Xs), 0);
    layout->addWidget(label(s, TextRole::Caption, tone));
    qt::style_container(*c, Surface::Badge);
    return c;
}

QPushButton* text_button(std::string_view s, ButtonKind kind, Callback on, QWidget* parent) {
    auto* b = new QPushButton(qs(s), parent);
    b->setFont(qt::font(TextRole::Label));
    qt::style_button(*b, kind);
    connect_click(b, std::move(on));
    return b;
}

QPushButton* icon_button(Icon icon, std::string_view tip, Callback on, QWidget* parent) {
    return icon_button(icon, TextRole::Body, tip, std::move(on), parent);
}

QPushButton* icon_button(Icon icon, TextRole size, std::string_view tip, Callback on, QWidget* parent) {
    auto* b = new QPushButton(parent);
    b->setIcon(qicon(icon, size, Tone::Muted));
    const int s = static_cast<int>(std::lround(theme::text_size(size)));
    b->setIconSize(QSize(s, s));
    b->setToolTip(qs(tip));
    b->setAccessibleName(qs(tip));
    qt::style_button(*b, ButtonKind::ghost());
    // Rust pads it Xs all round; the ghost look pads S across.
    const int pad = spi(SpaceRole::Xs);
    b->setFixedSize(s + 2 * pad, s + 2 * pad);
    connect_click(b, std::move(on));
    return b;
}

QPushButton* menu_row(std::optional<Icon> icon, std::string_view s, bool selected, Callback on, QWidget* parent) {
    auto* r = new QHBoxLayout;
    r->setSpacing(spi(SpaceRole::S));
    if (icon) r->addWidget(icon_label(*icon, TextRole::Body, Tone::Muted));
    r->addWidget(label(s, TextRole::Body, Tone::Normal), 1);
    auto* b = row_button(r, selected, std::move(on), parent);
    b->setAccessibleName(qs(s));
    return b;
}

QPushButton* two_line_row(std::string_view title, std::string_view detail, bool selected, Callback on, QWidget* parent) {
    auto* c = new QVBoxLayout;
    c->setSpacing(0);
    c->addWidget(label(title, TextRole::Body, Tone::Normal));
    c->addWidget(label(detail, TextRole::Caption, Tone::Faint));
    auto* b = row_button(c, selected, std::move(on), parent);
    b->setAccessibleName(qs(title));
    return b;
}

QWidget* mono_block(std::string_view s, QWidget* parent) {
    auto* c = new QWidget(parent);
    c->setAccessibleName(QStringLiteral("mono block"));
    auto* layout = new QVBoxLayout(c);
    const int m = spi(SpaceRole::S);
    layout->setContentsMargins(m, m, m, m);
    auto* l = label(s, TextRole::Mono, Tone::Normal);
    l->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(l);
    qt::style_container(*c, Surface::Well);
    return c;
}

theme::ColorRole meter_role(float fraction) {
    const float f = std::clamp(fraction, 0.0F, 1.0F);
    if (f >= 0.8F) return theme::ColorRole::Danger;
    if (f >= 0.5F) return theme::ColorRole::Warn;
    return theme::ColorRole::Accent;
}

QWidget* meter(float fraction, QWidget* parent) { return new Meter(fraction, parent); }

namespace {
class Dot final : public QWidget {
  public:
    Dot(Tone tone, QWidget* parent) : QWidget(parent), tone_(tone) {
        setAccessibleName(QStringLiteral("status"));
        const int d = static_cast<int>(std::lround(theme::sp(SpaceRole::Xs) + 2.0F));
        setFixedSize(d, d);
    }

  protected:
    void paintEvent(QPaintEvent*) override {
        const qreal r = std::min<qreal>(theme::tokens()->radius(theme::RadiusRole::Dot), width() / 2.0);
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(qt::qcolor(color(tone_)));
        p.drawRoundedRect(rect(), r, r);
    }

  private:
    Tone tone_;
};
} // namespace

QWidget* dot(Tone tone, QWidget* parent) { return new Dot(tone, parent); }

QWidget* section_header(std::string_view title, const std::vector<QWidget*>& actions, QWidget* parent) {
    auto* w = new QWidget(parent);
    w->setAccessibleName(qs(title));
    auto* r = new QHBoxLayout(w);
    r->setContentsMargins(0, 0, 0, 0);
    r->setSpacing(spi(SpaceRole::S));
    r->addWidget(label(title, TextRole::Heading, Tone::Normal));
    r->addStretch(1);
    for (auto* a : actions) r->addWidget(a);
    return w;
}

QWidget* status_row(Icon icon, std::string_view name, std::string_view status, Tone tone, std::optional<std::string_view> detail,
                    QWidget* parent) {
    auto* w = new QWidget(parent);
    w->setAccessibleName(qs(name));
    auto* r = new QHBoxLayout(w);
    r->setContentsMargins(0, 0, 0, 0);
    r->setSpacing(spi(SpaceRole::S));
    r->addWidget(icon_label(icon, TextRole::Body, Tone::Muted));
    r->addWidget(label(name, TextRole::Body, Tone::Normal));
    r->addStretch(1);
    if (detail) r->addWidget(label(*detail, TextRole::Caption, Tone::Faint));
    r->addWidget(label(status, TextRole::Label, tone));
    return w;
}

QWidget* empty_state(Icon icon, std::string_view title, std::string_view hint, QWidget* parent) {
    auto* w = new QWidget(parent);
    w->setAccessibleName(qs(title));
    auto* c = new QVBoxLayout(w);
    c->setSpacing(spi(SpaceRole::S));
    c->addStretch(1);
    c->addWidget(icon_label(icon, TextRole::Title, Tone::Faint), 0, Qt::AlignHCenter);
    c->addWidget(label(title, TextRole::Heading, Tone::Normal), 0, Qt::AlignHCenter);
    c->addWidget(label(hint, TextRole::Label, Tone::Muted), 0, Qt::AlignHCenter);
    c->addStretch(1);
    return w;
}

QWidget* collapsible(std::string_view title, bool open, Callback toggle, QWidget* body, QWidget* parent) {
    auto* w = new QWidget(parent);
    w->setAccessibleName(qs(title));
    auto* c = new QVBoxLayout(w);
    c->setContentsMargins(0, 0, 0, 0);
    c->setSpacing(spi(SpaceRole::Xs));
    auto* r = new QHBoxLayout;
    r->setContentsMargins(0, 0, 0, 0);
    r->setSpacing(spi(SpaceRole::Xs));
    r->addWidget(icon_label(open ? Icon::ChevronDown : Icon::ChevronRight, TextRole::Caption, Tone::Muted));
    r->addWidget(label(title, TextRole::Label, Tone::Muted), 1);
    auto* head = new LayoutButton;
    head->setLayout(r);
    head->setMinimumHeight(r->sizeHint().height());
    head->setAccessibleName(qs(title));
    qt::style_button(*head, ButtonKind::flat());
    connect_click(head, std::move(toggle));
    c->addWidget(head);
    if (body) {
        c->addWidget(body);
        body->setVisible(open);
    }
    return w;
}

QWidget* tab_strip(const std::vector<Tab>& tabs, QWidget* parent) {
    auto* w = new QWidget(parent);
    w->setAccessibleName(QStringLiteral("tabs"));
    auto* r = new QHBoxLayout(w);
    r->setContentsMargins(0, 0, 0, 0);
    r->setSpacing(spi(SpaceRole::Xs));
    for (const auto& t : tabs) {
        auto* pill = new QPushButton(qs(t.label));
        pill->setFont(qt::font(TextRole::Label));
        if (t.icon) {
            // Qt puts a fixed 4px between a push button's icon and text; Rust's pill row spaces them Xs.
            // The icon pixmap carries the difference as transparent space on its right.
            constexpr int QT_ICON_TEXT_GAP = 4;
            const int s = static_cast<int>(std::lround(theme::text_size(TextRole::Label)));
            const int extra = std::max(0, spi(SpaceRole::Xs) - QT_ICON_TEXT_GAP);
            const QIcon base = qicon(*t.icon, TextRole::Label, t.active ? Tone::Normal : Tone::Muted);
            QIcon padded;
            for (const auto mode : {QIcon::Normal, QIcon::Disabled}) {
                const qreal dpr = 2.0;
                QPixmap wide(QSize(s + extra, s) * dpr);
                wide.setDevicePixelRatio(dpr);
                wide.fill(Qt::transparent);
                QPainter p(&wide);
                p.drawPixmap(0, 0, base.pixmap(QSize(s, s), dpr, mode));
                p.end();
                padded.addPixmap(wide, mode);
            }
            pill->setIcon(padded);
            pill->setIconSize(QSize(s + extra, s));
        }
        qt::style_button(*pill, ButtonKind::tab(t.active));
        connect_click(pill, t.on);
        r->addWidget(pill);
        if (t.trailing) r->addWidget(t.trailing);
    }
    r->addStretch(1);
    return w;
}

namespace {
// Turns the vertical wheel over a horizontal strip into sideways scrolling (Rust `wheel_tabs`).
class SidewaysWheel final : public QObject {
  public:
    SidewaysWheel(QScrollArea* area, int* offset) : QObject(area), area_(area), offset_(offset) {}
    bool eventFilter(QObject*, QEvent* e) override {
        if (e->type() != QEvent::Wheel) return false;
        const auto* w = static_cast<QWheelEvent*>(e);
        const QPoint px = w->pixelDelta();
        const QPoint deg = w->angleDelta();
        // A wheel notch (120 eighths of a degree) is one line, 40 px like Rust's `WHEEL_LINE`.
        const int dy = !px.isNull() ? (px.y() != 0 ? px.y() : px.x()) : (deg.y() != 0 ? deg.y() : deg.x()) * 40 / 120;
        auto* bar = area_->horizontalScrollBar();
        bar->setValue(bar->value() - dy);
        if (offset_) *offset_ = bar->value();
        return true;
    }

  private:
    QScrollArea* area_;
    int* offset_;
};
}  // namespace

QWidget* scrolling_strip(QWidget* strip, int* offset, QWidget* parent) {
    auto* area = new QScrollArea(parent);
    area->setAccessibleName(QStringLiteral("tab scroller"));
    area->setFrameShape(QFrame::NoFrame);
    area->setWidgetResizable(true);
    area->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    auto* bar = area->horizontalScrollBar();
    bar->setProperty("loaThin", true);
    area->setStyleSheet(QStringLiteral("QScrollArea, QScrollArea > QWidget > QWidget { background: transparent; }"));
    area->setWidget(strip);
    // Room for the strip plus the thin bar below it, so the bar never covers a tab.
    const int thin = std::max(1, static_cast<int>(std::lround(theme::sp(SpaceRole::Xs) / 2.0F)));
    area->setFixedHeight(strip->sizeHint().height() + thin);
    area->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    area->setMinimumWidth(0);
    area->viewport()->installEventFilter(new SidewaysWheel(area, offset));
    if (offset) {
        // Only user scrolling moves the remembered offset; layout passes (which clamp) re-apply it.
        QObject::connect(bar, &QScrollBar::rangeChanged, bar, [bar, offset](int, int) { bar->setValue(*offset); });
        QObject::connect(bar, &QScrollBar::actionTriggered, bar, [bar, offset](int) { *offset = bar->sliderPosition(); });
    }
    return area;
}

QWidget* side_nav(std::optional<std::string_view> title, const std::vector<NavItem>& items, QWidget* body, QWidget* parent) {
    auto* w = new QWidget(parent);
    w->setAccessibleName(QStringLiteral("side nav"));
    auto* r = new QHBoxLayout(w);
    r->setContentsMargins(0, 0, 0, 0);
    r->setSpacing(0);
    auto* nav = new QWidget;
    nav->setAccessibleName(QStringLiteral("navigation"));
    qt::style_container(*nav, Surface::Side);
    nav->setFixedWidth(static_cast<int>(std::lround(theme::tokens()->layout_size(theme::LayoutRole::NavWidth) * 0.75F)));
    auto* col = new QVBoxLayout(nav);
    const int s = spi(SpaceRole::S);
    col->setContentsMargins(s, s, s, s);
    col->setSpacing(spi(SpaceRole::Xs));
    if (title) {
        auto* heading = label(*title, TextRole::Heading, Tone::Normal);
        heading->setContentsMargins(s, s, s, s);
        col->addWidget(heading);
    }
    std::optional<std::string_view> group;
    for (const auto& item : items) {
        if (item.group && item.group != group) {
            group = item.group;
            auto* heading = label(*group, TextRole::Caption, Tone::Faint);
            heading->setContentsMargins(s, s, s, s);
            col->addWidget(heading);
        }
        col->addWidget(menu_row(std::nullopt, item.label, item.selected, item.on));
    }
    col->addStretch(1);
    r->addWidget(nav);
    auto* divider = new QFrame;
    divider->setFrameShape(QFrame::VLine);
    // One plain pixel in the rule colour (Rust `rule::vertical(1).style(style::rule)`).
    divider->setFrameShadow(QFrame::Plain);
    divider->setStyleSheet(QString::fromStdString(std::format("color: {};", qt::css(theme::tokens()->color(theme::ColorRole::Line)))));
    r->addWidget(divider);
    auto* content = new QWidget;
    auto* inner = new QVBoxLayout(content);
    const int l = spi(SpaceRole::L);
    inner->setContentsMargins(l, l, l, l);
    inner->addWidget(body);
    r->addWidget(content, 1);
    return w;
}

float splitter_width() { return theme::sp(SpaceRole::Xs) + 2.0F; }

// ---- form.hpp ------------------------------------------------------------------------------

// iced's default text size, for widgets Rust leaves unsized.
constexpr float ICED_TEXT_SIZE = 16.0F;

namespace {
// Rust `text_input` without `.size()`, padded `S`.
void iced_input(QLineEdit& input) {
    input.setFont(qt::family_font(theme::tokens()->font(TextRole::Body), ICED_TEXT_SIZE));
    input.setStyleSheet(QString::fromStdString("QLineEdit { " + qt::line_edit_padding(theme::sp(SpaceRole::S), theme::sp(SpaceRole::S)) + "}"));
}
} // namespace

QWidget* form_view(const Form& form, const std::map<std::string, std::string, std::less<>>& errors,
                   std::function<void(std::string_view, std::string)> on_edit, std::function<void()> on_submit, QWidget* parent) {
    const auto t = theme::tokens();
    auto* w = new QWidget(parent);
    w->setAccessibleName(QStringLiteral("form"));
    auto* col = new QVBoxLayout(w);
    col->setContentsMargins(0, 0, 0, 0);
    col->setSpacing(spi(SpaceRole::S));
    auto edit = std::make_shared<decltype(on_edit)>(std::move(on_edit));
    auto submit = std::make_shared<std::function<void()>>(std::move(on_submit));
    for (const auto& f : form.fields()) {
        auto* row = new QHBoxLayout;
        row->setSpacing(spi(SpaceRole::M));
        auto* name = label(f.label, TextRole::Label, Tone::Muted);
        name->setFixedWidth(static_cast<int>(std::lround(t->layout_size(theme::LayoutRole::LabelColumn))));
        row->addWidget(name);
        auto* field = new QVBoxLayout;
        field->setSpacing(0);
        auto* input = new QLineEdit(QString::fromStdString(form.get(f.key)));
        iced_input(*input);
        input->setPlaceholderText(qs(f.placeholder));
        input->setAccessibleName(qs(f.label));
        const std::string_view key = f.key;
        QObject::connect(input, &QLineEdit::textEdited, input, [edit, key](const QString& v) {
            if (*edit) (*edit)(key, v.toStdString());
        });
        QObject::connect(input, &QLineEdit::returnPressed, input, [submit] {
            if (*submit) (*submit)();
        });
        field->addWidget(input);
        if (const auto e = errors.find(f.key); e != errors.end()) {
            // iced wraps a long error under its field instead of widening the form.
            auto* error = label(e->second, TextRole::Caption, Tone::Danger);
            error->setWordWrap(true);
            field->addWidget(error);
        }
        row->addLayout(field, 1);
        col->addLayout(row);
    }
    return w;
}

QWidget* reorder(std::size_t index, std::size_t len, const std::function<void(std::size_t, std::size_t)>& on_move, QWidget* parent) {
    auto* w = new QWidget(parent);
    auto* r = new QHBoxLayout(w);
    r->setContentsMargins(0, 0, 0, 0);
    auto arrow = [&](Icon icon, std::string_view tip, std::optional<std::size_t> to) {
        Callback cb;
        if (to && on_move) cb = [on_move, index, to = *to] { on_move(index, to); };
        r->addWidget(icon_button(icon, tip, std::move(cb)));
    };
    arrow(Icon::ChevronUp, "Move up", index > 0 ? std::optional(index - 1) : std::nullopt);
    arrow(Icon::ChevronDown, "Move down", index + 1 < len ? std::optional(index + 1) : std::nullopt);
    return w;
}

QWidget* list_editor(std::span<const std::string> items, std::function<void(std::size_t)> on_remove,
                     std::function<void(std::size_t, std::size_t)> on_move, std::string_view draft,
                     std::function<void(std::string)> on_draft, std::function<void()> on_add, QWidget* parent) {
    auto* w = new QWidget(parent);
    w->setAccessibleName(QStringLiteral("list editor"));
    auto* col = new QVBoxLayout(w);
    col->setContentsMargins(0, 0, 0, 0);
    col->setSpacing(spi(SpaceRole::Xs));
    for (std::size_t i = 0; i < items.size(); ++i) {
        auto* row = new QHBoxLayout;
        row->addWidget(label(items[i], TextRole::Body, Tone::Normal), 1);
        if (on_move) row->addWidget(reorder(i, items.size(), on_move));
        Callback remove;
        if (on_remove) remove = [on_remove, i] { on_remove(i); };
        row->addWidget(icon_button(Icon::X, "Remove", std::move(remove)));
        col->addLayout(row);
    }
    auto* add_row = new QHBoxLayout;
    add_row->setSpacing(spi(SpaceRole::S));
    auto* input = new QLineEdit(qs(draft));
    input->setAccessibleName(QStringLiteral("new item"));
    iced_input(*input);
    auto add = std::make_shared<std::function<void()>>(std::move(on_add));
    if (on_draft) QObject::connect(input, &QLineEdit::textEdited, input, [on_draft = std::move(on_draft)](const QString& v) { on_draft(v.toStdString()); });
    QObject::connect(input, &QLineEdit::returnPressed, input, [add] {
        if (*add) (*add)();
    });
    add_row->addWidget(input, 1);
    auto* add_button = new QPushButton;
    add_button->setIcon(qicon(Icon::Plus, TextRole::Body, Tone::Normal));
    add_button->setAccessibleName(QStringLiteral("Add"));
    qt::style_button(*add_button, ButtonKind::secondary());
    connect_click(add_button, [add] {
        if (*add) (*add)();
    });
    add_row->addWidget(add_button);
    col->addLayout(add_row);
    return w;
}

QWidget* picker_view(std::string_view current, bool open, const std::vector<PickerRow>& rows, std::function<void(PickerMsg)> on,
                     QWidget* parent) {
    const auto t = theme::tokens();
    auto shared = std::make_shared<std::function<void(PickerMsg)>>(std::move(on));
    auto send = [shared](PickerMsg m) -> Callback {
        if (!*shared) return {};
        return [shared, m] { (*shared)(m); };
    };
    auto* hr = new QHBoxLayout;
    hr->setSpacing(spi(SpaceRole::Xs));
    hr->addWidget(label(current, TextRole::Label, Tone::Normal));
    hr->addWidget(icon_label(Icon::ChevronDown, TextRole::Caption, Tone::Muted));
    auto* head = new LayoutButton;
    head->setLayout(hr);
    hr->setContentsMargins(spi(SpaceRole::S), spi(SpaceRole::Xs), spi(SpaceRole::S), spi(SpaceRole::Xs));
    head->setMinimumSize(hr->sizeHint());
    head->setAccessibleName(qs(current));
    qt::style_button(*head, ButtonKind::ghost());
    connect_click(head, send(PickerMsg::toggle()));

    QWidget* menu = nullptr;
    if (open) {
        menu = new QWidget;
        menu->setAccessibleName(QStringLiteral("picker menu"));
        auto* col = new QVBoxLayout(menu);
        const int pad = spi(SpaceRole::Xs);
        col->setContentsMargins(pad, pad, pad, pad);
        col->setSpacing(static_cast<int>(std::lround(theme::sp(SpaceRole::Xs) / 2.0F)));
        for (std::size_t i = 0; i < rows.size(); ++i) col->addWidget(menu_row(rows[i].icon, rows[i].text, rows[i].selected, send(PickerMsg::pick(i))));
        menu->setFixedWidth(static_cast<int>(std::lround(t->layout_size(theme::LayoutRole::PopupWidth) / 2.0F)));
        qt::style_container(*menu, Surface::Popup);
    }
    auto* p = new Popover(head, menu, parent);
    p->own_width();
    return p;
}

QPushButton* row_button(QWidget* content, bool selected, Callback on, int height) {
    auto* b = new LayoutButton;
    b->setAccessibleName(QStringLiteral("row"));
    b->setFlat(true);
    auto* l = new QHBoxLayout(b);
    l->setContentsMargins(spi(SpaceRole::S), 0, spi(SpaceRole::S), 0);
    l->addWidget(content);
    b->setFixedHeight(height);
    qt::style_button(*b, ButtonKind::row(selected));
    QObject::connect(b, &QPushButton::clicked, b, std::move(on));
    return b;
}

QScrollArea* scroll_area(QWidget* owner, std::string_view name) {
    auto* l = new QVBoxLayout(owner);
    l->setContentsMargins(0, 0, 0, 0);
    auto* s = new QScrollArea(owner);
    s->setWidgetResizable(true);
    s->setFrameShape(QFrame::NoFrame);
    s->setAccessibleName(qs(name));
    s->viewport()->setAutoFillBackground(false);
    s->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
    l->addWidget(s);
    return s;
}

void set_rows(QScrollArea* scroll, const std::vector<QWidget*>& rows, int inset) {
    auto* col = new QWidget;
    auto* l = new QVBoxLayout(col);
    l->setContentsMargins(inset, 0, inset, 0);
    l->setSpacing(0);
    for (auto* r : rows) l->addWidget(r);
    l->addStretch(1);
    // Deferred: a render can run inside Qt's own walk over these widgets (a resize while showing).
    if (auto* old = scroll->takeWidget()) {
        old->hide();
        old->deleteLater();
    }
    scroll->setWidget(col);
    col->setAutoFillBackground(false); // setWidget turns it on; keep the surface showing through
}

} // namespace loa::ui::kit::widgets
