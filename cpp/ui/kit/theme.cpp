#include "kit/theme.hpp"

#include <algorithm>
#include <cmath>
#include <format>

#include <toml++/toml.hpp>

#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QEvent>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QImage>
#include <QPalette>
#include <QStyleHints>

#include "kit/icons.hpp"

#if defined(LOA_KIT_DBUS)
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVariant>
#endif

namespace loa::ui {
namespace {

#define LOA_UI_NAME(n) #n,
constexpr std::array<std::string_view, ROLE_COUNT> COLOR_NAMES = {LOA_UI_COLORS(LOA_UI_NAME)};
constexpr std::array<std::string_view, SIZE_COUNT> SIZE_NAMES = {LOA_UI_SIZES(LOA_UI_NAME)};
#undef LOA_UI_NAME
constexpr std::array<std::string_view, 4> ALPHA_NAMES = {"muted", "disabled", "tint", "hover"};
constexpr std::array<std::string_view, 3> NAMES = {"system", "dark", "light"};

template <std::size_t N>
std::optional<std::size_t> find(const std::array<std::string_view, N>& names, std::string_view s) {
    const auto it = std::ranges::find(names, s);
    return it == names.end() ? std::nullopt : std::optional(static_cast<std::size_t>(it - names.begin()));
}

// `#rrggbb[aa]`.
std::optional<QColor> hex(std::string_view s) {
    if (!s.starts_with('#') || (s.size() != 7 && s.size() != 9)) return std::nullopt;
    bool ok = false;
    const uint v = QString::fromLatin1(s.substr(1).data(), static_cast<qsizetype>(s.size() - 1)).toUInt(&ok, 16);
    if (!ok) return std::nullopt;
    QColor c;
    c.setRgba(s.size() == 7 ? QRgb(0xff000000U | v) : qRgba(int(v >> 24), int((v >> 16) & 0xff), int((v >> 8) & 0xff), int(v & 0xff)));
    return c;
}

// One `kind.name = value` entry: a colour (`#hex`, `role`, `role @ alpha`), a size or an alpha.
std::optional<std::string> set(Theme& t, std::string_view key, std::string_view text, std::optional<double> number) {
    const auto dot = key.find('.');
    const auto kind = key.substr(0, dot), name = dot == std::string_view::npos ? std::string_view{} : key.substr(dot + 1);
    auto bad = [&] { return std::format("bad value for theme key `{}`", key); };
    if (kind == "color") {
        const auto role = find(COLOR_NAMES, name);
        if (!role) return std::format("unknown theme key `{}`", key);
        if (auto c = hex(text)) return t.colors[*role] = *c, std::nullopt;
        const auto at = text.find('@');
        const auto base = find(COLOR_NAMES, QString::fromUtf8(text.substr(0, at)).trimmed().toStdString());
        if (!base) return bad();
        QColor c = t.colors[*base];
        if (at != std::string_view::npos) {
            const auto a = QString::fromUtf8(text.substr(at + 1)).trimmed().toStdString();
            const auto role_alpha = find(ALPHA_NAMES, a);
            bool ok = true;
            const double f = role_alpha ? t.alphas[*role_alpha] : QString::fromStdString(a).toDouble(&ok);
            if (!ok) return bad();
            c.setAlphaF(float(c.alphaF() * f));
        }
        return t.colors[*role] = c, std::nullopt;
    }
    if (!number) return bad();
    if (kind == "size")
        if (auto i = find(SIZE_NAMES, name)) return t.sizes[*i] = int(std::lround(*number)), std::nullopt;
    if (kind == "alpha")
        if (auto i = find(ALPHA_NAMES, name)) return t.alphas[*i] = float(*number), std::nullopt;
    return std::format("unknown theme key `{}`", key);
}

// Built-in theme files are Qt resources (`kit/themes/*.toml`).
void apply_toml(Theme& t, const char* resource) {
    QFile file(QString::fromLatin1(resource));
    file.open(QIODevice::ReadOnly);
    const auto bytes = file.readAll().toStdString();
    const auto doc = toml::parse(bytes);
    for (const auto& [kind, table] : doc)
        for (const auto& [name, value] : *table.as_table()) {
            const auto key = std::string(kind.str()) + "." + std::string(name.str());
            (void)set(t, key, value.value_or(std::string_view{}), value.value<double>());
        }
}

Theme builtin(bool dark) {
    Theme t;
    t.name = dark ? "Loa Dark" : "Loa Light";
    t.dark = dark;
    apply_toml(t, ":/loa/themes/common.toml");
    apply_toml(t, dark ? ":/loa/themes/dark.toml" : ":/loa/themes/light.toml");
    return t;
}

void flatten(const std::string& prefix, const toml::table& table, std::vector<std::pair<std::string, const toml::node*>>& out) {
    for (const auto& [k, v] : table) {
        const auto key = prefix.empty() ? std::string(k.str()) : prefix + "." + std::string(k.str());
        if (const auto* inner = v.as_table()) flatten(key, *inner, out);
        else out.emplace_back(key, &v);
    }
}

Theme& active() {
    static Theme t = builtin(true);
    return t;
}

// A PNG of `icon` for stylesheet `image` properties, which take files only; written once.
QString icon_png(Icon icon, const QColor& color, int size) {
    const auto path = QDir::temp().filePath(
        QStringLiteral("loa-%1-%2-%3.png").arg(int(icon)).arg(color.rgba(), 8, 16, QLatin1Char('0')).arg(size));
    if (!QFileInfo::exists(path)) render_icon(icon, size, color).save(path);
    return path;
}

QString css(const QColor& c) { return QStringLiteral("rgba(%1,%2,%3,%4)").arg(c.red()).arg(c.green()).arg(c.blue()).arg(c.alpha()); }

} // namespace

QColor Theme::color(Role r, Alpha a) const {
    QColor c = color(r);
    c.setAlphaF(c.alphaF() * alpha(a));
    return c;
}

QFont Theme::font(Size s) const {
    QFont f = s == Size::mono ? QFontDatabase::systemFont(QFontDatabase::FixedFont) : QGuiApplication::font();
    f.setPixelSize(size(s));
    if (s == Size::title || s == Size::heading) f.setWeight(QFont::DemiBold);
    return f;
}

QString Theme::stylesheet() const {
    using R = Role;
    const auto c = [this](R r) { return css(color(r)); };
    const auto ca = [this](R r, Alpha a) { return css(color(r, a)); };
    const int chip = size(Size::chip), row = size(Size::row), card = size(Size::card_radius), xs = size(Size::xs);
    QString q;
    q += QStringLiteral("QWidget { color: %1; }\n").arg(c(R::text));
    q += QStringLiteral("QLineEdit, QTextEdit, QPlainTextEdit, QComboBox, QSpinBox { background: %1; color: %2; border: 1px solid %3;"
                        " border-radius: %4px; padding: %5px; selection-background-color: %6; selection-color: %2; }\n")
             .arg(c(R::side), c(R::text), c(R::line))
             .arg(chip)
             .arg(xs)
             .arg(ca(R::accent, Alpha::tint));
    q += QStringLiteral("QLineEdit:hover, QTextEdit:hover, QPlainTextEdit:hover, QComboBox:hover { border-color: %1; }\n"
                        "QLineEdit:focus, QTextEdit:focus, QPlainTextEdit:focus, QComboBox:on { border-color: %2; }\n")
             .arg(c(R::line_strong), c(R::accent));
    const int mark = size(Size::caption);
    q += QStringLiteral("QCheckBox::indicator { border: 1px solid %1; border-radius: %2px; background: transparent; }\n"
                        "QCheckBox::indicator:checked { border-color: %3; background: %3; image: url(%4); }\n")
             .arg(c(R::line_strong))
             .arg(chip)
             .arg(c(R::accent), icon_png(Icon::Check, color(R::on_accent), mark));
    q += QStringLiteral("QComboBox::drop-down { border: none; width: %1px; } QComboBox::down-arrow { image: url(%2); }\n")
             .arg(size(Size::l))
             .arg(icon_png(Icon::ChevronDown, color(R::text), mark));
    q += QStringLiteral("QAbstractSpinBox::up-button, QAbstractSpinBox::down-button { subcontrol-origin: border; width: %1px; border: none; background: transparent; }\n"
                        "QAbstractSpinBox::up-button { subcontrol-position: top right; }\n"
                        "QAbstractSpinBox::down-button { subcontrol-position: bottom right; }\n"
                        "QAbstractSpinBox::up-button:hover, QAbstractSpinBox::down-button:hover { background: %2; }\n"
                        "QAbstractSpinBox::up-arrow { image: url(%3); width: %4px; height: %4px; }\n"
                        "QAbstractSpinBox::down-arrow { image: url(%5); width: %4px; height: %4px; }\n")
             .arg(size(Size::l))
             .arg(c(R::hover), icon_png(Icon::ChevronUp, color(R::text2), mark))
             .arg(mark)
             .arg(icon_png(Icon::ChevronDown, color(R::text2), mark));
    q += QStringLiteral("QScrollBar { background: transparent; border: none; width: %1px; height: %1px; }\n"
                        "QScrollBar::handle { background: %2; border-radius: 4px; }\n"
                        "QScrollBar::handle:hover { background: %3; }\n"
                        "QScrollBar::add-line, QScrollBar::sub-line, QScrollBar::add-page, QScrollBar::sub-page"
                        " { background: none; border: none; }\n")
             .arg(size(Size::s))
             .arg(c(R::line_strong), c(R::text3));
    // Tab close buttons: the Lucide X, highlighted on hover.
    q += QStringLiteral("QTabBar::close-button { image: url(%1); border: none; border-radius: %2px; }\n"
                        "QTabBar::close-button:hover { background: %3; }\n")
             .arg(icon_png(Icon::X, color(R::text2), mark))
             .arg(chip)
             .arg(c(R::hover));
    // Item views: the selected row keeps the text colour (and its icons) on the `selected` tint.
    q += QStringLiteral("QAbstractItemView { selection-background-color: %1; selection-color: %2; }\n"
                        "QAbstractItemView::item:selected, QAbstractItemView::item:selected:active,"
                        " QAbstractItemView::item:selected:!active { background: %1; color: %2; }\n")
             .arg(c(R::selected), c(R::text));
    q += QStringLiteral("QToolTip { background: %1; color: %2; border: 1px solid %3; border-radius: %4px; }\n"
                        "QSplitter::handle { background: %5; }\n"
                        "QFrame[frameShape=\"4\"], QFrame[frameShape=\"5\"] { border: none; background: %5; }\n"
                        "QScrollArea, QScrollArea > QWidget > QWidget { background: transparent; border: none; }\n")
             .arg(c(R::raised), c(R::text), c(R::line_strong))
             .arg(chip)
             .arg(c(R::line));
    // Containers: `look` on any widget.
    struct Box { const char* look; R bg; std::optional<R> border; int radius; };
    const Box boxes[] = {{"ground", R::ground, {}, 0},       {"side", R::side, {}, 0},
                         {"card", R::card, R::line, card},    {"attention", R::card, R::warn, card},
                         {"raised", R::raised, R::line, card}, {"popup", R::card, R::line_strong, card},
                         {"well", R::ground, R::line_strong, chip}, {"error", R::card, R::danger, chip},
                         {"scrim", R::scrim, {}, 0},          {"selected", R::selected, {}, row}};
    for (const auto& b : boxes)
        q += QStringLiteral("*[look=\"%1\"] { background: %2; border: %3; border-radius: %4px; }\n")
                 .arg(QLatin1String(b.look), c(b.bg),
                      b.border ? QStringLiteral("1px solid %1").arg(c(*b.border)) : QStringLiteral("none"))
                 .arg(b.radius);
    // Buttons: filled kinds fade on hover; the rest highlight; rows and tabs show `checked` selected.
    const auto pad = QStringLiteral("padding: %1px %2px;").arg(xs).arg(size(Size::s));
    struct Fill { const char* look; R bg, fg; };
    for (const Fill f : {Fill{"primary", R::text, R::side}, Fill{"accent", R::accent, R::on_accent}, Fill{"danger", R::danger, R::on_accent}})
        q += QStringLiteral("QPushButton[look=\"%1\"], QToolButton[look=\"%1\"] { background: %2; color: %3; border: none; border-radius: %4px; %5 }\n"
                            "QPushButton[look=\"%1\"]:hover { background: %6; }\n"
                            "QPushButton[look=\"%1\"]:disabled { background: %7; }\n")
                 .arg(QLatin1String(f.look), c(f.bg), c(f.fg))
                 .arg(row)
                 .arg(pad, ca(f.bg, Alpha::hover), ca(f.bg, Alpha::disabled));
    struct Plain { const char* look; R fg; const char* border; int radius; };
    for (const Plain p : {Plain{"secondary", R::text, "1px solid", row}, Plain{"ghost", R::text2, "none", chip},
                          Plain{"row", R::text, "none", row}, Plain{"tab", R::text2, "none", row}, Plain{"flat", R::text, "none", chip}})
        q += QStringLiteral("QPushButton[look=\"%1\"], QToolButton[look=\"%1\"] { background: transparent; color: %2; border: %3 %4;"
                            " border-radius: %5px; %6 text-align: left; }\n"
                            "QPushButton[look=\"%1\"]:hover, QToolButton[look=\"%1\"]:hover { background: %7; color: %8; }\n"
                            "QPushButton[look=\"%1\"]:checked { background: %9; color: %8; }\n"
                            "QPushButton[look=\"%1\"]:disabled { color: %10; }\n")
                 .arg(QLatin1String(p.look), c(p.fg), QLatin1String(p.border), c(R::line_strong))
                 .arg(p.radius)
                 .arg(pad, c(R::hover), c(R::text), c(R::selected), ca(p.fg, Alpha::disabled));
    q += QStringLiteral("QPushButton[look=\"secondary\"], QPushButton[look=\"flat\"] { text-align: center; }\n");
    // Text: `tone` and `text` on labels.
    struct Tone { const char* tone; R fg; };
    for (const Tone t : {Tone{"muted", R::text2}, Tone{"faint", R::text3}, Tone{"ok", R::ok}, Tone{"warn", R::warn},
                         Tone{"danger", R::danger}, Tone{"accent", R::accent}})
        q += QStringLiteral("*[tone=\"%1\"] { color: %2; }\n").arg(QLatin1String(t.tone), c(t.fg));
    for (const auto s : {Size::title, Size::heading, Size::body, Size::label, Size::caption})
        q += QStringLiteral("*[textSize=\"%1\"] { font-size: %2px; %3 }\n")
                 .arg(QLatin1String(SIZE_NAMES[std::size_t(s)].data()))
                 .arg(size(s))
                 .arg(s == Size::title || s == Size::heading ? QStringLiteral("font-weight: 600;") : QString());
    q += QStringLiteral("*[textSize=\"mono\"] { font-family: monospace; font-size: %1px; }\n").arg(size(Size::mono));
    return q;
}

std::span<const std::string_view> theme_names() { return NAMES; }

std::pair<Theme, std::vector<std::string>> load_theme(const settings::Appearance& appearance, bool desktop_dark) {
    std::vector<std::string> errors;
    const auto& name = appearance.theme;
    bool dark = desktop_dark;
    if (name == "dark") dark = true;
    else if (name == "light") dark = false;
    else if (name != "system") errors.push_back(std::format("unknown theme `{}`", name));
    Theme t = builtin(dark);
    std::vector<std::pair<std::string, const toml::node*>> flat;
    // The overrides are TOML text; a broken one is reported and skipped.
    toml::table overrides;
#if TOML_EXCEPTIONS
    try {
        overrides = toml::parse(appearance.overrides);
    } catch (const toml::parse_error& e) {
        errors.push_back(std::format("overrides: {}", e.description()));
    }
#else
    if (auto parsed = toml::parse(appearance.overrides)) overrides = std::move(parsed).table();
    else errors.push_back(std::format("overrides: {}", parsed.error().description()));
#endif
    flatten("", overrides, flat);
    // Literal values first, so references (`role @ alpha`) see them.
    std::ranges::stable_sort(flat, {}, [](const auto& kv) {
        const auto s = kv.second->template value<std::string_view>();
        return s && !s->starts_with('#');
    });
    for (const auto& [key, value] : flat) {
        if (key == "name") continue;
        const auto number = value->is_number() ? value->template value<double>() : std::nullopt;
        const auto s = value->template value<std::string_view>();
        if (auto e = set(t, key, s.value_or(std::string_view{}), number)) errors.push_back(std::move(*e));
    }
    return {std::move(t), std::move(errors)};
}

const Theme& theme() { return active(); }

namespace {
// Combo boxes and spin boxes only take the wheel once focused, so scrolling a page never changes them.
class WheelGuard : public QObject {
  public:
    using QObject::QObject;
    bool eventFilter(QObject* o, QEvent* e) override {
        auto* w = qobject_cast<QWidget*>(o);
        if (!w || !(qobject_cast<QComboBox*>(w) || qobject_cast<QAbstractSpinBox*>(w))) return false;
        if (e->type() == QEvent::Polish && w->focusPolicy() == Qt::WheelFocus) w->setFocusPolicy(Qt::StrongFocus);
        if (e->type() == QEvent::Wheel && !w->hasFocus()) {
            // Hand the wheel to the parent so the surrounding scroll area still scrolls.
            if (auto* parent = w->parentWidget()) QCoreApplication::sendEvent(parent, e);
            return true;
        }
        return false;
    }
};
} // namespace

bool wheel_guarded(QObject* o, QEvent* e) {
    static WheelGuard guard;
    return guard.eventFilter(o, e);
}

void apply(QApplication& app, Theme t) {
    static const bool guarded = [&app] { return app.installEventFilter(new WheelGuard(&app)), true; }();
    (void)guarded;
    active() = std::move(t);
    const Theme& a = active();
    QPalette p;
    const std::pair<QPalette::ColorRole, Role> roles[] = {
        {QPalette::Window, Role::ground},    {QPalette::WindowText, Role::text},  {QPalette::Base, Role::side},
        {QPalette::AlternateBase, Role::card}, {QPalette::ToolTipBase, Role::raised}, {QPalette::ToolTipText, Role::text},
        {QPalette::PlaceholderText, Role::text3}, {QPalette::Text, Role::text},  {QPalette::Button, Role::card},
        {QPalette::ButtonText, Role::text},  {QPalette::Highlight, Role::accent}, {QPalette::HighlightedText, Role::on_accent},
        {QPalette::Link, Role::accent},      {QPalette::Mid, Role::line},          {QPalette::Dark, Role::line_strong}};
    for (const auto& [qr, r] : roles) p.setColor(qr, a.color(r));
    for (auto r : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText})
        p.setColor(QPalette::Disabled, r, a.color(Role::text, Alpha::disabled));
    QApplication::setPalette(p);
    QFont f = QApplication::font();
    f.setPixelSize(a.size(Size::body));
    QApplication::setFont(f);
    app.setStyleSheet(a.stylesheet());
}

