#pragma once

// Qt rendering of the token layer: colours, fonts, the application palette, and stylesheets
// for the `style.hpp` recipes. Qt types are forward-declared; include Qt in `.cpp` files.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "loa/ui/kit/style.hpp"
#include "loa/ui/kit/theme.hpp"

class QByteArray;
class QColor;
class QFont;
class QString;
class QPalette;
class QObject;
class QWidget;

namespace loa::ui::kit::qt {

// `v` logical pixels rounded to the nearest whole pixel (inputs are non-negative sizes).
[[nodiscard]] int px(float v);
// Space role `r` in whole pixels.
[[nodiscard]] int spi(theme::SpaceRole r);
// `s` (UTF-8) as a QString.
[[nodiscard]] QString qs(std::string_view s);

[[nodiscard]] QColor qcolor(theme::Color c);
// `rgba(r, g, b, a)` for stylesheets.
[[nodiscard]] std::string css(theme::Color c);

// iced's default `LineHeight::Relative(1.3)`: a line box is this multiple of the text size.
inline constexpr float LINE_HEIGHT = 1.3F;
// One line of role `r` text as iced lays it out, in whole pixels.
[[nodiscard]] int line_height(theme::TextRole r);
// The stylesheet `padding` that gives a QLineEdit with a `border`-pixel stylesheet border (the
// app's inputs have 1) iced's text_input padding `[y, x]`: iced draws the border inside its
// padding, Qt outside, and QLineEdit adds its own text margins (1px above and below, 2px at the
// sides).
[[nodiscard]] std::string line_edit_padding(float y, float x, int border = 1);

// The UI font family for `f`: a copy of iced's family (Noto Sans, or fontconfig's `monospace`)
// whose ascent + descent is iced's line box, `LineHeight::Relative(1.3)`, with the baseline
// centred as cosmic-text centres it. Qt sizes every line by the font, so this makes labels,
// inputs and text documents lay lines out as iced does. Registered on first use.
[[nodiscard]] QString family(theme::Font f);
// `family(f)` at `size` pixels.
[[nodiscard]] QFont family_font(theme::Font f, float size);
// `source` (a TrueType/OpenType file) with its vertical metrics set to the 1.3 em line box and
// its family renamed to `prefix` + " " + family; empty when `source` is not a usable font. The
// baseline sits as cosmic-text centres it, nudged (by at most 0.05 em) so that Qt's whole-pixel
// ascent + descent rounds to iced's line box at each of `sizes`.
[[nodiscard]] QByteArray line_box_font(const QByteArray& source, const QString& prefix, std::span<const float> sizes);

// The font of text role `r`: its size in pixels and family (monospace for `Mono`).
[[nodiscard]] QFont font(theme::TextRole r, const theme::TokenSet& t);
[[nodiscard]] QFont font(theme::TextRole r);

// A `QPalette` from the colour roles.
[[nodiscard]] QPalette palette(const theme::TokenSet& t);

// Stylesheet rules for `selector` in every state of the button recipe `k`.
[[nodiscard]] std::string button_qss(ButtonKind k, const std::string& selector, const theme::TokenSet& t);
// Stylesheet rules for `selector` drawn as surface `s`.
[[nodiscard]] std::string container_qss(Surface s, const std::string& selector, const theme::TokenSet& t);
// Stylesheet rule for `selector` under the floating composer: clear at the top, fading into
// the ground (port of `loa-ui-shell` `style::composer_fade`).
[[nodiscard]] std::string composer_fade_qss(const std::string& selector, const theme::TokenSet& t);
// Application-wide rules: inputs, check boxes, combo boxes, scroll bars, tooltips, splitters.
[[nodiscard]] std::string app_qss(const theme::TokenSet& t);

// Applies `button_qss(k)` to `w` (scoped to its object name) and makes hovering repaint it.
void style_button(QWidget& w, ButtonKind k);
// The same with the padding `[y, x]` in place of the default `[Xs, S]`.
void style_button(QWidget& w, ButtonKind k, theme::SpaceRole y, theme::SpaceRole x);
// Applies `container_qss(s)` to `w` (scoped to its object name).
void style_container(QWidget& w, Surface s);
// Applies `composer_fade_qss` to `w` (scoped to its object name).
void style_composer_fade(QWidget& w);

// Makes the active token set (`theme::tokens()`) the application's: sets the `QApplication`
// palette and the application-wide stylesheet, and returns the generation applied. Widget
// stylesheets are built from the tokens when the widget is styled, so a caller that sees a new
// generation also rebuilds its views.
std::uint64_t apply_active_theme();

// The desktop's light/dark preference, or nothing when it states none (Rust's `Mode::None`,
// which follows the dark variant). Qt 6.5+ asks the platform; on Linux the freedesktop portal's
// `org.freedesktop.appearance color-scheme` is read (with a short timeout).
[[nodiscard]] std::optional<theme::Variant> desktop_variant();
// Calls `changed` whenever the desktop preference changes. The returned object owns the
// subscription; destroying it stops the calls.
[[nodiscard]] std::unique_ptr<QObject> watch_desktop_theme(std::function<void()> changed);

} // namespace loa::ui::kit::qt
