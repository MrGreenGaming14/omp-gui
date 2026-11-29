#include "kit/icons.hpp"

#include <array>
#include <memory>

#include <QFile>
#include <QGuiApplication>
#include <QPainter>
#include <QSvgRenderer>

namespace loa::ui {
namespace {

#define LOA_UI_ICON_FILE(n, f) f,
constexpr std::array<std::string_view, std::size_t(Icon::X) + 1> FILES = {LOA_UI_ICONS(LOA_UI_ICON_FILE)};
#undef LOA_UI_ICON_FILE

// Built once per icon, so drawing never re-parses an SVG; leaked to outlive the application.
// Lucide's 2px stroke washes out at 14px on light grounds, so icons draw at 2.5.
QSvgRenderer& renderer(Icon i) {
    static auto* table = new std::array<std::unique_ptr<QSvgRenderer>, FILES.size()>{};
    auto& r = (*table)[std::size_t(i)];
    if (!r) {
        QFile f(QStringLiteral(":/loa/icons/%1.svg").arg(QLatin1String(icon_file(i).data())));
        f.open(QIODevice::ReadOnly);
        r = std::make_unique<QSvgRenderer>(f.readAll().replace("stroke-width=\"2\"", "stroke-width=\"2.5\""));
    }
    return *r;
}

// Device pixels per logical pixel, so icons stay sharp on HiDPI screens.
qreal dpr() { return qobject_cast<QGuiApplication*>(QCoreApplication::instance()) ? qApp->devicePixelRatio() : 1.0; }

} // namespace

std::string_view icon_file(Icon i) { return FILES[std::size_t(i)]; }

QImage render_icon(Icon icon, int size, const QColor& color) {
    QImage img(size, size, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing);
    renderer(icon).render(&p, QRectF(0, 0, size, size));
    // Lucide strokes `currentColor`: keep the coverage, replace the colour.
    p.setCompositionMode(QPainter::CompositionMode_SourceIn);
    p.fillRect(img.rect(), color);
    return img;
}

QPixmap pixmap(Icon icon, Size size, Role role) {
    const qreal r = dpr();
    auto out = QPixmap::fromImage(render_icon(icon, int(theme().size(size) * r), theme().color(role)));
    out.setDevicePixelRatio(r);
    return out;
}

QIcon qicon(Icon icon, Size size, Role role) {
    const qreal r = dpr();
    const int px = int(theme().size(size) * r);
    const auto make = [&](const QColor& c) {
        auto p = QPixmap::fromImage(render_icon(icon, px, c));
        p.setDevicePixelRatio(r);
        return p;
    };
    QIcon out;
    const auto normal = make(theme().color(role));
    // Selected rows sit on the `selected` tint, not the accent: keep the icon as drawn.
    for (const auto mode : {QIcon::Normal, QIcon::Active, QIcon::Selected}) out.addPixmap(normal, mode);
    out.addPixmap(make(theme().color(role, Alpha::disabled)), QIcon::Disabled);
    return out;
}

} // namespace loa::ui
