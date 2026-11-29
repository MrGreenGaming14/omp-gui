#pragma once

// Lucide line icons (ISC, see `LICENSE-lucide`), compiled in as Qt resources and tinted at draw time.

#include <cstdint>
#include <string_view>

#include <QColor>
#include <QIcon>
#include <QImage>
#include <QPixmap>

#include "kit/theme.hpp"

namespace loa::ui {

#define LOA_UI_ICONS(F)                                                                                              \
    F(ArrowUp, "arrow-up") F(Bot, "bot") F(Brain, "brain") F(Check, "check") F(ChevronDown, "chevron-down")            \
    F(ChevronLeft, "chevron-left") F(ChevronRight, "chevron-right") F(ChevronUp, "chevron-up")                        \
    F(CircleDot, "circle-dot") F(Cpu, "cpu") F(ExternalLink, "external-link") F(FileText, "file-text")                \
    F(Files, "files") F(Folder, "folder") F(Gauge, "gauge") F(GitCompare, "git-compare") F(GitFork, "git-fork")       \
    F(Globe, "globe") F(Image, "image") F(LoaderCircle, "loader-circle") F(Maximize, "maximize-2")                    \
    F(Minimize, "minimize-2") F(Monitor, "monitor") F(PanelRight, "panel-right")                                      \
    F(PanelRightClose, "panel-right-close") F(Pin, "pin") F(Plus, "plus") F(Search, "search")                         \
    F(Settings, "settings-2") F(Shield, "shield") F(SlidersHorizontal, "sliders-horizontal")                          \
    F(Sparkles, "sparkles") F(Square, "square") F(Terminal, "terminal") F(TriangleAlert, "triangle-alert")            \
    F(Wrench, "wrench") F(X, "x")

#define LOA_UI_ICON_ENUM(n, f) n,
enum class Icon : std::uint8_t { LOA_UI_ICONS(LOA_UI_ICON_ENUM) };
#undef LOA_UI_ICON_ENUM

// The Lucide file stem (`chevron-down`).
[[nodiscard]] std::string_view icon_file(Icon i);
// `icon` square at `size` pixels in `color`.
[[nodiscard]] QImage render_icon(Icon icon, int size, const QColor& color);
// `icon` at text size `size` in `role`.
[[nodiscard]] QPixmap pixmap(Icon icon, Size size = Size::body, Role role = Role::text);
// A button icon in `role`, at the disabled alpha when disabled.
[[nodiscard]] QIcon qicon(Icon icon, Size size = Size::body, Role role = Role::text2);

} // namespace loa::ui
