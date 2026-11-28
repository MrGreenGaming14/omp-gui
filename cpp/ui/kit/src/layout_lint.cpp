#include "loa/ui/kit/layout_lint.hpp"

#include <format>

#include <QAbstractButton>
#include <QAbstractScrollArea>
#include <QLabel>
#include <QLayout>
#include <QWidget>

namespace loa::ui::kit {

namespace {

std::string name_of(const QWidget& w) {
    auto n = w.objectName();
    if (n.isEmpty()) n = w.accessibleName();
    const auto cls = QString::fromLatin1(w.metaObject()->className());
    return (n.isEmpty() ? cls : n + "(" + cls + ")").toStdString();
}

std::string path_of(const QWidget& w, const QWidget& root) {
    std::string p = name_of(w);
    for (const QWidget* x = w.parentWidget(); x && x != root.parentWidget(); x = x->parentWidget()) {
        if (!x->objectName().isEmpty() || !x->accessibleName().isEmpty()) p = name_of(*x) + " > " + p;
    }
    return p;
}

// Inside a scroll area's viewport, or a page of a stacked widget, children may legitimately
// extend past their parent.
bool scrolled(const QWidget& w) {
    for (const QWidget* x = w.parentWidget(); x; x = x->parentWidget()) {
        if (qobject_cast<const QAbstractScrollArea*>(x)) return true;
    }
    return false;
}

constexpr int SLACK = 1;

void visit(const QWidget& w, const QWidget& root, std::vector<std::string>& out) {
    if (!w.isVisible() || w.width() <= 0 || w.height() <= 0) return;
    const auto where = [&] { return path_of(w, root); };
    if (const auto* b = qobject_cast<const QAbstractButton*>(&w); b && b->layout()) {
        const QSize need = b->layout()->minimumSize();
        if (need.width() > w.width() + SLACK || need.height() > w.height() + SLACK)
            out.push_back(std::format("{}: button content needs {}x{}, has {}x{}", where(), need.width(), need.height(),
                                      w.width(), w.height()));
    }
    if (const auto* l = qobject_cast<const QLabel*>(&w);
        l && !l->wordWrap() && !l->text().isEmpty() && l->pixmap().isNull() && !w.property("loa_clip_ok").toBool()) {
        const int need = l->minimumSizeHint().width();
        if (need > w.width() + SLACK)
            out.push_back(std::format("{}: label \"{}\" needs width {}, has {}", where(), l->text().left(40).toStdString(),
                                      need, w.width()));
    }
    if (const QWidget* p = w.parentWidget(); p && &w != &root && !w.isWindow() && !scrolled(w)) {
        const QRect g = w.geometry();
        if (g.right() > p->width() + SLACK || g.bottom() > p->height() + SLACK)
            out.push_back(std::format("{}: extends past its parent ({}x{}+{}+{} in {}x{})", where(), g.width(), g.height(),
                                      g.x(), g.y(), p->width(), p->height()));
    }
    for (const QObject* o : w.children()) {
        if (const auto* c = qobject_cast<const QWidget*>(o); c && !c->isWindow()) visit(*c, root, out);
    }
}

} // namespace

std::vector<std::string> layout_problems(const QWidget& root) {
    std::vector<std::string> out;
    visit(root, root, out);
    return out;
}

} // namespace loa::ui::kit
