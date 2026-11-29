#include "loa/ui/kit/qt.hpp"

#include "loa/ui/kit/icons.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <format>
#include <optional>

#include <QColor>
#include <QDir>
#include <QFileInfo>
#include <QImage>
#include <QFont>
#include <QFontDatabase>
#include <QApplication>
#include <QGuiApplication>
#include <QStyleHints>
#include <QPalette>
#include <QWidget>

namespace loa::ui::kit::qt {

int px(float v) { return static_cast<int>(std::lround(v)); }
int spi(theme::SpaceRole r) { return px(theme::sp(r)); }
QString qs(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

namespace {

using theme::ColorRole;
using theme::TokenSet;

// A PNG of `icon` in `color` at `size` pixels, for stylesheet `image` properties (stylesheets
// take files only). One file per icon, colour and size in the temp directory, written once.
std::string icon_png(loa::view::theme::Icon icon, theme::Color color, int size) {
    const auto stem = icon_file(icon);
    const auto path = QDir::temp().filePath(QStringLiteral("loa-%1-%2-%3.png")
                                                .arg(QString::fromUtf8(stem.data(), static_cast<qsizetype>(stem.size())))
                                                .arg(qcolor(color).rgba(), 8, 16, QLatin1Char('0'))
                                                .arg(size));
    if (!QFileInfo::exists(path)) render_icon(icon, size, color).save(path);
    return path.toStdString();
}

std::string rule(const std::string& sel, std::optional<theme::Color> bg, std::optional<theme::Color> fg,
                 const theme::Border& border, const std::string& extra = {}) {
    std::string body;
    body += "background: " + (bg ? css(*bg) : std::string("transparent")) + "; ";
    if (fg) body += "color: " + css(*fg) + "; ";
    body += std::format("border: {}px solid {}; border-radius: {}px; ", px(border.width), css(border.color), px(border.radius));
    return sel + " { " + body + extra + "}\n";
}

// The selector that scopes a widget's own stylesheet to it: a `loa_kit` id property set once per
// widget. Scoping by object name broke twice: names that are not CSS identifiers ("picker menu")
// make `#name` invalid, so Qt drops the whole stylesheet, and a widget renamed after it was styled
// (the send button, the panel's detach button) silently lost its look. The id never changes.
std::string scoped(QWidget& w) {
    static std::atomic<unsigned> next{0};
    const char* key = "loa_kit";
    auto id = w.property(key).toString();
    if (id.isEmpty()) {
        id = QString::fromStdString(std::format("k{}", next++));
        w.setProperty(key, id);
    }
    // Unnamed widgets keep a readable name for the layout lint and accessibility tools.
    if (w.objectName().isEmpty()) w.setObjectName(QStringLiteral("loa_kit_") + id.mid(1));
    return "*[loa_kit=\"" + id.toStdString() + "\"]";
}

} // namespace

QColor qcolor(theme::Color c) { return QColor::fromRgbF(c.r, c.g, c.b, c.a); }

std::string css(theme::Color c) {
    auto b = [](float v) { return std::clamp(px(v * 255.0F), 0, 255); };
    return std::format("rgba({}, {}, {}, {})", b(c.r), b(c.g), b(c.b), b(c.a));
}

QFont font(theme::TextRole r, const TokenSet& t) { return family_font(t.font(r), t.text_size(r)); }

QFont font(theme::TextRole r) { return font(r, *theme::tokens()); }

QPalette palette(const TokenSet& t) {
    QPalette p;
    auto set = [&p](QPalette::ColorRole r, theme::Color c) { p.setColor(r, qcolor(c)); };
    set(QPalette::Window, t.color(ColorRole::Ground));
    set(QPalette::WindowText, t.color(ColorRole::Text));
    set(QPalette::Base, t.color(ColorRole::Side));
    set(QPalette::AlternateBase, t.color(ColorRole::Card));
    set(QPalette::ToolTipBase, t.color(ColorRole::Raised));
    set(QPalette::ToolTipText, t.color(ColorRole::Text));
    set(QPalette::PlaceholderText, t.color(ColorRole::Text3));
    set(QPalette::Text, t.color(ColorRole::Text));
    set(QPalette::Button, t.color(ColorRole::Card));
    set(QPalette::ButtonText, t.color(ColorRole::Text));
    set(QPalette::BrightText, t.color(ColorRole::OnAccent));
    set(QPalette::Highlight, t.color(ColorRole::Accent));
    set(QPalette::HighlightedText, t.color(ColorRole::OnAccent));
    set(QPalette::Link, t.color(ColorRole::Accent));
    set(QPalette::Light, t.color(ColorRole::Raised));
    set(QPalette::Midlight, t.color(ColorRole::Hover));
    set(QPalette::Mid, t.color(ColorRole::Line));
    set(QPalette::Dark, t.color(ColorRole::LineStrong));
    set(QPalette::Shadow, t.color(ColorRole::Shadow));
    const auto disabled = t.color(ColorRole::Text).scale_alpha(t.alpha(theme::AlphaRole::Disabled));
    for (auto r : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText})
        p.setColor(QPalette::Disabled, r, qcolor(disabled));
    return p;
}

namespace {
// The app stylesheet's input border, and the text margins QLineEdit adds inside its padding.
constexpr int INPUT_BORDER = 1;
constexpr int QLINEEDIT_MARGIN_Y = 1;
constexpr int QLINEEDIT_MARGIN_X = 2;
} // namespace

std::string line_edit_padding(float y, float x, int border) {
    return std::format("padding: {}px {}px; ", std::max(0, px(y) - border - QLINEEDIT_MARGIN_Y),
                       std::max(0, px(x) - border - QLINEEDIT_MARGIN_X));
}

namespace {
std::string padded_button_qss(ButtonKind k, const std::string& sel, const TokenSet& t, theme::SpaceRole y, theme::SpaceRole x) {
    // iced draws a button's border inside its padding; Qt's box model puts it outside.
    const int border = px(button(k, ButtonStatus::Active, t).border.width);
    const auto pad = std::format("padding: {}px {}px; ", std::max(0, px(t.spacing(y)) - border), std::max(0, px(t.spacing(x)) - border));
    auto at = [&](ButtonStatus s, const std::string& suffix, const std::string& extra) {
        const auto b = button(k, s, t);
        return rule(sel + suffix, b.background, b.text_color, b.border, extra);
    };
    return at(ButtonStatus::Active, "", pad) + at(ButtonStatus::Hovered, ":hover", {}) +
           at(ButtonStatus::Pressed, ":pressed", {}) + at(ButtonStatus::Disabled, ":disabled", {});
}
} // namespace

std::string button_qss(ButtonKind k, const std::string& sel, const TokenSet& t) {
    return padded_button_qss(k, sel, t, theme::SpaceRole::Xs, theme::SpaceRole::S);
}

std::string container_qss(Surface s, const std::string& sel, const TokenSet& t) {
    const auto c = container(s, t);
    return rule(sel, c.background, c.text_color, c.border);
}

std::string composer_fade_qss(const std::string& sel, const TokenSet& t) {
    const auto g = t.color(ColorRole::Ground);
    return std::format("{} {{ background: qlineargradient(x1: 0, y1: 0, x2: 0, y2: 1, stop: 0 {}, stop: 0.14 {}, stop: 1 {}); }}\n", sel,
                       css(g.scale_alpha(0.0F)), css(g.scale_alpha(0.97F)), css(g));
}

std::string app_qss(const TokenSet& t) {
    const auto chip = px(t.radius(theme::RadiusRole::Chip));
    const auto side = css(t.color(ColorRole::Side));
    const auto text = css(t.color(ColorRole::Text));
    const auto line = css(t.color(ColorRole::Line));
    const auto strong = css(t.color(ColorRole::LineStrong));
    const auto accent = css(t.color(ColorRole::Accent));
    const auto faint = css(t.color(ColorRole::Text3));
    const auto selection = css(t.color(ColorRole::Accent).scale_alpha(t.alpha(theme::AlphaRole::Tint)));
    const auto pad = px(t.spacing(theme::SpaceRole::Xs));
    std::string q;
    // iced draws the selection under the text, which keeps the text colour; Qt would use HighlightedText.
    q += std::format("QLineEdit, QTextEdit, QPlainTextEdit, QComboBox {{ background: {}; color: {}; border: 1px solid {}; "
                     "border-radius: {}px; padding: {}px; selection-background-color: {}; selection-color: {}; }}\n",
                     side, text, line, chip, pad, selection, text);
    q += "QLineEdit { " + line_edit_padding(static_cast<float>(pad), static_cast<float>(pad)) + "}\n";
    // The same for pick lists: QComboBox adds 1px above and below its text line.
    constexpr int QCOMBOBOX_MARGIN_Y = 1;
    q += std::format("QComboBox {{ padding-top: {0}px; padding-bottom: {0}px; }}\n", std::max(0, pad - INPUT_BORDER - QCOMBOBOX_MARGIN_Y));
    q += std::format("QLineEdit:hover, QTextEdit:hover, QPlainTextEdit:hover, QComboBox:hover {{ border-color: {}; }}\n", strong);
    q += std::format("QLineEdit:focus, QTextEdit:focus, QPlainTextEdit:focus, QComboBox:on {{ border-color: {}; }}\n", accent);
    q += std::format("QCheckBox::indicator {{ border: 1px solid {}; border-radius: {}px; background: transparent; }}\n", strong, chip);
    q += std::format("QCheckBox::indicator:hover {{ border-color: {}; }}\n", faint);
    const int mark = px(t.text_size(theme::TextRole::Caption));
    q += std::format("QCheckBox::indicator:checked {{ border-color: {0}; background: {0}; image: url({1}); }}\n", accent,
                     icon_png(loa::view::theme::Icon::Check, t.color(ColorRole::OnAccent), mark));
    // Pick lists as Rust `style::pick`: no separate arrow box, a chevron in the text colour.
    q += std::format("QComboBox::drop-down {{ border: none; width: {}px; }}\n", px(t.spacing(theme::SpaceRole::L)));
    q += std::format("QComboBox::down-arrow {{ image: url({}); }}\n", icon_png(loa::view::theme::Icon::ChevronDown, t.color(ColorRole::Text), mark));
    q += std::format("QScrollBar {{ background: transparent; border: none; width: {0}px; height: {0}px; }}\n", px(t.spacing(theme::SpaceRole::S)));
    // Rust's thin bars (`Scrollbar::width(Xs / 2)`): set the `loaThin` property on the scroll bar.
    q += std::format("QScrollBar[loaThin=\"true\"] {{ width: {0}px; height: {0}px; }}\n",
                     std::max(1, px(t.spacing(theme::SpaceRole::Xs) / 2.0F)));
    q += std::format("QScrollBar::handle {{ background: {}; border-radius: 4px; }}\n", strong);
    q += std::format("QScrollBar::handle:hover, QScrollBar::handle:pressed {{ background: {}; }}\n", faint);
    q += "QScrollBar::add-line, QScrollBar::sub-line, QScrollBar::add-page, QScrollBar::sub-page { background: none; border: none; }\n";
    q += container_qss(Surface::Tooltip, "QToolTip", t);
    q += std::format("QSplitter::handle {{ background: {}; }}\n", line);
    // Rules (`QFrame` H/VLine) as Rust `style::rule`: one pixel of the line colour, in every theme.
    q += std::format("QFrame[frameShape=\"4\"] {{ border: none; background: {0}; min-height: 1px; max-height: 1px; }}\n"
                     "QFrame[frameShape=\"5\"] {{ border: none; background: {0}; min-width: 1px; max-width: 1px; }}\n",
                     line);
    return q;
}

void style_button(QWidget& w, ButtonKind k) {
    w.setAttribute(Qt::WA_Hover);
    w.setStyleSheet(QString::fromStdString(button_qss(k, scoped(w), *theme::tokens())));
}

void style_button(QWidget& w, ButtonKind k, theme::SpaceRole y, theme::SpaceRole x) {
    w.setAttribute(Qt::WA_Hover);
    w.setStyleSheet(QString::fromStdString(padded_button_qss(k, scoped(w), *theme::tokens(), y, x)));
}

void style_container(QWidget& w, Surface s) {
    w.setAttribute(Qt::WA_StyledBackground);
    w.setStyleSheet(QString::fromStdString(container_qss(s, scoped(w), *theme::tokens())));
}

void style_composer_fade(QWidget& w) {
    w.setAttribute(Qt::WA_StyledBackground);
    w.setStyleSheet(QString::fromStdString(composer_fade_qss(scoped(w), *theme::tokens())));
}

std::uint64_t apply_active_theme() {
    const auto t = theme::tokens();
    const auto generation = theme::generation();
    QApplication::setPalette(palette(*t));
    if (auto* app = qobject_cast<QApplication*>(QCoreApplication::instance()))
        app->setStyleSheet(QString::fromStdString(app_qss(*t)));
    return generation;
}

} // namespace loa::ui::kit::qt
