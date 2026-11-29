#include "kit/icons.hpp"

#include <algorithm>
#include <array>
#include <memory>

#include <QFile>
#include <QIconEngine>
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

namespace {

// Colours resolve from the live theme at paint time, so icons follow a theme switch.
class ThemedIconEngine final : public QIconEngine {
public:
    ThemedIconEngine(Icon icon, Size size, Role role) : icon_(icon), size_(size), role_(role) {}
    QIconEngine* clone() const override { return new ThemedIconEngine(*this); }
    QSize actualSize(const QSize& s, QIcon::Mode, QIcon::State) override {
        const int n = theme().size(size_);
        return QSize(n, n).boundedTo(s);
    }
    QPixmap pixmap(const QSize& s, QIcon::Mode mode, QIcon::State) override {
        const QColor c = mode == QIcon::Disabled ? theme().color(role_, Alpha::disabled) : theme().color(role_);
        const int px = std::max(1, std::min(s.width(), s.height()));
        if (cache_.isNull() || cache_.width() != px || color_ != c) {
            cache_ = QPixmap::fromImage(render_icon(icon_, px, c));
            color_ = c;
        }
        return cache_;
    }
    QPixmap scaledPixmap(const QSize& s, QIcon::Mode mode, QIcon::State state, qreal scale) override {
        auto p = pixmap(s * scale, mode, state);
        p.setDevicePixelRatio(scale);
        return p;
    }
    void paint(QPainter* p, const QRect& r, QIcon::Mode mode, QIcon::State state) override {
        const qreal scale = p->device() ? p->device()->devicePixelRatioF() : dpr();
        p->drawPixmap(r, scaledPixmap(r.size(), mode, state, scale));
    }

private:
    Icon icon_;
    Size size_;
    Role role_;
    QPixmap cache_;
    QColor color_;
};

} // namespace

QIcon qicon(Icon icon, Size size, Role role) { return QIcon(new ThemedIconEngine(icon, size, role)); }

} // namespace loa::ui
