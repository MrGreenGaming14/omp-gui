// Shared settings widgets. Port of the helpers in `crates/loa-ui-settings/src/lib.rs`.

#include "settings_widgets.hpp"

#include <algorithm>

#include <QApplication>
#include <QCheckBox>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QStyle>
#include <QTextCursor>

#include "loa/ui/kit/qt.hpp"

namespace loa::ui::settings::sw {

namespace {

// Dynamic property on a row whose last layout item is the gap `box` added: iced rows of
// shrinking items pack to the left, while a Qt box spreads extra width over its children.
constexpr const char* AUTO_GAP = "loaAutoGap";

// Whether `w` takes spare row width, like an iced `Fill` element: an expanding policy (a widget
// with a layout expands when its layout does), and not pinned to one width.
bool fills_width(const QWidget& w) {
    if (w.minimumWidth() == w.maximumWidth()) return false;
    const auto policy = w.sizePolicy().horizontalPolicy();
    if ((policy & QSizePolicy::ExpandFlag) != 0) return true;
    return policy == QSizePolicy::Preferred && w.layout() && (w.layout()->expandingDirections() & Qt::Horizontal);
}

// Adds `w` to column `l`: a plain text button keeps its own width at the left, as iced buttons
// in a column do; row buttons (with their own layout) and everything else take the width.
void add_to_column(QBoxLayout& l, QWidget* w) {
    const bool button = w->inherits("QPushButton") && !w->layout();
    l.addWidget(w, 0, button ? Qt::AlignLeft : Qt::Alignment{});
}

} // namespace

QWidget* box(QBoxLayout::Direction dir, std::initializer_list<QWidget*> items, int spacing) {
    auto* w = new QWidget;
    auto* l = new QBoxLayout(dir, w);
    l->setContentsMargins(0, 0, 0, 0);
    l->setSpacing(spacing);
    bool fills = false;
    for (auto* item : items)
        if (item) {
            if (dir == QBoxLayout::TopToBottom) add_to_column(*l, item);
            else l->addWidget(item);
            fills = fills || fills_width(*item);
        }
    if (dir == QBoxLayout::LeftToRight && !fills) {
        l->addStretch(1);
        w->setProperty(AUTO_GAP, true);
    }
    return w;
}

void add(QWidget* parent, QWidget* w) {
    if (!w || !parent->layout()) return;
    auto* l = qobject_cast<QBoxLayout*>(parent->layout());
    if (!l || !parent->property(AUTO_GAP).toBool()) {
        if (l && l->direction() == QBoxLayout::TopToBottom) add_to_column(*l, w);
        else parent->layout()->addWidget(w);
        return;
    }
    if (fills_width(*w)) {
        // A filling child takes the spare width itself, as in iced.
        delete l->takeAt(l->count() - 1);
        parent->setProperty(AUTO_GAP, false);
        l->addWidget(w);
    } else {
        l->insertWidget(l->count() - 1, w);
    }
}

void stretch(QWidget* parent) {
    // The automatic trailing gap becomes the explicit one: later items go after it.
    if (parent->property(AUTO_GAP).toBool()) {
        parent->setProperty(AUTO_GAP, false);
        return;
    }
    if (auto* l = qobject_cast<QBoxLayout*>(parent->layout())) l->addStretch(1);
}

QPushButton* action(std::string_view s, ButtonKind kind, Callback on) { return kw::text_button(s, kind, std::move(on)); }

QLineEdit* field(std::string_view placeholder, std::string_view value, std::function<void(std::string)> on_input,
                 std::string_view name) {
    auto* input = new QLineEdit(qs(value));
    input->setPlaceholderText(qs(placeholder));
    input->setFont(kit::qt::font(TextRole::Body));
    input->setAccessibleName(qs(name.empty() ? placeholder : name));
    if (!name.empty()) input->setObjectName(qs(name));
    if (on_input)
        QObject::connect(input, &QLineEdit::textEdited, input, [on = std::move(on_input)](const QString& v) { on(v.toStdString()); });
    else
        input->setReadOnly(true);
    return input;
}

QCheckBox* check(bool on, std::string_view s, std::function<void(bool)> toggle) {
    auto* box = new QCheckBox(qs(s));
    box->setChecked(on);
    box->setFont(kit::qt::font(TextRole::Label));
    box->setAccessibleName(qs(s));
    if (toggle)
        QObject::connect(box, &QCheckBox::clicked, box, [t = std::move(toggle)](bool checked) { t(checked); });
    else
        box->setEnabled(false);
    return box;
}

QPlainTextEdit* editor(std::string_view text, std::string_view placeholder, std::function<void(std::string)> on_edit,
                       std::string_view name, int height) {
    auto* e = new QPlainTextEdit;
    e->setPlainText(qs(text));
    e->setPlaceholderText(qs(placeholder));
    e->setFont(kit::qt::font(TextRole::Body));
    e->setObjectName(qs(name));
    e->setAccessibleName(qs(name));
    e->setFixedHeight(height);
    if (on_edit)
        QObject::connect(e, &QPlainTextEdit::textChanged, e, [e, on = std::move(on_edit)] { on(e->toPlainText().toStdString()); });
    else
        e->setReadOnly(true);
    return e;
}

QWidget* section(std::string_view title, QWidget* body) {
    auto* w = vcol({kw::section_header(title, {}), body}, spi(SpaceRole::S));
    w->setAccessibleName(qs(title));
    return w;
}

QWidget* errors(const std::vector<std::string>& lines) {
    auto* w = new QFrame;
    w->setObjectName(QStringLiteral("settings-errors"));
    w->setAccessibleName(QStringLiteral("errors"));
    auto* l = new QVBoxLayout(w);
    l->setContentsMargins(spi(SpaceRole::S), spi(SpaceRole::S), spi(SpaceRole::S), spi(SpaceRole::S));
    l->setSpacing(spi(SpaceRole::Xs));
    for (const auto& line : lines) l->addWidget(kw::label(line, TextRole::Label, Tone::Danger));
    kit::qt::style_container(*w, Surface::ErrorBox);
    return w;
}

QScrollArea* scroll(QWidget* content, bool center) {
    auto* area = new QScrollArea;
    area->setWidgetResizable(true);
    area->setFrameShape(QFrame::NoFrame);
    auto* inner = new QWidget;
    auto* l = new QHBoxLayout(inner);
    const int m = spi(SpaceRole::M);
    l->setContentsMargins(m, m, m, m);
    if (center) {
        content->setMaximumWidth(px(theme::width(LayoutRole::ContentWidth)));
        // iced `max_width` on a filling column: as wide as allowed, not as wide as its text wants.
        content->setSizePolicy(QSizePolicy::Expanding, content->sizePolicy().verticalPolicy());
        l->addStretch(1);
        l->addWidget(content, 100, Qt::AlignTop);
        l->addStretch(1);
    } else {
        l->addWidget(content, 0, Qt::AlignTop);
    }
    area->setWidget(inner);
    // iced scrollables scroll one way and draw no fill of their own.
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    inner->setAutoFillBackground(false);
    area->viewport()->setAutoFillBackground(false);
    // An iced scrollbar floats over the right padding instead of taking width: while the Qt bar
    // shows, the right margin gives up the bar's width so the content keeps its iced width.
    auto* bar = area->verticalScrollBar();
    QObject::connect(bar, &QScrollBar::rangeChanged, inner, [l, bar, m](int, int max) {
        const int right = max > 0 ? std::max(0, m - bar->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, bar)) : m;
        if (l->contentsMargins().right() != right) l->setContentsMargins(m, m, right, m);
    });
    return area;
}

