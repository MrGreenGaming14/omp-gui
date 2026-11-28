// The desktop's light/dark preference and its changes (Rust: `iced::system::theme()` and
// `theme_changes()`, which read the same sources).
//
// - Qt 6.5+: `QStyleHints::colorScheme`, when the platform knows it.
// - Linux: the freedesktop portal setting `org.freedesktop.appearance color-scheme`
//   (0 no preference, 1 dark, 2 light), which GNOME, KDE and others publish. Qt 6.4 has no API
//   for it, and its xcb palette is always light, so the portal is the only reliable source there.
// - Otherwise: no preference.

#include "loa/ui/kit/qt.hpp"

#include <QGuiApplication>
#include <QObject>
#include <QStyleHints>

#if defined(LOA_KIT_DBUS)
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVariant>
#endif

namespace loa::ui::kit::qt {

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

std::optional<theme::Variant> from_portal_value(const QVariant& value) {
    bool ok = false;
    const auto scheme = unwrap(value).toUInt(&ok);
    if (!ok) return std::nullopt;
    if (scheme == 1) return theme::Variant::Dark;
    if (scheme == 2) return theme::Variant::Light;
    return std::nullopt;
}

std::optional<theme::Variant> portal_preference() {
    auto bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) return std::nullopt;
    // A missing or stuck portal must not stall startup.
    constexpr int TIMEOUT_MS = 500;
    for (const char* method : {"ReadOne", "Read"}) {
        auto call = QDBusMessage::createMethodCall(PORTAL, PORTAL_PATH, SETTINGS, QString::fromLatin1(method));
        call << QString::fromLatin1(NAMESPACE) << QString::fromLatin1(KEY);
        const auto reply = bus.call(call, QDBus::Block, TIMEOUT_MS);
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty())
            return from_portal_value(reply.arguments().first());
    }
    return std::nullopt;
}
#endif

// Forwards the portal's `SettingChanged` signal for the color scheme.
class DesktopThemeWatcher : public QObject {
    Q_OBJECT
  public:
    explicit DesktopThemeWatcher(std::function<void()> changed) : changed_(std::move(changed)) {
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

std::optional<theme::Variant> desktop_variant() {
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    switch (QGuiApplication::styleHints()->colorScheme()) {
    case Qt::ColorScheme::Light: return theme::Variant::Light;
    case Qt::ColorScheme::Dark: return theme::Variant::Dark;
    default: break;
    }
#endif
#if defined(LOA_KIT_DBUS)
    return portal_preference();
#else
    return std::nullopt;
#endif
}

std::unique_ptr<QObject> watch_desktop_theme(std::function<void()> changed) {
    return std::make_unique<DesktopThemeWatcher>(std::move(changed));
}

} // namespace loa::ui::kit::qt

#include "desktop_theme.moc"
