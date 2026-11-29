#pragma once

// The theme: named colour and size roles read from a built-in TOML theme (dark or light), with the
// config's `[theme]` overrides applied, and one application stylesheet built from them. Widgets are
// styled by the `look`/`tone`/`text` properties the stylesheet selects on (see `widgets.hpp`).

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <QColor>
#include <QFont>

#include "loa/settings/settings.hpp"

class QApplication;
class QObject;

class QEvent;
class QObject;

namespace loa::ui {

#define LOA_UI_COLORS(X)                                                                                              \
    X(ground) X(side) X(card) X(raised) X(hover) X(selected) X(line) X(line_strong) X(text) X(text2) X(text3)          \
    X(accent) X(on_accent) X(ok) X(warn) X(danger) X(added_bg) X(removed_bg) X(cursor_ring) X(scrim) X(shadow)         \
    X(term0) X(term1) X(term2) X(term3) X(term4) X(term5) X(term6) X(term7) X(term8) X(term9) X(term10) X(term11)     \
    X(term12) X(term13) X(term14) X(term15)
// Text sizes, spacing, radii and layout widths, all in logical pixels.
#define LOA_UI_SIZES(X)                                                                                               \
    X(title) X(heading) X(body) X(label) X(caption) X(mono) X(xs) X(s) X(m) X(l) X(xl) X(chip) X(row) X(card_radius)  \
    X(composer_width) X(nav_width) X(list_width) X(popup_width) X(content_width) X(label_column) X(dialog_width)      \
    X(detach_width) X(detach_height) X(window_width) X(window_height) X(min_width) X(min_height) X(panel_width)      \
    X(topbar)

#define LOA_UI_ENUM(n) n,
enum class Role : std::uint8_t { LOA_UI_COLORS(LOA_UI_ENUM) };
enum class Size : std::uint8_t { LOA_UI_SIZES(LOA_UI_ENUM) };
#undef LOA_UI_ENUM
inline constexpr std::size_t ROLE_COUNT = static_cast<std::size_t>(Role::term15) + 1;
inline constexpr std::size_t SIZE_COUNT = static_cast<std::size_t>(Size::topbar) + 1;

// Alpha factors: muted text and icons, disabled controls, tinted fills, hovered fills.
enum class Alpha : std::uint8_t { muted, disabled, tint, hover };

struct Theme {
    std::string name;
    bool dark = true;
    std::array<QColor, ROLE_COUNT> colors{};
    std::array<int, SIZE_COUNT> sizes{};
    std::array<float, 4> alphas{};

    [[nodiscard]] QColor color(Role r) const { return colors[static_cast<std::size_t>(r)]; }
    [[nodiscard]] QColor color(Role r, Alpha a) const;
    [[nodiscard]] int size(Size s) const { return sizes[static_cast<std::size_t>(s)]; }
    [[nodiscard]] float alpha(Alpha a) const { return alphas[static_cast<std::size_t>(a)]; }
    // The font of text role `s` (title..mono); `mono` is the fixed-pitch family.
    [[nodiscard]] QFont font(Size s) const;
    // ANSI colour `n` (0..15) of the terminal.
    [[nodiscard]] QColor term(int n) const { return colors[static_cast<std::size_t>(Role::term0) + (n & 15)]; }
    // The stylesheet the whole application uses.
    [[nodiscard]] QString stylesheet() const;
};

// The built-in theme names: `system` follows the desktop, `dark` and `light`.
[[nodiscard]] std::span<const std::string_view> theme_names();

// The theme `appearance` names (`system` resolves by `desktop_dark`), with its overrides applied.
// Unknown themes fall back to the built-in variant; every problem is returned beside it.
[[nodiscard]] std::pair<Theme, std::vector<std::string>> load_theme(const settings::Appearance& appearance,
                                                                    bool desktop_dark);

// The active theme (built-in dark until `apply`).
[[nodiscard]] const Theme& theme();
// Makes `t` active: application palette and stylesheet.
void apply(QApplication& app, Theme t);
// The wheel guard `apply` installs: an unfocused combo or spin box passes the wheel to its parent;
// true when it consumed `e`. Exposed for tests.
bool wheel_guarded(QObject* o, QEvent* e);

// The desktop's dark preference, when it states one (Qt colour scheme, else the freedesktop portal).
[[nodiscard]] std::optional<bool> desktop_dark();
// Calls `changed` whenever the desktop preference changes; the watcher is a child of `owner`.
void watch_desktop(QObject* owner, std::function<void()> changed);

} // namespace loa::ui