namespace {
#if defined(LOA_KIT_DBUS)
constexpr auto PORTAL = "org.freedesktop.portal.Desktop";
constexpr auto PORTAL_PATH = "/org/freedesktop/portal/desktop";
constexpr auto SETTINGS = "org.freedesktop.portal.Settings";
constexpr auto NAMESPACE = "org.freedesktop.appearance";
constexpr auto KEY = "color-scheme";

// `Read` wraps the value in one or two variants depending on the portal version.
QVariant unwrap(QVariant v) {
    for (int i = 0; i < 3 && v.canConvert<QDBusVariant>(); ++i) v = v.value<QDBusVariant>().variant();
    if (v.canConvert<QDBusArgument>()) {
        const auto arg = v.value<QDBusArgument>();
        if (arg.currentType() == QDBusArgument::VariantType) {
            QDBusVariant inner;
            arg >> inner;
            return unwrap(inner.variant());
        }
    }
    return v;
}

// The portal's `color-scheme`: 0 no preference, 1 dark, 2 light. Qt before 6.5 has no API for it
// and its xcb palette is always light.
std::optional<bool> portal_dark() {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return std::nullopt;
    for (const char* method : {"ReadOne", "Read"}) {
        auto call = QDBusMessage::createMethodCall(PORTAL, PORTAL_PATH, SETTINGS, QString::fromLatin1(method));
        call << QString::fromLatin1(NAMESPACE) << QString::fromLatin1(KEY);
        // A missing or stuck portal must not stall startup.
        const auto reply = bus.call(call, QDBus::Block, 500);
        if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) continue;
        bool ok = false;
        const auto scheme = unwrap(reply.arguments().first()).toUInt(&ok);
        if (ok && (scheme == 1 || scheme == 2)) return scheme == 1;
        return std::nullopt;
    }
    return std::nullopt;
}
#endif