void FocusKeeper::capture(const QWidget& root) {
    name_.clear();
    cursor_ = -1;
    auto* focus = QApplication::focusWidget();
    if (!focus || !root.isAncestorOf(focus) || focus->objectName().isEmpty()) return;
    name_ = focus->objectName();
    if (auto* line = qobject_cast<QLineEdit*>(focus)) cursor_ = line->cursorPosition();
    else if (auto* text = qobject_cast<QPlainTextEdit*>(focus)) cursor_ = text->textCursor().position();
}

void FocusKeeper::restore(QWidget& root) const {
    if (name_.isEmpty()) return;
    auto* w = root.findChild<QWidget*>(name_);
    if (!w) return;
    w->setFocus();
    if (cursor_ < 0) return;
    if (auto* line = qobject_cast<QLineEdit*>(w)) line->setCursorPosition(cursor_);
    else if (auto* text = qobject_cast<QPlainTextEdit*>(w)) {
        auto c = text->textCursor();
        c.setPosition(std::min(cursor_, static_cast<int>(text->document()->characterCount()) - 1));
        text->setTextCursor(c);
    }
}

QWidget* swap_content(QWidget& host, QWidget* old, QWidget* fresh) {
    FocusKeeper keep;
    if (old) keep.capture(*old);
    // A re-render keeps the scroll offset, as an iced scrollable keeps its state across views.
    auto* old_scroll = qobject_cast<QScrollArea*>(old);
    auto* fresh_scroll = qobject_cast<QScrollArea*>(fresh);
    if (old_scroll && fresh_scroll) {
        const int y = old_scroll->verticalScrollBar()->value();
        auto* bar = fresh_scroll->verticalScrollBar();
        if (y > 0) {
            // The new range is known only once the content is laid out.
            auto* once = new QObject(bar);
            QObject::connect(bar, &QScrollBar::rangeChanged, once, [bar, once, y](int, int max) {
                bar->setValue(std::min(y, max));
                if (max > 0) once->deleteLater();
            });
        }
    }
    host.layout()->addWidget(fresh);
    if (old) {
        host.layout()->removeWidget(old);
        old->hide();
        old->deleteLater();
    }
    keep.restore(*fresh);
    return fresh;
}

} // namespace loa::ui::settings::sw
