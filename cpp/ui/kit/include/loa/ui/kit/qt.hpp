#pragma once

// Qt rendering of the token layer: colours, fonts, the application palette, and stylesheets
// for the `style.hpp` recipes. Qt types are forward-declared; include Qt in `.cpp` files.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "loa/ui/kit/style.hpp"
#include "loa/ui/kit/theme.hpp"

class QColor;
class QFont;
class QPalette;
class QObject;
class QWidget;

namespace loa::ui::kit::qt {

[[nodiscard]] QColor qcolor(theme::Color c);
// `rgba(r, g, b, a)` for stylesheets.
[[nodiscard]] std::string css(theme::Color c);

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