class DesktopWatcher : public QObject {
    Q_OBJECT
  public:
    DesktopWatcher(QObject* owner, std::function<void()> changed) : QObject(owner), changed_(std::move(changed)) {
#if defined(LOA_KIT_DBUS)
        QDBusConnection::sessionBus().connect(PORTAL, PORTAL_PATH, SETTINGS, QStringLiteral("SettingChanged"), this,
                                              SLOT(setting_changed(QString, QString, QDBusVariant)));
#endif
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
        connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this, [this] { changed_(); });
#endif
    }
  private Q_SLOTS:
#if defined(LOA_KIT_DBUS)
    void setting_changed(const QString& ns, const QString& key, const QDBusVariant&) {
        if (ns == QLatin1String(NAMESPACE) && key == QLatin1String(KEY)) changed_();
    }
#endif
  private:
    std::function<void()> changed_;
};
} // namespace

std::optional<bool> desktop_dark() {
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    switch (QGuiApplication::styleHints()->colorScheme()) {
    case Qt::ColorScheme::Light: return false;
    case Qt::ColorScheme::Dark: return true;
    default: break;
    }
#endif
#if defined(LOA_KIT_DBUS)
    return portal_dark();
#else
    return std::nullopt;
#endif
}

void watch_desktop(QObject* owner, std::function<void()> changed) { new DesktopWatcher(owner, std::move(changed)); }

} // namespace loa::ui

#include "theme.moc"
