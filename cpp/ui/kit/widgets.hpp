#pragma once

// Shared widgets. Looks come from the application stylesheet (`Theme::stylesheet`) through the
// `look`, `tone` and `text` properties; nothing here sets a colour or size literal.

#include <functional>
#include <vector>

#include <QAbstractButton>
#include <QFrame>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QStringList>

#include "kit/icons.hpp"
#include "kit/theme.hpp"

class QLayout;
class QLineEdit;
class QVBoxLayout;

namespace loa::ui {

using Callback = std::function<void()>;

// Sets a style property (`look`, `tone`, `text`) and repolishes `w` so the stylesheet applies.
void style(QWidget* w, const char* property, const char* value);
// `look` container or button kind: card, raised, popup, well, error, side, ground, scrim, attention,
// selected; primary, accent, danger, secondary, ghost, row, tab, flat.
inline void look(QWidget* w, const char* l) { style(w, "look", l); }

// `text` at text role `size` (title, heading, body, label, caption, mono) in `tone` (muted, faint,
// ok, warn, danger, accent; null for the text colour).
[[nodiscard]] QLabel* label(const QString& text, const char* size = "body", const char* tone = nullptr,
                            QWidget* parent = nullptr);
// A button of `kind`; disabled without `on`.
[[nodiscard]] QPushButton* button(const QString& text, const char* kind, Callback on, QWidget* parent = nullptr);
// A ghost icon button with a tooltip; disabled without `on`.
[[nodiscard]] QPushButton* icon_button(Icon icon, const QString& tip, Callback on, QWidget* parent = nullptr);
// A checkable full-width row: a title over an optional faint detail.
[[nodiscard]] QPushButton* row_button(const QString& title, const QString& detail, bool selected, Callback on,
                                      QWidget* parent = nullptr);
// A horizontal (or vertical) one-pixel rule.
[[nodiscard]] QFrame* rule(bool vertical = false);
// `content` in a card with `m` padding.
[[nodiscard]] QFrame* card(QWidget* content, const char* kind = "card");
// A small round status light.
[[nodiscard]] QWidget* dot(Role role, QWidget* parent = nullptr);
// A title with trailing actions.
[[nodiscard]] QWidget* section_header(const QString& title, const std::vector<QWidget*>& actions = {});
// An icon, a title and a faint hint, centred.
[[nodiscard]] QWidget* empty_state(Icon icon, const QString& title, const QString& hint);
// A frameless scroll area over `content`, resizing it to the width.
[[nodiscard]] QScrollArea* scroller(QWidget* content);
// Deletes every item and widget of `layout`.
void clear(QLayout* layout);
// A vertical layout on `w` with `margin` and `spacing` from the theme sizes.
QVBoxLayout* column(QWidget* w, Size margin = Size::m, Size spacing = Size::s);

// A usage bar: accent below half, warn from half, danger from 80%.
class Meter : public QWidget {
  public:
    explicit Meter(QWidget* parent = nullptr);
    void set(float fraction);
    [[nodiscard]] QSize sizeHint() const override;

  protected:
    void paintEvent(QPaintEvent*) override;

  private:
    float fraction_ = 0;
};

// An on/off switch: a pill twice as wide as high with a round knob.
class Toggler : public QAbstractButton {
  public:
    explicit Toggler(QWidget* parent = nullptr);
    [[nodiscard]] QSize sizeHint() const override;

  protected:
    void paintEvent(QPaintEvent*) override;
};

// Shows `popup` (a `Qt::Popup` window, dismissed by an outside click) above `anchor`, or below when
// there is no room; `fit` gives it the anchor's width.
void show_popup(QWidget* popup, QWidget* anchor, bool fit = false);

// Rows of strings with remove and up/down buttons, then an input that adds one.
class ListEditor : public QWidget {
    Q_OBJECT
  public:
    explicit ListEditor(const QString& placeholder, QWidget* parent = nullptr);
    void set_items(QStringList items);
    [[nodiscard]] const QStringList& items() const { return items_; }

  Q_SIGNALS:
    void changed(const QStringList& items);

  private:
    void rebuild();
    QStringList items_;
    QVBoxLayout* rows_;
    QLineEdit* input_;
};

} // namespace loa::ui
